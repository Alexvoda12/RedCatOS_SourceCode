/* tcp.c — TCP поверх IPv4, сознательно упрощённый (Этап 13: сеть).
 *
 * ЧТО ЭТО ЗА УПРОЩЕНИЕ. Полный TCP — про окна, алгоритмы конгестии
 * (Reno/Cubic), потоки, дубликаты, состояние TIME_WAIT и ещё десяток
 * вещей, каждая из которых когда-нибудь была причиной инцидента. Здесь
 * реализовано РОВНО то, что нужно, чтобы HTTP-клиент честно обменялся
 * байтами с чужим стеком:
 *
 *   · тройное рукопожатие и FIN (состояния CLOSED/SYN_SENT/ESTABLISHED/
 *     FIN_WAIT — минимум из таблицы RFC 793);
 *   · stop-and-wait: отправили один сегмент ≤ MSS, ждём ACK, потом
 *     следующий. Это ВЕРНЫЙ, просто медленный TCP: из-за отсутствия
 *     накопления (Nagle) и pipelining скорость ограничена RTT, но для
 *     локальной SLIRP-сети и для веб-страниц в учебной системе — ОК;
 *   · контрольная сумма с псевдозаголовком (без неё SLIRP молча выбросит
 *     пакет — это первое, что проверяют на межстековой границе);
 *   · окно приёма = свободное место в кольце сокета: пир сам тормозит,
 *     когда кольцо полно — реальная flow control без единой строчки
 *     «слив»;
 *   · ретрансмит по таймеру (1 с, до 5 раз → ETIMEDOUT), немедленный
 *     ACK на каждый принятый кусок данных (без delayed ACK — ещё одно
 *     классическое упрощение, экономит RTT, но не обязательство).
 *
 * ЧЕГО ЗДЕСЬ НЕТ: алгоритма конгестии (нет смысла — отправляем по
 * одному сегменту), обработки «окно ноль»-таймера (пир и сам повторит),
 * out-of-order приёма (кадры по одному пути приходят в порядке —
 * отклонённые сегменты просто перезапрашиваются ACK'ом, и пир их
 * повторит), keep-alive'а и SACK. Всё это — TODO, если система вырастет.
 *
 * ПОРЯДОК БАЙТ: как и в IP, все поля в сетевом порядке; номера
 * последовательностей сравниваются по правилу «знаковая разность»
 * (seq_gt ниже), потому что номера заворачиваются через 2^32.
 */
#include "sock.h"
#include "net.h"
#include "pit.h"
#include "kprintf.h"
#include "string.h"
#include "syscall.h"   /* errno */

/* Биты флагов (RFC 793, значения — как в wire-format). */
#define TH_FIN 0x01u
#define TH_SYN 0x02u
#define TH_RST 0x04u
#define TH_PSH 0x08u
#define TH_ACK 0x10u

#define TCP_HDR 20u
#define TCP_SYN_RETRIES 5
#define TCP_TX_RETRIES  5
#define TCP_RETX_MS     1000u      /* интервал повтора, мс                  */
#define TCP_CONNECT_MS  10000u     /* сколько ждём SYN-ACK, мс             */

struct tcp_hdr {
    uint16_t sport;
    uint16_t dport;
    uint32_t seq;
    uint32_t ack;
    uint8_t  off;                  /* data offset: старшая тетрада = 5      */
    uint8_t  flags;
    uint16_t window;
    uint16_t csum;
    uint16_t urg;
} __attribute__((packed));

/* --- «окно» и отправка одного сегмента ----------------------------------- */

static uint16_t rx_window(const struct socket *s)
{
    uint32_t used = s->rx_head - s->rx_tail;
    return (uint16_t)(used < SOCK_RXBUF ? SOCK_RXBUF - used : 0);
}

/* Отправить один сегмент. seq — с которого начинаются данные; для SYN/FIN
 * номер занимает сам бит (RFC 793: SYN и FIN съедают один номер). */
static int tcp_xmit(struct socket *s, uint8_t flags, const void *data,
                    uint32_t dlen, uint32_t seq)
{
    uint8_t buf[TCP_HDR + TCP_MSS];
    struct tcp_hdr *t = (struct tcp_hdr *)buf;

    if (dlen > TCP_MSS)
        return -EINVAL;
    t->sport = s->lport;
    t->dport = s->rport;
    t->seq = htonl(seq);
    t->ack = htonl(s->rcv_nxt);
    t->off = (uint8_t)(5 << 4);            /* 5 слов = 20 байт, опций нет  */
    t->flags = flags;
    t->window = htons(rx_window(s));
    t->csum = 0;
    t->urg = 0;
    if (dlen)
        memcpy(buf + TCP_HDR, data, dlen);
    t->csum = net_csum_pseudo(net_ip(), s->rip, IPPROTO_TCP, buf,
                              TCP_HDR + dlen);
    return net_ip_send(s->rip, IPPROTO_TCP, buf, TCP_HDR + dlen);
}

/* Номера последовательностей сравниваем «через знак»: 0xFFFFFFFE и 0x00000002
 * разница = 4 → второе больше. Именно так работает (a - b) > 0 в int32. */
static int seq_gt(uint32_t a, uint32_t b) { return (int32_t)(a - b) > 0; }
static int seq_ge(uint32_t a, uint32_t b) { return (int32_t)(a - b) >= 0; }

/* --- соединение ---------------------------------------------------------- */

/* Начальный номер последовательности (ISN). Настоящий TCP берёт его из
 * хеша адресов и часов, чтобы «угадать» чужие старые сегменты; у нас нет
 * ни генератора случайных чисел, ни долгоживущих соединений — SIMPLIFIED:
 * смешиваем тики, порты и адрес пира (см. docs §13). */
static uint32_t tcp_isn(const struct socket *s)
{
    return 0x0C000000u + (uint32_t)(jiffies_get() * 251u) +
           (uint32_t)ntohs(s->lport) * 131u + (s->rip >> 8);
}

int tcp_connect(struct socket *s, uint32_t ip, uint16_t port)
{
    uint64_t deadline;
    int rc;

    if (!net_ready())
        return -ENETDOWN;
    if (s->state == TCP_ESTABLISHED)
        return -EISCONN;                   /* Linux: повторный connect — ошибка */

    s->rip = ip;
    s->rport = port;
    s->rcv_nxt = 0;
    s->err = 0;
    s->eof = 0;
    s->tx_len = 0;
    s->iss = tcp_isn(s);
    s->snd_una = s->iss;
    s->snd_nxt = s->iss + 1u;              /* SYN занимает один номер      */
    s->state = TCP_SYN_SENT;
    s->syn_retries = 0;
    s->syn_retransmit_at = jiffies_get() + (PIT_HZ * TCP_RETX_MS) / 1000u;

    rc = tcp_xmit(s, TH_SYN, NULL, 0, s->iss);
    if (rc < 0)
        return rc;                         /* ARP не ответил / сети нет    */

    deadline = jiffies_get() + (PIT_HZ * TCP_CONNECT_MS) / 1000u;
    while (s->state == TCP_SYN_SENT && !s->err) {
        net_poll();
        if (s->state != TCP_SYN_SENT || s->err)
            break;
        if (jiffies_get() >= deadline) {
            s->err = -ETIMEDOUT;
            break;
        }
        net_sleep(10);                     /* 10 мс между опросами кольца  */
    }
    if (s->err)
        return s->err;
    return s->state == TCP_ESTABLISHED ? 0 : -ETIMEDOUT;
}

/* Передать данные, дожидаясь подтверждения каждого сегмента (stop-and-wait). */
int tcp_send(struct socket *s, const void *data, uint32_t len)
{
    const uint8_t *p = data;
    uint32_t off = 0;

    while (off < len) {
        uint32_t chunk = len - off;
        int rc;

        if (s->err)
            return off ? (int)off : s->err;
        if (s->state != TCP_ESTABLISHED)
            return off ? (int)off : -ENOTCONN;
        if (chunk > TCP_MSS)
            chunk = TCP_MSS;

        memcpy(s->tx, p + off, chunk);     /* копия — на случай ретрансмита */
        s->tx_seq = s->snd_nxt;
        s->tx_len = chunk;
        s->snd_nxt += chunk;
        s->tx_retries = 0;
        s->tx_retransmit_at = jiffies_get() + (PIT_HZ * TCP_RETX_MS) / 1000u;

        rc = tcp_xmit(s, TH_PSH | TH_ACK, s->tx, chunk, s->tx_seq);
        if (rc < 0)
            return off ? (int)off : rc;

        while (s->tx_len && !s->err) {     /* ждём ACK (его положит tcp_tick
                                            * или tcp_input)               */
            net_poll();
            if (!s->tx_len || s->err)
                break;
            net_sleep(10);
        }
        if (s->err)
            return off ? (int)off : s->err;
        if (s->tx_len)
            return off ? (int)off : -ETIMEDOUT;
        off += chunk;
    }
    return (int)len;
}

/* Закрытие: отправить FIN и дать пиру полсекунды подтвердить его. Ждать
 * дольше нельзя — вызывающий уже закрывает fd и уходит из процесса. */
void tcp_close(struct socket *s)
{
    uint64_t deadline;

    if (s->state != TCP_ESTABLISHED)
        return;
    tcp_xmit(s, TH_FIN | TH_ACK, NULL, 0, s->snd_nxt);
    s->snd_nxt++;
    s->state = TCP_FIN_WAIT;

    deadline = jiffies_get() + PIT_HZ / 2u;
    while (s->state == TCP_FIN_WAIT && jiffies_get() < deadline) {
        net_poll();
        if (s->state != TCP_FIN_WAIT)
            break;
        net_sleep(10);
    }
}

/* --- приём --------------------------------------------------------------- */

/* Ответить ACK без данных — «это подтверждение и запрос одновременно»
 * (дубликат сегмента пира мы узнаём по seq и переспрашиваем заново). */
static void tcp_ack(struct socket *s)
{
    tcp_xmit(s, TH_ACK, NULL, 0, s->snd_nxt);
}

/* tcp_window_update — «окно приёма снова открыто» (Этап 25).
 *
 * Пойман здесь крупный баг: кольцо приёма сокета (SOCK_RXBUF, 4 КиБ)
 * заполняется на любой передаче крупнее буфера, окно уходило в ноль —
 * и приложение, ЧИТАЮЩЕЕ данные из кольца, никогда не сообщало пиру,
 * что место освободилось. Пир ждал window update, который никто не шлел,
 * гость жел данных: вечный deadlock. Все прежние сетевые тесты качали
 * файлы МЕНЬШЕ 4 КиБ (самый крупный — MANIFEST, 3789 байт), поэтому
 * ловушка ждала первого крупного файла — им оказался образ ядра
 * (108 КиБ) в update-test Этапа 25.
 *
 * Чистый ACK (без своих данных) ровно и есть то, что RFC 793 требует
 * присылать при открытии окна; вызывается из rx_take (kernel/net/sock.c),
 * когда читатель освободил заметную долю кольца. */
void tcp_window_update(struct socket *s)
{
    if (s->state == TCP_ESTABLISHED || s->state == TCP_FIN_WAIT)
        tcp_ack(s);
}

/* Сегмент пришёл на закрытый порт: отвечаем RST, как делает любая ОС.
 * Без этого пир повторял бы SYN до своего таймаута. Правила те же, что
 * в RFC 793: если входящий сегмент был с ACK, RST просто берёт их ACK
 * своим seq (иначе — RST|ACK с ack = их seq + длина сегмента). */
static void tcp_rst_for(uint32_t src_ip, uint16_t sport, uint16_t dport,
                        uint32_t ack, uint32_t rseq, int have_ack)
{
    struct socket tmp;

    memset(&tmp, 0, sizeof(tmp));
    tmp.type = SOCK_STREAM;
    tmp.rip = src_ip;
    tmp.rport = sport;
    tmp.lport = dport;
    if (have_ack) {
        tmp.rcv_nxt = 0;
        tcp_xmit(&tmp, TH_RST, NULL, 0, ack);
    } else {
        tmp.rcv_nxt = rseq;
        tcp_xmit(&tmp, TH_RST | TH_ACK, NULL, 0, 0);
    }
}

void tcp_input(uint32_t src_ip, const uint8_t *seg, uint32_t len)
{
    struct socket *s = NULL;
    uint16_t sport, dport;
    uint32_t seq, ack;
    uint8_t flags;
    uint32_t dataoff, dlen;

    if (len < TCP_HDR)
        return;
    /* Контрольная сумма проверяется ПЕРЕД поиском сокета: битый сегмент
     * нельзя пускать даже в state-machine. Псевдозаголовок строится из
     * адресов «от кого — кому» ровно так, как строил отправитель. */
    if (net_csum_pseudo(src_ip, net_ip(), IPPROTO_TCP, seg, len) != 0) {
        static int bad;                   /* лимит: не заливать лог        */
        if (bad++ < 4)
            klog("net: tcp: csum rejected (len=%u)", (unsigned)len);
        return;
    }

    sport = net_rd16(seg);          /* «памятное» чтение здесь ВЕРНО:     */
    dport = net_rd16(seg + 2);      /* порты у нас хранятся в сетевом     */
                                    /* порядке, то есть байты в памяти    */
                                    /* совпадают с проводом (см. sock.h)  */
    /* seq/ack — ДРУГОЕ чтение! Это порядковые НОМЕРА, с ними делают
     * арифметику (rcv_nxt = seq + 1, ack == snd_nxt), поэтому их нужно
     * понимать как числа, а не как байтовую картину. Провод кладёт их
     * big-endian, а net_rd32() читает «как в памяти» (little-endian на
     * x86) — то есть возвращает ПЕРЕВЁРНУТОЕ число. Отсюда классический
     * баг первого дня любой NIC-разработки: SYN-ACK приходит, сокет
     * находится, а условие `ack == snd_nxt` не сходится и соединение
     * «не устанавливается вечно». ntohl() возвращает число к себе. */
    seq = ntohl(net_rd32(seg + 4));
    ack = ntohl(net_rd32(seg + 8));
    flags = seg[13];
    dataoff = (uint32_t)(seg[12] >> 4) * 4u;
    if (dataoff < TCP_HDR || dataoff > len)
        return;
    dlen = len - dataoff;

    for (int i = 0; i < SOCK_MAX; i++)
        if (g_socks[i].used && g_socks[i].type == SOCK_STREAM &&
            g_socks[i].lport == dport && g_socks[i].rport == sport &&
            g_socks[i].rip == src_ip) {
            s = &g_socks[i];
            break;
        }

    if (!s) {
        static int stray;                /* лимит: поздние сегменты после
                                           * закрытия сокета — норма, но
                                           * первые несколько раз покажем */
        if (stray++ < 4)
            klog("net: tcp: no socket for port %u", (unsigned)ntohs(dport));
        if (!(flags & TH_RST))
            tcp_rst_for(src_ip, sport, dport, ack,
                        seq + dlen + ((flags & TH_SYN) ? 1u : 0u),
                        (flags & TH_ACK) != 0);
        return;
    }

    switch (s->state) {
    case TCP_CLOSED:
        return;                            /* уже закрыли — молчим        */

    case TCP_SYN_SENT:
        if ((flags & (TH_SYN | TH_ACK)) == (TH_SYN | TH_ACK) &&
            ack == s->snd_nxt) {
            /* Пир принял наш SYN. Дальше — свой ACK, и соединение есть. */
            s->rcv_nxt = seq + 1u;         /* его SYN съел один номер      */
            s->snd_una = ack;
            s->state = TCP_ESTABLISHED;
            tcp_ack(s);
        } else if (flags & TH_RST) {
            /* Пир сказал «порт закрыт»: SLIRP отвечает RST на закрытые
             * порты, и curl обязан увидеть ECONNREFUSED (код выхода 7). */
            s->err = -ECONNREFUSED;
            s->state = TCP_CLOSED;
        }
        return;

    case TCP_ESTABLISHED:
    case TCP_FIN_WAIT:
        break;
    }

    if (flags & TH_RST) {
        if (s->state != TCP_CLOSED) {
            s->err = s->err ? s->err : -ECONNRESET;
            s->state = TCP_CLOSED;
            klog("net: tcp reset from %u.%u.%u.%u:%u",
                 (unsigned)(src_ip & 0xFF), (unsigned)((src_ip >> 8) & 0xFF),
                 (unsigned)((src_ip >> 16) & 0xFF),
                 (unsigned)(src_ip >> 24), (unsigned)ntohs(sport));
        }
        return;
    }

    if (flags & TH_ACK) {
        if (seq_ge(ack, s->snd_una) && !seq_gt(ack, s->snd_nxt)) {
            s->snd_una = ack;
            if (s->snd_una == s->snd_nxt) {
                s->tx_len = 0;             /* весь сегмент подтверждён    */
                s->tx_retries = 0;
            }
            if (s->state == TCP_FIN_WAIT && s->snd_una == s->snd_nxt)
                s->state = TCP_CLOSED;     /* FIN подтверждён — соединения
                                            * больше нет (без TIME_WAIT:
                                            * мы и так не переиспользуем
                                            * порты в разных системах)     */
        }
        if (s->state == TCP_CLOSED)
            return;
    }

    /* Данные принимаем только строго следующие: всё, что пришло раньше,
     * — дубль, всё, что позже, — «из будущего» (перепорядок, которого у
     * нас не бывает). В обоих случаях отвечаем текущим rcv_nxt: пир по
     * нему поймёт, с какого байта нам нужно. */
    uint32_t fin_seq = seq + dlen;
    int changed = 0;

    if (dlen && seq == s->rcv_nxt) {
        uint32_t space = SOCK_RXBUF - (s->rx_head - s->rx_tail);
        uint32_t take = dlen < space ? dlen : space;

        if (take) {
            uint32_t at = s->rx_head % SOCK_RXBUF;
            uint32_t first = SOCK_RXBUF - at;

            if (first > take)
                first = take;
            memcpy(s->rx + at, (const uint8_t *)seg + dataoff, first);
            memcpy(s->rx, (const uint8_t *)seg + dataoff + first,
                   take - first);
            s->rx_head += take;
            s->rcv_nxt += take;
            changed = 1;
        }
    }

    if ((flags & TH_FIN) && fin_seq == s->rcv_nxt) {
        s->rcv_nxt++;                      /* FIN тоже занимает номер      */
        s->eof = 1;
        changed = 1;
        if (s->state == TCP_FIN_WAIT)
            s->state = TCP_CLOSED;         /* одновременное закрытие       */
    }

    if (changed || dlen)
        tcp_ack(s);                        /* немедленный ACK              */
}

/* --- таймеры ------------------------------------------------------------- */

/* Вызывается из net_poll: проверяет все соединения на «пора повторить».
 * Ждать-ждет именно здесь — а не в задаче: ретрансмит должен уйти, даже
 * если приложение спит (или вовсе не вызывает recv). */
void tcp_tick(void)
{
    uint64_t now = jiffies_get();

    for (int i = 0; i < SOCK_MAX; i++) {
        struct socket *s = &g_socks[i];

        if (!s->used || s->type != SOCK_STREAM)
            continue;

        if (s->state == TCP_SYN_SENT && now >= s->syn_retransmit_at) {
            if (++s->syn_retries > TCP_SYN_RETRIES) {
                s->err = -ETIMEDOUT;
                s->state = TCP_CLOSED;
                klog("net: tcp connect timeout");
                continue;
            }
            tcp_xmit(s, TH_SYN, NULL, 0, s->iss);
            s->syn_retransmit_at = now + (PIT_HZ * TCP_RETX_MS) / 1000u;
        } else if (s->state == TCP_ESTABLISHED && s->tx_len &&
                   now >= s->tx_retransmit_at) {
            if (++s->tx_retries > TCP_TX_RETRIES) {
                s->err = -ETIMEDOUT;
                s->tx_len = 0;
                klog("net: tcp retransmit limit reached");
                continue;
            }
            tcp_xmit(s, TH_PSH | TH_ACK, s->tx, s->tx_len, s->tx_seq);
            s->tx_retransmit_at = now + (PIT_HZ * TCP_RETX_MS) / 1000u;
        }
    }
}
