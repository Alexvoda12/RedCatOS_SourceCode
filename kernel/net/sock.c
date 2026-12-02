/* sock.c — таблица сокетов, их fd-жизнь и UDP (Этап 13: сеть).
 *
 * ЗДЕСЬ ТРИ РОЛИ:
 *   1. владение слотами (массив g_socks — «структура socket в миниатюре»
 *      того, что в Linux ведёт kernel/net/socket.c) и создание fd-объекта
 *      вида FILE_SOCK, чтобы read/write/close обошлись без новых syscall'ов;
 *   2. «ожидание»: read/recv не крутят процессор — они поллят кольцо NIC
 *      через net_poll() и спят короткими кусками (net_sleep);
 *   3. UDP: приход датаграмма кладётся в один слот ожидающего (SIMPLIFIED
 *      без очереди — для DNS-резолвера, которому нужен ровно один ответ,
 *      этого достаточно; очередь — TODO).
 *
 * Сокетное время всегда ограничено: 30 с на чтение, 10 с на
 * соединение и на датаграмм. Это не «плохая вёрстка», а защита: без
 * срока зависшая задача висела бы вечно, а в тестах это выглядело бы как
 * вечный прогон make (там, к счастью, есть внешний timeout).
 */
#include "sock.h"
#include "net.h"
#include "pit.h"
#include "kprintf.h"
#include "string.h"
#include "heap.h"
#include "syscall.h"   /* errno: ENOTSOCK/ENFILE/ETIMEDOUT/... */
#include "task.h"      /* прерывание в ожидании данных (§14.9)  */

/* Сколько ждать (в тиках): чтение TCP, отклик на соединение, датаграмм.
 * RX = 30 с, а не 120: единственный наш STREAM-клиент — curl, и его -m
 * прервать заблокированный recv() не может (сигналов в системе нет),
 * так что этот срок — настоящий дедлайн операции. Полевой отчёт (§18.5):
 * усохшая NAT-связка VirtualBox молчала минутами, обновление висело
 * без единой строки до ручного Ctrl+C. 30 с тишины посреди HTTP-обмена
 * — это уже мёртвый пир, а не медленный. */
#define RX_WAIT_TICKS  (30u * PIT_HZ)
#define CONNECT_TICKS  (10u * PIT_HZ)
#define DGRAM_WAIT_TICKS (10u * PIT_HZ)
#define POLL_SLEEP_MS  10u

struct socket g_socks[SOCK_MAX];

/* --- слоты и порты ------------------------------------------------------- */

uint16_t sock_pick_port(void)
{
    /* Эфемерный диапазон как у Linux (32768..60999, мы берём 49152+).
     * Порт выбирается в сетевом порядке байт, потому что сравнивать его
     * придётся с полем dport входящего сегмента — а оно там сетевое. */
    static uint32_t next = 49152;

    for (int tries = 0; tries < 16384; tries++) {
        uint32_t cand = next++;
        uint16_t p = htons((uint16_t)cand);
        int busy = 0;

        if (next > 65535)
            next = 49152;
        for (int i = 0; i < SOCK_MAX; i++)
            if (g_socks[i].used && g_socks[i].lport == p) {
                busy = 1;
                break;
            }
        if (!busy)
            return p;
    }
    return 0;
}

struct vfs_file *sock_file_new(int type)
{
    struct socket *s = NULL;
    struct vfs_file *f;

    for (int i = 0; i < SOCK_MAX; i++)
        if (!g_socks[i].used) {
            s = &g_socks[i];
            break;
        }
    if (!s)
        return NULL;                       /* caller вернёт -ENFILE        */

    memset(s, 0, sizeof(*s));
    s->used = 1;
    s->type = type;
    s->state = TCP_CLOSED;
    s->lport = sock_pick_port();
    if (!s->lport) {
        s->used = 0;
        return NULL;
    }

    /* fd-объект строится ровно как конец пайпа (см. pipe_open): свой
     * kmalloc, refs = 1, kind = FILE_SOCK. */
    f = (struct vfs_file *)kmalloc(sizeof(*f));
    if (!f) {
        s->used = 0;
        return NULL;
    }
    memset(f, 0, sizeof(*f));
    f->kind = FILE_SOCK;
    f->access = ACC_R | ACC_W;             /* сокет и читается, и пишется  */
    f->refs = 1;
    f->sock = s;
    return f;
}

void sock_release(struct socket *s)
{
    if (!s || !s->used)
        return;
    if (s->type == SOCK_STREAM)
        tcp_close(s);                      /* последний FIN, полсекунды    */
    memset(s, 0, sizeof(*s));
}

/* --- чтение/запись ------------------------------------------------------- */

static int rx_used(const struct socket *s)
{
    return (int)(s->rx_head - s->rx_tail);
}

/* Скопировать из приёмного кольца (оно кольцевое: хвост байтов может
 * лежать у самого начала массива — отсюда два memcpy, как в ring_copy). */
static int rx_take(struct socket *s, void *buf, uint32_t len)
{
    int used = rx_used(s);
    uint32_t n, at, first;

    if (used <= 0)
        return 0;
    n = (uint32_t)used;
    if (len < n)
        n = len;
    at = s->rx_tail % SOCK_RXBUF;
    first = SOCK_RXBUF - at;
    if (first > n)
        first = n;
    memcpy(buf, s->rx + at, first);
    if (n > first)
        memcpy((uint8_t *)buf + first, s->rx, n - first);
    s->rx_tail += n;

    /* Объявляем пиру открытие окна (Этап 25, tcp.c: tcp_window_update):
     * когда кольцо было забито в ноль, пир сам места не увидит — ждал бы
     * вечно. Пол-кольца — порог «заметно освободили»: на мелких чтениях
     * пачка чистых ACK'ов не нужна, а на крупных поток не захлебнётся. */
    if ((uint32_t)used == SOCK_RXBUF || n >= SOCK_RXBUF / 2)
        tcp_window_update(s);
    return (int)n;
}

/* Общий цикл ожидания «пока в сокете не появятся данные»: опрос кольца,
 * проверка ошибок/EOF/срока, короткий сон. Здесь же видно, почему
 * packet-driven пробуждение не нужно: всё равно каждый опрос идёт здесь. */
static int wait_data(struct socket *s, int (*ready)(struct socket *),
                     uint64_t ticks)
{
    uint64_t deadline = jiffies_get() + ticks;

    while (!ready(s)) {
        /* Прерван по Ctrl+C (§14.9) — выходим из опроса и умираем. */
        struct task *self = task_current();
        if (self && self->killed)
            task_exit(TASK_EXIT_INTERRUPTED);
        net_poll();
        if (ready(s))
            break;
        if (s->err)
            return s->err;
        if (jiffies_get() >= deadline)
            return -ETIMEDOUT;
        net_sleep(POLL_SLEEP_MS);
    }
    return 0;
}

static int ring_ready(struct socket *s)
{
    return rx_used(s) > 0 || s->eof;
}

static int dgram_ready(struct socket *s)
{
    return s->dgram_valid;
}

int sock_read(struct socket *s, void *buf, uint32_t len)
{
    if (s->type == SOCK_DGRAM)
        return sock_recvfrom(s, buf, len, NULL);

    /* Сокет есть, соединения нет и буфер пуст — это не «подожди», а
     * ошибка (иначе read() на свежем сокете завис бы на 30 секунд). */
    if (rx_used(s) == 0 && s->state == TCP_CLOSED && !s->eof && !s->err)
        return -ENOTCONN;

    if (rx_used(s) == 0) {
        int rc = wait_data(s, ring_ready, RX_WAIT_TICKS);
        if (rc != 0 && rx_used(s) == 0)
            return rc;                     /* err / ETIMEDOUT / FIN→0      */
    }
    if (rx_used(s) > 0)
        return rx_take(s, buf, len);
    return 0;                              /* eof: FIN подтверждён         */
}

int sock_write(struct socket *s, const void *buf, uint32_t len)
{
    if (s->type == SOCK_DGRAM)
        return -ENOTCONN;                  /* без адреса слать некуда      */
    if (s->err)
        return s->err;
    if (s->state != TCP_ESTABLISHED)
        return -ENOTCONN;
    return tcp_send(s, buf, len);
}

/* --- подвызовы SYS_SOCKETCALL -------------------------------------------- */

int sock_connect(struct socket *s, uint32_t ip, uint16_t port)
{
    if (s->type == SOCK_DGRAM) {
        /* connect() на UDP — «запомнить адрес пира» (POSIX), тогда
         * send() без адреса и recv() от того же пира будут работать. */
        s->rip = ip;
        s->rport = port;
        return 0;
    }
    return tcp_connect(s, ip, port);
}

int sock_sendto(struct socket *s, const void *buf, uint32_t len,
                uint32_t dip, uint16_t dport)
{
    if (s->type == SOCK_DGRAM) {
        if (dip == 0) {                    /* адрес не передан → «connect» */
            if (s->rip == 0)
                return -ENOTCONN;
            dip = s->rip;
            dport = s->rport;
        }
        return net_udp_send(s->lport, dip, dport, buf, len);
    }
    /* SIMPLIFIED: для STREAM адрес в sendto игнорируется — соединение
     * обязано быть установлено connect'ом (Linux здесь сделал бы implicit
     * connect, но curl такого не использует). */
    if (dip != 0 && s->state != TCP_ESTABLISHED)
        return -ENOTCONN;
    return sock_write(s, buf, len);
}

int sock_recvfrom(struct socket *s, void *buf, uint32_t len,
                  struct sockaddr_in *from)
{
    int n;

    if (s->type == SOCK_DGRAM) {
        int rc = wait_data(s, dgram_ready, DGRAM_WAIT_TICKS);

        if (rc != 0 && !s->dgram_valid)
            return rc;
        n = (int)(s->dgram_len < len ? s->dgram_len : len);
        memcpy(buf, s->dgram, n);
        s->dgram_valid = 0;
    } else {
        n = sock_read(s, buf, len);
        if (n < 0)
            return n;
    }

    if (from) {                            /* от кого пришло (для UDP)     */
        from->sin_family = AF_INET;
        from->sin_port = s->rport;
        from->sin_addr = s->rip;
        memset(from->sin_zero, 0, sizeof(from->sin_zero));
    }
    return n;
}

/* --- приход UDP ---------------------------------------------------------- */

void udp_input(uint32_t src_ip, uint16_t sport, uint16_t dport,
               const uint8_t *payload, uint32_t len)
{
    for (int i = 0; i < SOCK_MAX; i++) {
        struct socket *s = &g_socks[i];

        if (!s->used || s->type != SOCK_DGRAM || s->lport != dport)
            continue;
        s->dgram_len = len < DGRAM_MAX ? len : DGRAM_MAX;
        memcpy(s->dgram, payload, s->dgram_len);
        s->dgram_valid = 1;
        s->rip = src_ip;                   /* «от кого» — для recvfrom     */
        s->rport = sport;
        return;
    }
    /* На незанятый порт полагается ICMP port unreachable — не делаем
     * (TODO): для клиента это только лишний трафик, а слушателей у нас
     * всё равно не бывает. */
}
