/* sock.h — таблица сокетов и их «вид» в fd-таблице задачи (Этап 13).
 *
 * Сокет — это третий вид не-файлового объекта в fd (после TTY и пайпа):
 *
 *     fd → struct vfs_file { kind = FILE_SOCK, sock = &socket } → struct socket
 *
 * из-за чего read/write/close/fork/dup2 работают БЕЗ изменений: диспетчер
 * syscall'ов лишь добавляет case FILE_SOCK в свои switch'и, а close
 * вызывает sock_release (в vfs_file_close). Ровно та же схема, что с
 * pipe: файловых дескрипторов не бывает — бывает только способ понять,
 * куда уйдёт байт (docs §9).
 *
 * СОЕДИНЕНИЕ vs ДАТАГРАММЫ:
 *   SOCK_STREAM — TCP: соединение, порядок, подтверждения; здесь он
 *                 упрощён до stop-and-wait (см. tcp.c — там же объяснение,
 *                 почему этого достаточно для учебной системы);
 *   SOCK_DGRAM  — UDP: без соединения, один ожидающий датаграмм на сокет.
 */
#ifndef REDCATOS_SOCK_H
#define REDCATOS_SOCK_H

#include "types.h"
#include "net.h"
#include "vfs.h"

#define SOCK_MAX    4          /* сокетов одновременно (SIMPLIFIED)        */
#define SOCK_RXBUF  4096       /* кольцо приёма одного сокета              */
#define TCP_MSS     1460       /* максимальный сегмент без фрагментации    */
#define DGRAM_MAX   1500       /* размер UDP-датаграмма                    */

/* Полное определение — ниже; прототипы TCP пока нужен только указатель. */
struct socket;

/* --- операции TCP (реализация tcp.c, их вызывает слой сокетов) ----------- */
int  tcp_connect(struct socket *s, uint32_t ip, uint16_t port);
int  tcp_send(struct socket *s, const void *buf, uint32_t len);
void tcp_close(struct socket *s);
void tcp_window_update(struct socket *s); /* чистый ACK: окно снова открыто
                                           * (Этап 25; зовёт sock_read —
                                           * без него deadlock на передачах
                                           * крупнее кольца приёма)        */

/* Состояния TCP — сокращённая таблица RFC 793: для нашего stop-and-wait
 * не нужны FIN_WAIT_2/TIME_WAIT/CLOSE_WAIT (о закрытии см. tcp.c). */
enum tcp_state {
    TCP_CLOSED = 0,
    TCP_SYN_SENT,
    TCP_ESTABLISHED,
    TCP_FIN_WAIT,             /* мы отправили FIN и ждём подтверждения     */
};

struct socket {
    int      used;
    int      type;            /* SOCK_STREAM / SOCK_DGRAM                  */
    enum tcp_state state;
    int      err;             /* -errno: почему сокет «умер» (RST, таймаут) */
    int      eof;             /* от пира пришёл FIN                        */

    /* Порты и адрес пира В СЕТЕВОМ ПОРЯДКЕ БАЙТ — как sin_port/sin_addr,
     * поэтому сравнения «==» корректны без ntohs. */
    uint16_t lport;
    uint16_t rport;
    uint32_t rip;

    /* TCP: три числа из RFC 793.
     *   snd_una — подтверждено пиром;  snd_nxt — отправлено нами;
     *   rcv_nxt — следующий байт, который мы ждём от пира.
     * Разность snd_nxt - snd_una = «в воздухе» (у нас ≤ одного сегмента).
     * iss — наш начальный номер: задаётся в connect и хранится, потому
     * что SYN обязан ретранслироваться с ТЕМ ЖЕ номером. */
    uint32_t iss;
    uint32_t snd_una;
    uint32_t snd_nxt;
    uint32_t rcv_nxt;

    /* Незавершённый сегмент — копия для ретрансмита. stop-and-wait
     * держит ровно ОДИН такой сегмент, и его хватает: пока пир не
     * подтвердил, второй мы не отправляем. */
    uint8_t  tx[TCP_MSS];
    uint32_t tx_seq;
    uint32_t tx_len;
    uint64_t tx_retransmit_at;
    int      tx_retries;

    uint64_t syn_retransmit_at;
    int      syn_retries;

    /* Приёмное кольцо: позиции монотонно растут, доступно = head - tail.
     * Именно столько байт мы обещаем пиру в своём окне (advertised
     * window): когда кольцо полно — окно 0, и пир перестаёт слать. */
    uint8_t  rx[SOCK_RXBUF];
    uint32_t rx_head;
    uint32_t rx_tail;

    /* UDP: один ожидающий датаграмм (SIMPLIFIED: приход второго до
     * чтения первого затирает первый — как в сломанном, а не в POSIX). */
    int      dgram_valid;
    uint32_t dgram_len;
    uint8_t  dgram[DGRAM_MAX];
};

/* Таблица сокетов общая для sock.c и tcp.c: tcp.c находит свой сокет по
 * паре «наш порт + адрес и порт пира» — для этого ему нужен общий обход. */
extern struct socket g_socks[SOCK_MAX];

/* Создать сокет и fd-объект для него. NULL — нет свободных слотов
 * (caller возвращает -ENFILE) либо сети нет (-ENETDOWN проверяет caller). */
struct vfs_file *sock_file_new(int type);

/* Закрытие: для TCP — уйти в FIN_WAIT (последний всплеск трафика),
 * для UDP — просто освободить слот. Вызывается из vfs_file_close. */
void sock_release(struct socket *s);

/* Операции из read/write-диспетчера (могут блокировать задачу). */
int  sock_read(struct socket *s, void *buf, uint32_t len);
int  sock_write(struct socket *s, const void *buf, uint32_t len);

/* Подвызовы SYS_SOCKETCALL (интерфейс Linux i386 socketcall). */
int  sock_connect(struct socket *s, uint32_t ip, uint16_t port);
int  sock_sendto(struct socket *s, const void *buf, uint32_t len,
                 uint32_t dip, uint16_t dport);
int  sock_recvfrom(struct socket *s, void *buf, uint32_t len,
                   struct sockaddr_in *from);

/* Свободный эфемерный локальный порт (49152..65535, в сетевом порядке).
 * 0 — свободных не осталось. */
uint16_t sock_pick_port(void);

#endif /* REDCATOS_SOCK_H */
