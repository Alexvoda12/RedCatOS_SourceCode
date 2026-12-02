/* net.h — сокеты и адреса в пользовательском пространстве (Этап 13).
 *
 * ЗАЧЕМ СВОЙ ЗАГОЛОВОК: чтобы писать по-сетевому, программе нужны
 *   · layout struct sockaddr_in — он обязан совпадать с ядерным ПОБАЙТНО
 *     (иначе libc напечатает одно, а ядро прочитает другое: это тот самый
 *     «контракт ABI», который в этом проекте уже проверяли grep'ом);
 *   · номера семейств/типов/протоколов — те же числа, что в Linux uapi;
 *   · порядок байт (htons/htonl) — Ethernet/IP живут в big-endian.
 *
 * Сокетные вызовы здесь — обёртки над ОДНИМ syscall'ом SYS_SOCKETCALL:
 * в i386 Linux все они мультиплексируются через него (номер подвызова +
 * указатель на массив аргументов). Настоящий glibc делает то же самое —
 * разве что выделяет массив в куче, а мы просто кладём его на стек.
 *
 * Имена и сигнатуры — как в POSIX, чтобы код с настоящим curl/glibc не
 * переписывался (SIMPLIFIED: нет shutdown/socketpair/getsockopt, флаги
 * send/recv принимаем и игнорируем).
 */
#ifndef EDU_NET_H
#define EDU_NET_H

#include "stdint.h"     /* uint16_t/uint32_t — как в ядерном types.h       */
#include "stddef.h"     /* size_t для send/recv                            */

/* --- семейства, типы, протоколы (числа Linux uapi) ------------------------ */

#define AF_INET        2
#define PF_INET        AF_INET

#define SOCK_STREAM    1      /* TCP: соединение, порядок, подтверждения   */
#define SOCK_DGRAM     2      /* UDP: датаграмма без соединения             */

#define IPPROTO_IP     0
#define IPPROTO_ICMP   1
#define IPPROTO_TCP    6
#define IPPROTO_UDP    17

#define INADDR_ANY     0u            /* «любой интерфейс»                  */
#define INADDR_NONE    0xFFFFFFFFu   /* «адреса нет» (255.255.255.255)      */

/* Длина адреса, которую мы передаём в connect/getpeername: 16 байт. */
typedef unsigned int socklen_t;

/* struct sockaddr_in — ДВОЙНИК kernel/include/net.h: блок обязан совпадать
 * побайтно (net-test сравнивает оба блока diff'ом). Layout — как в Linux
 * uapi: семейство, порт и адрес в СЕТЕВОМ порядке байт, восемь нулей. */
struct sockaddr_in {
    uint16_t sin_family;
    uint16_t sin_port;
    uint32_t sin_addr;
    uint8_t  sin_zero[8];
};

/* --- порядок байт ---------------------------------------------------------
 * htons/htonl — «host to network short/long»: на big-endian машинах это
 * пустые функции, на little-endian (все наши x86) — битовое зеркало.
 * ntohs/ntohl — обратно, и для симметрии они просто переименованы. */
uint16_t htons(uint16_t v);
uint32_t htonl(uint32_t v);
#define ntohs htons
#define ntohl htonl

/* --- адреса --------------------------------------------------------------- */

/* "10.0.2.15" → адрес в сетевом порядке байт (память: 10,0,2,15).
 * При ошибке возвращает INADDR_NONE — как glibc (который при этом ещё и
 * принимает 255.255.255.255, но мы его считаем ошибкой: в URL такое не
 * встретишь). */
uint32_t inet_addr(const char *cp);

/* То же с явным успехом: 1 — разобрали, 0 — мусор. */
int      inet_aton(const char *cp, uint32_t *out);

/* Человекочитаемый вид адреса в buf (минимум 16 байт): "10.0.2.15". */
char    *inet_ntoa(uint32_t addr, char *buf);

/* --- сокетные вызовы (обёртки над SYS_SOCKETCALL) -------------------------- */

int socket(int domain, int type, int protocol);
int connect(int fd, const struct sockaddr_in *addr, socklen_t addrlen);
int getpeername(int fd, struct sockaddr_in *addr, socklen_t *addrlen);

/* send/recv — «послать/получить» на уже установленном соединении;
 * sendto/recvfrom — то же, но с адресом (UDP: sendto без connect). */
int send(int fd, const void *buf, size_t len, int flags);
int recv(int fd, void *buf, size_t len, int flags);
int sendto(int fd, const void *buf, size_t len, int flags,
           const struct sockaddr_in *to, socklen_t addrlen);
int recvfrom(int fd, void *buf, size_t len, int flags,
             struct sockaddr_in *from, socklen_t *fromlen);

#endif /* EDU_NET_H */
