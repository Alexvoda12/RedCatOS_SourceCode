/* net.h — TCP/IP-стек ядра (Этап 13: «сеть по проводу»).
 *
 * Слои и их место в проекте:
 *
 *   rtl8139.h   физика: кадры Ethernet из кольца DMA
 *   net.h/.c    Ethernet + ARP + IPv4 + ICMP + UDP-отправка, конфигурация
 *   tcp.c       TCP: рукопожатие, stop-and-wait, ретрансмиты, FIN
 *   sock.c      таблица сокетов + диспетчер SYS_SOCKETCALL
 *   syscall.c   мост от int 0x80 к sock.c (fd с kind = FILE_SOCK)
 *
 * ПОРЯДОК БАЙТ. Всё в заголовках — big-endian (network order), а i386 —
 * little-endian, поэтому каждое 16/32-битное поле проходит через
 * htons/htonl. Контрольные суммы считаем по «значениям 16-битных
 * big-endian-слов» (см. net_csum): отправитель кладёт htons(~сумма),
 * приёмник, просуммировав байты заголовка целиком, получает 0 — ровно
 * та проверка, что описана в RFC 1071.
 *
 * КАК ТРАФИК ДОХОДИТ ДО СТЕКА. Кольцо RTL8139 читается только из
 * net_poll(), а тот вызывается из socket-системных вызовов. То есть
 * «данные есть, когда кто-то их ждёт» — как в poll-driven ядрах. Мы не
 * делаем packet-driven пробуждение задач (потоки не спят на пакетах, а
 * циклят ожидание короткими снами) — SIMPLIFIED, но достаточен для
 * корректности: кольцо просто копит кадры, пока никто не смотрит.
 */
#ifndef REDCATOS_NET_H
#define REDCATOS_NET_H

#include "types.h"

/* --- порядок байт -------------------------------------------------------- */

static inline uint16_t htons(uint16_t v)
{
    return (uint16_t)((v << 8) | (v >> 8));
}

static inline uint32_t htonl(uint32_t v)
{
    return (v << 24) | ((v & 0x0000FF00u) << 8) |
           ((v >> 8) & 0x0000FF00u) | (v >> 24);
}

#define ntohs htons
#define ntohl htonl

/* --- константы протоколов ------------------------------------------------ */

#define ETH_ALEN       6
#define ETH_HLEN       14
#define ETH_P_IP       0x0800u
#define ETH_P_ARP      0x0806u
#define ETH_FRAME_MIN  60u
#define ETH_FRAME_MAX  1514u

#define IPPROTO_ICMP   1
#define IPPROTO_TCP    6
#define IPPROTO_UDP    17

/* Семейства и типы сокетов — та же нумерация, что в Linux uapi
 * (libc/include/net.h — двойник этого блока). */
#define AF_INET        2
#define SOCK_STREAM    1
#define SOCK_DGRAM     2

#define ICMP_ECHO      8
#define ICMP_ECHOREPLY 0

#define ARPOP_REQUEST  1
#define ARPOP_REPLY    2

/* struct sockaddr_in — КОНТРАКТ с user-space: libc/include/net.h обязан
 * содержать ровно тот же блок (проверяется grep'ом в net-test). Layout —
 * как в Linux uapi: 16 байт, семейство/порт/адрес в сетевом порядке. */
struct sockaddr_in {
    uint16_t sin_family;
    uint16_t sin_port;
    uint32_t sin_addr;
    uint8_t  sin_zero[8];
};

/* --- состояние ------------------------------------------------------------ */

/* Прочитать PCI, найти карту, прочитать /etc/net.conf. Дёргается один
 * раз из kmain после монтирования корня (конфиг — файл на диске!). */
void     net_init(void);

/* 1 = карта найдена И адрес настроен; socket()-вызовы без этого
 * возвращают -ENETDOWN — как в Linux, где нет интерфейса. */
int      net_ready(void);
uint32_t net_ip(void);        /* адрес в сетевом порядке (как in_addr)   */
uint32_t net_mask(void);
uint32_t net_gw(void);

/* Вычитать всё принятое (ARP/IP → TCP/UDP) и прогнать таймеры TCP.
 * Вызывается из сокет-вызовов; сама по себе полезна и из syslog'а. */
void     net_poll(void);

/* Сон «между опросами» внутри циклов ожидания (SYN, ACK, ответа UDP).
 * Задача уходит в BLOCKED с дедлайном по IRQ0 — CPU в это время занят
 * остальными задачами, а кольцо NIC копит входящие кадры. */
void     net_sleep(uint32_t ms);

/* --- контрольные суммы --------------------------------------------------- */

/* Сумма 16-битных BE-слов + переворот: значение, готовое к записи в поле
 * контрольной суммы (записывается обычным uint16_t-присваиванием). */
uint16_t net_csum(const void *buf, uint32_t len);

/* То же для TCP/UDP: сумма = псевдозаголовок IP (src, dst, proto, len)
 * + сам сегмент. Проверка на приёме: net_csum(...) == 0. */
uint16_t net_csum_pseudo(uint32_t src, uint32_t dst, uint8_t proto,
                         const void *seg, uint32_t len);

/* "10.0.2.15" → адрес в сетевом порядке. 0 — мусор. */
int      net_ip_from_str(const char *s, uint32_t *out);

/* Прочитать 2/4 байта «как их читает сеть»: значение, равное
 * представлению поля в сетевом порядке байт (на LE — просто memcpy).
 * Пользоваться ВМЕСТО приведения указателей на заголовки: поля смещены
 * на 14 байт Ethernet, выравнивания по 4 там нет. */
uint16_t net_rd16(const void *p);
uint32_t net_rd32(const void *p);

/* --- передача (реализация net.c) ----------------------------------------- */

/* Собрать Ethernet+IPv4-кадр и увести его в сеть. dst — адрес НАЗНАЧЕНИЯ
 * (маршрутизация: в свою подсеть напрямую, иначе через шлюз — и в том,
 * и в другом случае сначала ARP-преобразование). 0 — ушло, <0 — errno
 * (-EHOSTUNREACH: ARP не ответил, -ENETDOWN: сети нет). */
int      net_ip_send(uint32_t dst, uint8_t proto, const void *payload,
                     uint32_t len);

/* ARP: получить MAC по IP. Сначала таблица, затем широковещательный
 * запрос и до 3 попыток ожидания. 0 — MAC в mac[6], <0 — не отвечают. */
int      net_arp_lookup(uint32_t ip, uint8_t mac[6]);

/* Отправить UDP-датаграмму с локального порта sport на dip:dport. */
int      net_udp_send(uint16_t sport, uint32_t dip, uint16_t dport,
                      const void *payload, uint32_t len);

/* --- приход (реализация в tcp.c и sock.c, дёргает net.c) ----------------- */

/* Входящий TCP-сегмент (src_ip уже проверен на принадлежность нам). */
void tcp_input(uint32_t src_ip, const uint8_t *seg, uint32_t len);
/* Входящая UDP-датаграмма. */
void udp_input(uint32_t src_ip, uint16_t sport, uint16_t dport,
               const uint8_t *payload, uint32_t len);
/* Таймеры TCP: ретрансмиты SYN/данных, таймауты — вызывается net_poll. */
void tcp_tick(void);

#endif /* REDCATOS_NET_H */
