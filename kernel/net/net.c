/* net.c — Ethernet, ARP, IPv4, ICMP и отправка UDP (Этап 13: сеть).
 *
 * ФАЙЛ — «набор линий» между железом (nic.c → rtl8139.c/pcnet.c) и транспортами
 * (tcp.c/sock.c). Он же хранит адреса интерфейса: ядерные IP/маску/шлюз
 * мы берём из /etc/net.conf — так, как это делает netplan/ifupdown в
 * настоящих дистрибутивах (DHCP — TODO, он отдельная большая тема).
 *
 * ЧТО ЗДЕСЬ ЕСТЬ:
 *   · net_init   — PCI + карта + конфигурация (один раз при загрузке);
 *   · net_poll   — вычитать кольцо NIC → разобрать кадр → отдать стеку;
 *   · ARP        — таблица + резолвер с ретраями (без него не отправить
 *                  ни одного unicast-кадра: MAC-адрес знать никто не обязан);
 *   · IPv4 TX    — маршрут «в свою подсеть напрямую, иначе через шлюз»;
 *   · IPv4 RX    — фильтр «кадр для меня», контрольная сумма, демукс по
 *                  протоколу на ICMP/TCP/UDP;
 *   · ICMP echo  — чтобы работал ping (полезно и как кирпич, и как тест).
 *
 * ЧЕГО ЗДЕСЬ НЕТ (и почему): фрагментации — MTU у нас 1500, а всё, что
 * мы отправляем, меньше (SIMPLIFIED: чужие фрагменты отбрасываем и логом
 * отмечаем); IGMP/IPv6 — не входят в объём «выйти в интернет по проводу».
 */
#include "net.h"
#include "nic.h"                            /* диспетчер драйверов NIC     */
#include "pci.h"
#include "vfs.h"
#include "task.h"
#include "irq.h"
#include "pit.h"
#include "kprintf.h"
#include "string.h"
#include "syscall.h"   /* errno: ENETDOWN/EHOSTUNREACH/... */

/* --- заголовки кадров ----------------------------------------------------
 * Packed: Ethernet/ARP от природы не выровнены по 4 байта (ARP в кадре
 * начинается со смещения 14), и полагаться на выравнивание ядро не может.
 * x86 читает и по 2 байта — здесь просто фиксируем layout. */
struct eth_hdr {
    uint8_t  dst[6];
    uint8_t  src[6];
    uint16_t type;
} __attribute__((packed));

struct ip_hdr {
    uint8_t  ihl_ver;      /* старшая тетрада = 4 (версия), младая = IHL   */
    uint8_t  tos;
    uint16_t tot_len;
    uint16_t id;
    uint16_t frag;         /* флаги (13) + смещение (13)                   */
    uint8_t  ttl;
    uint8_t  proto;
    uint16_t csum;
    uint32_t src;
    uint32_t dst;
} __attribute__((packed));

struct arp_hdr {
    uint16_t htype;
    uint16_t ptype;
    uint8_t  hlen;
    uint8_t  plen;
    uint16_t op;
    uint8_t  sha[6];
    uint32_t spa;
    uint8_t  tha[6];
    uint32_t tpa;
} __attribute__((packed));

struct icmp_hdr {
    uint8_t  type;
    uint8_t  code;
    uint16_t csum;
    uint16_t id;
    uint16_t seq;
} __attribute__((packed));

#define ARP_CACHE 8
#define CONF_SIZE 512

/* --- состояние интерфейса ------------------------------------------------ */

static int      g_ready;                 /* карта + адреса                 */
static int      g_in_poll;               /* reentrancy-guard для net_poll  */
static uint32_t g_ip, g_mask, g_gw;      /* в сетевом порядке байт         */
static uint16_t g_ip_id;                 /* счётчик идентификаторов IP     */
static uint8_t  g_mac[6];
static uint8_t  g_frame[ETH_FRAME_MAX];  /* общий TX-кадр (стек однопоточный) */
static uint8_t  g_icmp[600];             /* буфер ответа на ping           */
/* Состояние самопроверки ICMP (icmp_selftest): id/seq нашего эхо-запроса
 * хранятся в СЕТЕВОМ порядке — ровно так, как они лежат в пакете, чтобы
 * сверка читалась одним net_rd16 без лишних преобразований. */
static uint16_t g_icmp_echo_id;
static uint16_t g_icmp_echo_seq;
static int      g_icmp_echo_pending;

static struct {
    uint32_t ip;
    uint8_t  mac[6];
    int      used;
    uint64_t ts;                         /* когда учили — для устаревания  */
} g_arp[ARP_CACHE];

int      net_ready(void)      { return g_ready; }
uint32_t net_ip(void)         { return g_ip; }
uint32_t net_mask(void)       { return g_mask; }
uint32_t net_gw(void)         { return g_gw; }

/* Прочитать два байта как их трактует процессор (LE): значение,
 * совпадающее с представлением поля в сетевом порядке байт. */
uint16_t net_rd16(const void *p)
{
    uint16_t v;
    memcpy(&v, p, 2);
    return v;
}

uint32_t net_rd32(const void *p)
{
    uint32_t v;
    memcpy(&v, p, 4);
    return v;
}

/* "10.0.2.15" → in_addr. Разбор руками: в libc/ядре нет ни sscanf, ни
 * atoi (это по-прежнему минималистичная система). */
int net_ip_from_str(const char *s, uint32_t *out)
{
    uint32_t b[4];

    for (int i = 0; i < 4; i++) {
        uint32_t v = 0;
        int digits = 0;

        if (*s < '0' || *s > '9')
            return -1;
        while (*s >= '0' && *s <= '9') {
            v = v * 10u + (uint32_t)(*s - '0');
            if (v > 255 || ++digits > 3)
                return -1;
            s++;
        }
        b[i] = v;
        if (i < 3) {
            if (*s != '.')
                return -1;
            s++;
        }
    }
    if (*s != 0 && *s != ' ' && *s != '\t' && *s != '\r' && *s != '\n')
        return -1;                        /* мусор после четвёртого октета */

    /* Запоминаем ТАК, чтобы в памяти лежали байты 10,0,2,15 — то есть
     * как их пишет сеть. На little-endian это битооборот числа. */
    *out = b[0] | (b[1] << 8) | (b[2] << 16) | (b[3] << 24);
    return 0;
}

/* --- контрольные суммы --------------------------------------------------- */

/* Сложить 16-битные слова в big-endian-истолковании (RFC 1071): старший
 * байт байтовой пары — старшая половина слова. Чётную длину разбиваем
 * как есть, нечётную — дополняем нулевым младшим байтом. */
static uint32_t sum_be(const uint8_t *p, uint32_t len, uint32_t acc)
{
    while (len > 1) {
        acc += ((uint32_t)p[0] << 8) | p[1];
        p += 2;
        len -= 2;
    }
    if (len)                               /* хвостовой байт + implicit 0  */
        acc += (uint32_t)p[0] << 8;
    return acc;
}

static uint32_t csum_fold(uint32_t s)
{
    while (s >> 16)
        s = (s & 0xFFFFu) + (s >> 16);
    return s;
}

uint16_t net_csum(const void *buf, uint32_t len)
{
    /* htons(~сумма): запись uint16-присваиванием на LE положит в память
     * ровно те байты, которых ждёт wire-format (RFC 1071 требует, чтобы
     * поле лежало в big-endian). */
    return htons((uint16_t)~csum_fold(sum_be(buf, len, 0)));
}

uint16_t net_csum_pseudo(uint32_t src, uint32_t dst, uint8_t proto,
                         const void *seg, uint32_t len)
{
    /* Псевдозаголовок IPv4: src(4) dst(4) 0(1) proto(1) len(2).
     * «0 + proto» — одно 16-битное слово, его значение равно proto. */
    uint32_t s = sum_be((const uint8_t *)&src, 4, 0);

    s = sum_be((const uint8_t *)&dst, 4, s);
    s += proto;
    s += len;                              /* длина — уже «BE-значение»    */
    s = sum_be(seg, len, s);
    return htons((uint16_t)~csum_fold(s));
}

/* --- ARP ----------------------------------------------------------------- */

static int arp_cache_get(uint32_t ip, uint8_t mac[6])
{
    for (int i = 0; i < ARP_CACHE; i++)
        if (g_arp[i].used && g_arp[i].ip == ip) {
            memcpy(mac, g_arp[i].mac, 6);
            return 0;
        }
    return -1;
}

static void arp_learn(uint32_t ip, const uint8_t *mac)
{
    if (ip == 0)
        return;                            /* 0.0.0.0 — не адрес           */
    int slot = -1;

    for (int i = 0; i < ARP_CACHE; i++) {
        if (g_arp[i].used && g_arp[i].ip == ip) {
            slot = i;
            break;
        }
        if (!g_arp[i].used && slot < 0)
            slot = i;                      /* есть свободный слот          */
    }
    if (slot < 0) {                        /* все заняты — вытесняем LRU   */
        uint64_t old = g_arp[0].ts;
        slot = 0;
        for (int i = 1; i < ARP_CACHE; i++)
            if (g_arp[i].ts < old) {
                old = g_arp[i].ts;
                slot = i;
            }
    }
    g_arp[slot].used = 1;
    g_arp[slot].ip = ip;
    g_arp[slot].ts = jiffies_get();
    memcpy(g_arp[slot].mac, mac, 6);
}

/* Широковещательный ARP-запрос: «кто имеет IP <ip>?». Ноль в полях
 * назначения — по RFC 826 именно так и делается: адрес получателя мы
 * ищем, поэтому его там ещё нет. */
static int arp_request(uint32_t ip)
{
    uint8_t buf[ETH_HLEN + sizeof(struct arp_hdr)];
    struct eth_hdr *eth = (struct eth_hdr *)buf;
    struct arp_hdr *arp = (struct arp_hdr *)(buf + ETH_HLEN);

    memset(eth->dst, 0xFF, ETH_ALEN);
    memcpy(eth->src, g_mac, ETH_ALEN);
    eth->type = htons(ETH_P_ARP);

    arp->htype = htons(1);                 /* Ethernet                     */
    arp->ptype = htons(ETH_P_IP);
    arp->hlen = ETH_ALEN;
    arp->plen = 4;
    arp->op = htons(ARPOP_REQUEST);
    memcpy(arp->sha, g_mac, ETH_ALEN);
    arp->spa = g_ip;
    memset(arp->tha, 0, ETH_ALEN);
    arp->tpa = ip;

    return nic_send(buf, sizeof(buf));
}

static void arp_reply_to(uint32_t tpa, const uint8_t *thost)
{
    uint8_t buf[ETH_HLEN + sizeof(struct arp_hdr)];
    struct eth_hdr *eth = (struct eth_hdr *)buf;
    struct arp_hdr *arp = (struct arp_hdr *)(buf + ETH_HLEN);

    memcpy(eth->dst, thost, ETH_ALEN);     /* на MAC того, кто спросил    */
    memcpy(eth->src, g_mac, ETH_ALEN);
    eth->type = htons(ETH_P_ARP);

    arp->htype = htons(1);
    arp->ptype = htons(ETH_P_IP);
    arp->hlen = ETH_ALEN;
    arp->plen = 4;
    arp->op = htons(ARPOP_REPLY);
    memcpy(arp->sha, g_mac, ETH_ALEN);
    arp->spa = g_ip;
    memcpy(arp->tha, thost, ETH_ALEN);
    arp->tpa = tpa;
    nic_send(buf, sizeof(buf));
}

static void arp_input(const uint8_t *frame, uint32_t len)
{
    if (len < ETH_HLEN + sizeof(struct arp_hdr))
        return;
    const struct arp_hdr *arp = (const struct arp_hdr *)(frame + ETH_HLEN);

    if (ntohs(arp->htype) != 1 || ntohs(arp->ptype) != ETH_P_IP ||
        arp->hlen != ETH_ALEN || arp->plen != 4)
        return;
    if (arp->op != htons(ARPOP_REQUEST) && arp->op != htons(ARPOP_REPLY))
        return;

    /* Любой ARP-пакет — это чей-то официальный MAC: запоминаем его
     * (в ответах — точно, в запросах — поле sha никто не подделывает,
     * иначе ему просто не поверят). Так таблица учится пассивно. */
    arp_learn(arp->spa, arp->sha);

    if (arp->op == htons(ARPOP_REQUEST) && arp->tpa == g_ip)
        arp_reply_to(arp->spa, arp->sha);  /* «это мой адрес, вот MAC»     */
}

int net_arp_lookup(uint32_t ip, uint8_t mac[6])
{
    if (arp_cache_get(ip, mac) == 0)
        return 0;
    if (!g_ready)
        return -ENETDOWN;

    /* Три запроса с паузой в секунду: честно ждём через net_poll+
     * net_sleep, а не крутим пустой цикл — CPU в это время отдаётся
     * другим задачам, а кольцо NIC тем временем копит ответы. */
    for (int attempt = 0; attempt < 3; attempt++) {
        if (arp_request(ip) != 0)
            return -EHOSTUNREACH;
        for (int i = 0; i < 50; i++) {     /* ~1 с: 50 × 20 мс            */
            net_sleep(20);
            net_poll();
            if (arp_cache_get(ip, mac) == 0)
                return 0;
        }
    }
    return -EHOSTUNREACH;
}

/* --- IPv4: отправка ------------------------------------------------------ */

static void ip_input(const uint8_t *frame, uint32_t len);   /* вниз по файлу */

int net_ip_send(uint32_t dst, uint8_t proto, const void *payload,
                uint32_t len)
{
    uint8_t dmac[ETH_ALEN];

    if (!g_ready)
        return -ENETDOWN;
    if (len > 1500u - sizeof(struct ip_hdr))
        return -EINVAL;                    /* в один IP-пакет не влезает   */

    if (g_ip != 0 && dst == g_ip) {
        /* Пакет САМОМУ СЕБЕ: в эфир не уходит, разбирается локально —
         * классическая петля loopback без отдельного интерфейса. Раньше
         * такой пакет уходил в эфир и висел на ARP-запросе «кто имеет
         * мой же адрес»; теперь это дешёвый способ проверить приём и
         * ответ изнутри (icmp_selftest): slirp входящий ICMP в гость не
         * пробрасывает, и внешним пингом echo-reply не проверить. */
        memcpy(dmac, g_mac, ETH_ALEN);
    } else if (dst == 0xFFFFFFFFu || (dst | g_mask) == 0xFFFFFFFFu) {
        /* Широковещание: ограниченное (255.255.255.255) или
         * адресный broadcast подсети (10.0.2.255) → MAC ff:ff:ff:ff:ff:ff,
         * ARP для этого не нужен. */
        memset(dmac, 0xFF, ETH_ALEN);
    } else {
        /* Маршрутизация — вся, что нам нужна: чужая подсеть → шлюз,
         * своя → напрямую. В обоих случаях MAC узнаём по ARP. */
        uint32_t via = ((dst & g_mask) == (g_ip & g_mask)) ? dst : g_gw;

        if (via == 0)
            return -ENETUNREACH;           /* адреса нет, шлюза нет        */
        if (net_arp_lookup(via, dmac) != 0)
            return -EHOSTUNREACH;          /* никто не отвечает на ARP     */
    }

    struct eth_hdr *eth = (struct eth_hdr *)g_frame;
    struct ip_hdr *ip = (struct ip_hdr *)(g_frame + ETH_HLEN);

    memcpy(eth->dst, dmac, ETH_ALEN);
    memcpy(eth->src, g_mac, ETH_ALEN);
    eth->type = htons(ETH_P_IP);

    ip->ihl_ver = 0x45;                    /* версия 4, IHL = 5 (20 байт)  */
    ip->tos = 0;
    ip->tot_len = htons((uint16_t)(sizeof(struct ip_hdr) + len));
    ip->id = htons(g_ip_id++);
    ip->frag = htons(0x4000);              /* DF: фрагментировать не будем */
    ip->ttl = 64;
    ip->proto = proto;
    ip->csum = 0;
    ip->src = g_ip;
    ip->dst = dst;
    ip->csum = net_csum(ip, sizeof(struct ip_hdr));

    memcpy(g_frame + ETH_HLEN + sizeof(struct ip_hdr), payload, len);

    if (g_ip != 0 && dst == g_ip) {
        /* Кадр уже полностью собран — разбираем свой же. Указатель frame
         * в ip_input ведёт на g_frame, но вложенный net_ip_send (ответ
         * ICMP) перезапишет буфер только ПОСЛЕ того, как icmp_input
         * скопирует запрос себе, а ip_input после диспетчеризации больше
         * ничего не читает. */
        ip_input(g_frame, ETH_HLEN + sizeof(struct ip_hdr) + len);
        return 0;
    }

    {
        int rc = nic_send(g_frame,
                              ETH_HLEN + sizeof(struct ip_hdr) + len);

        /* Ошибка передачи — редкость (кольцо TX почти всегда свободно),
         * но молчаливый отказ искать невозможно: пишем, ограничивая
         * частоту, чтобы не заливать лог при сетевом шторме. */
        if (rc < 0) {
            static int failed;

            if (failed++ < 4)
                klog("net: tx failed (rc=%d)", rc);
        }
        return rc;
    }
}

int net_udp_send(uint16_t sport, uint32_t dip, uint16_t dport,
                 const void *payload, uint32_t len)
{
    if (len > 1472u)
        return -EINVAL;                    /* 1500 - IP(20) - UDP(8)       */

    /* UDP-заголовок: длина включает сам заголовок, контрольная сумма
     * по IPv4 необязательна, но мы её считаем — так честнее и славится
     * тем, что все проверяющие её стеки (SLIRP — тоже) ничего не режут. */
    uint8_t buf[1480];
    struct udp_lite { uint16_t sport, dport, len, csum; } __attribute__((packed));
    struct udp_lite *u = (struct udp_lite *)buf;

    u->sport = sport;
    u->dport = dport;
    u->len = htons((uint16_t)(8 + len));
    u->csum = 0;
    memcpy(buf + 8, payload, len);

    u->csum = net_csum_pseudo(g_ip, dip, IPPROTO_UDP, buf, 8 + len);
    if (u->csum == 0)
        u->csum = 0xFFFF;                  /* 0 означает «суммы нет»       */

    return net_ip_send(dip, IPPROTO_UDP, buf, 8 + len);
}

/* --- IPv4: приём --------------------------------------------------------- */

static void icmp_input(const uint8_t *p, uint32_t len, uint32_t src)
{
    if (len < sizeof(struct icmp_hdr))
        return;

    if (p[0] == ICMP_ECHOREPLY) {
        /* Ответ на НАШ эхо-запрос (см. icmp_selftest): сверяем id/seq,
         * прочие ответы пропускаем — своих пингов наружу мы не шлём. */
        if (g_icmp_echo_pending &&
            net_rd16(p + 4) == g_icmp_echo_id &&
            net_rd16(p + 6) == g_icmp_echo_seq) {
            g_icmp_echo_pending = 0;
            klog("net: icmp: echo-reply ok (selftest, %u bytes)",
                 (unsigned)len);
        }
        return;
    }
    if (p[0] != ICMP_ECHO || len > sizeof(g_icmp))
        return;

    /* Ответ на ping: тот же пакет, бит type=0 и заново посчитанная
     * сумма (данные остаются как были — по ним проверяют целостность). */
    memcpy(g_icmp, p, len);
    g_icmp[0] = ICMP_ECHOREPLY;
    g_icmp[2] = 0;
    g_icmp[3] = 0;
    uint16_t c = net_csum(g_icmp, len);
    memcpy(g_icmp + 2, &c, 2);
    net_ip_send(src, IPPROTO_ICMP, g_icmp, len);
}

/* Самопроверка ICMP при загрузке: шлём эхо-запрос САМОМУ СЕБЕ. Пакет не
 * покидает стек (локальная ветка в net_ip_send), зато проходит весь путь
 * целиком: собрали → разобрали как запрос → ответили → разобрали как
 * ответ. Внешним пингом это не проверить — slirp входящий ICMP в гость
 * не пробрасывает, — поэтому вместо молчаливой надежды «код вроде
 * правильный» здесь одна строка лога, на которую и смотрит net-test. */
static void icmp_selftest(void)
{
    uint8_t req[32];
    uint16_t c;

    memset(req, 0, sizeof(req));
    req[0] = ICMP_ECHO;
    g_icmp_echo_id = htons(0x5243);            /* «RC» — наша метка        */
    g_icmp_echo_seq = htons(1);
    memcpy(req + 4, &g_icmp_echo_id, 2);
    memcpy(req + 6, &g_icmp_echo_seq, 2);
    memcpy(req + 8, "RedCatOS icmp selftest", 22);
    c = net_csum(req, sizeof(req));            /* как положено, хотя наш
                                                * разбор запроса сумму и
                                                * не проверяет            */
    memcpy(req + 2, &c, 2);

    g_icmp_echo_pending = 1;
    if (net_ip_send(g_ip, IPPROTO_ICMP, req, sizeof(req)) != 0) {
        g_icmp_echo_pending = 0;
        klog("net: icmp: selftest send failed");
        return;
    }
    if (g_icmp_echo_pending) {                 /* ответ не пришёл          */
        g_icmp_echo_pending = 0;
        klog("net: icmp: echo-reply MISSING — selftest failed");
    }
}

static void udp_demux(uint32_t src, const uint8_t *p, uint32_t len)
{
    if (len < 8)
        return;
    uint16_t sport = net_rd16(p);          /* в сетевом порядке — как в IP */
    uint16_t dport = net_rd16(p + 2);
    uint16_t ulen = ntohs(net_rd16(p + 4));
    uint16_t csum = net_rd16(p + 6);

    if (ulen < 8 || ulen > len)
        return;
    if (csum != 0 &&                     /* 0 = отправитель не считал     */
        net_csum_pseudo(src, g_ip, IPPROTO_UDP, p, ulen) != 0) {
        static int bad;                   /* лимит: не заливать лог        */
        if (bad++ < 4)
            klog("net: udp: csum rejected (len=%u)", (unsigned)ulen);
        return;                           /* битый датаграмм — не принимаем */
    }

    udp_input(src, sport, dport, p + 8, ulen - 8);
}

static void ip_input(const uint8_t *frame, uint32_t len)
{
    if (len < ETH_HLEN + sizeof(struct ip_hdr))
        return;
    const struct ip_hdr *ip = (const struct ip_hdr *)(frame + ETH_HLEN);

    if ((ip->ihl_ver >> 4) != 4)
        return;
    uint32_t ihl = (uint32_t)(ip->ihl_ver & 0x0F) * 4u;
    if (ihl != sizeof(struct ip_hdr)) {
        klog("net: ip options not supported (ihl=%u) — dropped",
             (unsigned)(ihl / 4));
        return;                            /* опции: TODO, покамест режем   */
    }
    if (net_csum(ip, sizeof(struct ip_hdr)) != 0) {
        static int bad;                   /* лимит: не заливать лог        */
        if (bad++ < 4)
            klog("net: ip: csum rejected");
        return;                            /* контрольная сумма не сошлась */
    }
    uint32_t tot = ntohs(ip->tot_len);
    if (tot < ihl || ETH_HLEN + tot > len)
        return;

    uint32_t dst = ip->dst;
    if (dst != g_ip && dst != 0xFFFFFFFFu && (dst | g_mask) != 0xFFFFFFFFu)
        return;                            /* кадр не для нас              */

    uint16_t frag = ntohs(ip->frag);
    if ((frag & 0x3FFFu) != 0) {           /* MF или смещение != 0         */
        static int logged;
        if (!logged++)                     /* лог один раз, а не на каждый  */
            klog("net: fragmented ip dropped (reassemble — TODO)");
        return;
    }

    const uint8_t *pl = (const uint8_t *)ip + ihl;
    uint32_t plen = tot - ihl;

    switch (ip->proto) {
    case IPPROTO_ICMP:
        icmp_input(pl, plen, ip->src);
        break;
    case IPPROTO_TCP:
        tcp_input(ip->src, pl, plen);
        break;
    case IPPROTO_UDP:
        udp_demux(ip->src, pl, plen);
        break;
    default:
        break;                            /* прочие протоколы молча режем   */
    }
}

static void eth_input(const uint8_t *frame, uint32_t len)
{
    if (len < ETH_HLEN)
        return;
    const struct eth_hdr *eth = (const struct eth_hdr *)frame;

    /* Принимаем только свой MAC и широковещание: чип и так это умеет
     * (AcceptMyPhys/AcceptBroadcast), но проверяем и здесь — вдруг
     * режим приёма однажды расширим. */
    if (memcmp(eth->dst, g_mac, ETH_ALEN) != 0 &&
        eth->dst[0] != 0xFF)
        return;

    switch (ntohs(eth->type)) {
    case ETH_P_ARP:
        arp_input(frame, len);
        break;
    case ETH_P_IP:
        ip_input(frame, len);
        break;
    default:
        break;
    }
}

/* --- опрос и конфигурация ------------------------------------------------ */

void net_poll(void)
{
    if (!g_ready || g_in_poll)
        return;
    g_in_poll = 1;                         /* не даём стеку «опросить себя
                                            * самого» из обработчика        */

    static uint8_t frame[1600];
    int n;

    while ((n = nic_recv(frame, sizeof(frame))) > 0)
        eth_input(frame, (uint32_t)n);
    tcp_tick();                            /* ретрансмиты и таймауты TCP   */

    g_in_poll = 0;
}

void net_sleep(uint32_t ms)
{
    uint64_t ticks = ((uint64_t)ms + 9u) / 10u;   /* ~10 мс на тик         */
    struct task *t;

    if (ticks == 0)
        ticks = 1;
    t = task_current();
    if (!t) {                              /* вне задачи — просто ждём тик */
        wait_ms(ms);
        return;
    }

    /* Сон с дедлайном — та же схема, что в sys_nanosleep: срок и переход
     * в BLOCKED в одной секции с запретом прерываний (иначе IRQ0 мог бы
     * «проспать» пробуждение, пока мы ставили флаг). */
    uint32_t fl = irq_save();
    t->wake_jiffies = jiffies_get() + ticks;
    t->block_obj = TASK_ON_TIMER;
    t->state = TASK_BLOCKED;
    irq_restore(fl);
    schedule();
}

/* Разбор /etc/net.conf: «ключ значение», строки с # — комментарии.
 * Формат сознательно текстовый и похож на sysctl/ifupdown: его можно
 * поправить в живой системе, не пересобирая образ. */
static int net_read_conf(void)
{
    struct vfs_file *f = vfs_open("/etc/net.conf");
    char buf[CONF_SIZE];
    int n, got = 0;

    if (!f)
        return -1;
    n = vfs_file_read(f, buf, CONF_SIZE - 1);
    vfs_file_close(f);
    if (n <= 0)
        return -1;
    buf[n] = 0;

    char *p = buf;
    while (*p) {
        char *eol = strchr(p, '\n');
        if (eol)
            *eol = 0;
        while (*p == ' ' || *p == '\t')
            p++;
        if (*p && *p != '#') {
            char *key = p;
            while (*p && *p != ' ' && *p != '\t')
                p++;
            if (*p) {
                *p++ = 0;
                while (*p == ' ' || *p == '\t')
                    p++;
            }
            uint32_t v;
            if (!strcmp(key, "address") && net_ip_from_str(p, &v) == 0) {
                g_ip = v;
                got |= 1;
            } else if (!strcmp(key, "netmask") &&
                       net_ip_from_str(p, &v) == 0) {
                g_mask = v;
                got |= 2;
            } else if (!strcmp(key, "gateway") &&
                       net_ip_from_str(p, &v) == 0) {
                g_gw = v;
                got |= 4;
            } else {
                klog("net: bad line in /etc/net.conf: %s", key);
            }
        }
        if (!eol)
            break;
        p = eol + 1;
    }
    return (got & 3) == 3 ? 0 : -1;        /* адрес и маска обязательны    */
}

void net_init(void)
{
    /* Сначала — полная «паспортная» выписка PCI: даже когда сетевой карты
     * нет, она отвечает на вопрос «увидит ли эта система вообще какое-нибудь
     * устройство?» — ровно тем же, чем отвечает lspci. */
    pci_scan_log();

    if (nic_init() != 0) {
        /* Ни одной из поддерживаемых карт (rtl8139 — QEMU, pcnet —
         * VirtualBox) на шине нет: уходим в offline честно и сразу. */
        klog("net: no rtl8139/pcnet on the PCI bus — offline");
        return;
    }
    nic_mac(g_mac);

    if (net_read_conf() != 0) {
        /* SLIRP-значения QEMU (gост 10.0.2.15, шлюз 10.0.2.2) — чтобы
         * «чистая» система сразу ходила в сеть. На реальном железе это
         *, разумеется, не их адреса: там понадобится DHCP (TODO) либо
         * вручную прописанный /etc/net.conf. */
        net_ip_from_str("10.0.2.15", &g_ip);
        net_ip_from_str("255.255.255.0", &g_mask);
        net_ip_from_str("10.0.2.2", &g_gw);
        klog("net: /etc/net.conf not found — using defaults");
    }

    g_ready = 1;
    klog("net: address %u.%u.%u.%u netmask %u.%u.%u.%u gateway %u.%u.%u.%u",
         (unsigned)(g_ip & 0xFF), (unsigned)((g_ip >> 8) & 0xFF),
         (unsigned)((g_ip >> 16) & 0xFF), (unsigned)(g_ip >> 24),
         (unsigned)(g_mask & 0xFF), (unsigned)((g_mask >> 8) & 0xFF),
         (unsigned)((g_mask >> 16) & 0xFF), (unsigned)(g_mask >> 24),
         (unsigned)(g_gw & 0xFF), (unsigned)((g_gw >> 8) & 0xFF),
         (unsigned)((g_gw >> 16) & 0xFF), (unsigned)(g_gw >> 24));
    icmp_selftest();                           /* своя петля: echo-reply    */
    if (!nic_link())
        klog("net: link is DOWN (no cable?) — will retry on transmit");
}
