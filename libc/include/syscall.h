/* syscall.h — обёртки системных вызовов i386 (номера — из Linux).
 *
 * КОНТРАКТ с ядром (kernel/include/syscall.h): номер в EAX, аргументы в
 * EBX/ECX/EDX, результат в EAX, минус = код ошибки (те же числа, что в
 * errno Linux). Сам вызов — int 0x80 (гейт DPL=3, см. Этап 7).
 *
 * Здесь — «сырые» обёртки без прикрас: имя, номер, аргументы. Формат
 * вывода, буферы и прочая дружелюбность живут в stdio.h/string.h.
 */
#ifndef EDU_SYSCALL_H
#define EDU_SYSCALL_H

#include "stddef.h"
#include "time.h"    /* struct timespec — нужен для nanosleep (Этап 10) */

/* Номера обязаны совпадать с kernel/include/syscall.h (там же — про то,
 * почему именно Linux-номера). Не реализованные → -ENOSYS из ядра. */
#define SYS_EXIT     1
#define SYS_FORK     2
#define SYS_READ     3
#define SYS_WRITE    4
#define SYS_OPEN     5
#define SYS_CLOSE    6
#define SYS_WAITPID  7
#define SYS_UNLINK   10     /* Этап 10 */
#define SYS_EXECVE   11
#define SYS_CHDIR    12     /* Этап 9 */
#define SYS_GETPID   20
#define SYS_SETUID   23     /* Этап 10 */
#define SYS_GETUID   24     /* Этап 10 */
#define SYS_RENAME   38     /* Этап 10 */
#define SYS_MKDIR    39     /* Этап 10 */
#define SYS_RMDIR    40     /* Этап 10 */
#define SYS_PIPE     42     /* Этап 9 */
#define SYS_SETGID   46     /* Этап 10 */
#define SYS_GETGID   47     /* Этап 10 */
#define SYS_IOCTL    54     /* Этап 9 */
#define SYS_DUP2     63     /* Этап 9 */
#define SYS_REBOOT   88     /* Этап 11 */
#define SYS_SOCKETCALL 102  /* Этап 13: мультиплексор сокетов (i386 Linux) */
#define SYS_STAT    106     /* Этап 11 */
#define SYS_FSTAT   108     /* Этап 11 */
#define SYS_GETDENTS 141
#define SYS_NANOSLEEP 162   /* Этап 10 */
#define SYS_GETCWD   183    /* Этап 9 */
#define SYS_KUPDATE  200    /* Этап 25: образ ядра в загрузочную область.
                             * Проектный вызов — аналога в Linux нет, номер
                             * вне занятых здесь (диспетчер — своя таблица). */
#define SYS_POLL     201    /* Этап 27: ждать готовности fd (kbd/mouse/пайпы).
                             * Проектный вызов — упрощённый poll(2): нет
                             * событий-флагов, просто «готово или нет». */
#define SYS_GUIEDIT  202    /* Этап 37: очередь «ed → Блокнот» (см. ядро). */
#define GUI_EDIT_QUEUE  0
#define GUI_EDIT_POLL   1
#define GUI_EDIT_CLEAR  2
#define GUI_EDIT_ACTIVE 3
#define SYS_GUICTL 203   /* GUI control: stop/clear/poll */
#define GUI_CTL_STOP   1
#define GUI_CTL_CLEAR  2
#define GUI_CTL_POLL   0

/* reboot(2) — Linux требует ДВЕ магические константы перед командой: если
 * порядок аргументов перепутан, EBX случайно не совпадёт с ними, и
 * выключить машину по недосмотру будет нельзя. */
#define LINUX_REBOOT_MAGIC1        0xfee1deadu
#define LINUX_REBOOT_MAGIC2        6774754u
#define LINUX_REBOOT_CMD_RESTART   0x01234567u
#define LINUX_REBOOT_CMD_POWER_OFF 0x4321fedcu
#define LINUX_REBOOT_CMD_HALT      0xcdef0123u

/* Флаги open() — биты i386 Linux (0100, 0200, 01000, 02000), ЭТАП 9:
 * чтение/запись/создание/обрезание/дозапись поддерживаются целиком. */
#define O_RDONLY 0
#define O_WRONLY 1
#define O_RDWR   2
#define O_ACCMODE 3
#define O_CREAT  0x040
#define O_EXCL   0x080
#define O_TRUNC  0x200
#define O_APPEND 0x400

/* Коды ошибок — те же числа, что errno Linux и kernel/include/syscall.h. */
#define EPERM    1           /* запрещено (kupdate: вызвал не root — Этап 25) */
#define ENOENT   2
#define EIO      5
#define EBADF    9
#define ECHILD   10
#define EAGAIN   11          /* занято: второй kupdate параллельно (Этап 25)  */
#define ENOMEM   12
#define EEXIST   17
#define ENOTDIR  20
#define EISDIR   21
#define EINVAL   22
#define ENFILE   23
#define ENOSPC   28
#define EPIPE    32
#define ENOMEM   12
#define EACCES   13          /* нет прав (setuid отклонён — Этап 10)        */
#define EFAULT   14
#define EBUSY    16          /* rmdir("/")                                 */
#define EEXIST   17
#define ENODEV   19          /* GUI не запущен (SYS_GUIEDIT, Этап 37)       */
#define ENOTDIR  20
#define EISDIR   21
#define EINVAL   22
#define ENFILE   23
#define ENOTTY   25
#define ENOSPC   28
#define EROFS    30
#define EPIPE    32
#define ERANGE   34
#define ENAMETOOLONG 36
#define ENOSYS   38
#define ENOTEMPTY 39         /* rmdir: каталог не пуст (Этап 10)           */
#define ENOTSOCK 88          /* Этап 13: fd — не сокет                     */
#define EAFNOSUPPORT 97      /* Этап 13: не то семейство адресов           */
#define EADDRINUSE 98        /* Этап 13: локальный порт занят              */

/* Сетевые коды (Этап 13) — те же числа, что в ядре (kernel/include/
 * syscall.h) и в Linux errno. curl переводит их в свои коды выхода:
 * ENOTCONN/ETIMEDOUT → 6/7/28 (см. user/curl.c). */
#define ENETDOWN 100         /* сетевого интерфейса нет (offline)          */
#define ENETUNREACH 101      /* нет маршрута                               */
#define ECONNRESET 104       /* пир оборвал соединение (RST)               */
#define EISCONN  106         /* сокет уже соединён                         */
#define ENOTCONN 107         /* операция требует соединения                */
#define ETIMEDOUT 110        /* не дождались ответа                        */
#define ECONNREFUSED 111     /* соединение отклонено (порт закрыт)         */
#define EHOSTUNREACH 113     /* хост недоступен (ARP не ответил)           */

int read(int fd, void *buf, size_t len);
int write(int fd, const void *buf, size_t len);
/* open(path, flags, mode): в Linux mode — varargs (читается только при
 * O_CREAT); у нас — явный аргумент (SIMPLIFIED: надёжнее для учебника).
 * mode — 9 бит прав нового файла, например 0644. */
int open(const char *path, int flags, int mode);
int close(int fd);
int fork(void);                       /* 0 — ребёнку, >0 — pid ребёнка     */
int execve(const char *path, char *const argv[]);
int waitpid(int pid, int *status, int options);  /* status может быть NULL */
int getpid(void);
int getdents(int fd, void *buf, size_t count);   /* каталог → linux_dirent */

/* Этап 9: пайпы, редирект, рабочий каталог, терминал. */
int  pipe(int fds[2]);                  /* fds[0] — читать, [1] — писать    */
int  dup2(int oldfd, int newfd);        /* подменить fd, как в Linux        */
int  chdir(const char *path);
int  getcwd(char *buf, size_t size);    /* возвращает длину или <0          */
int  ioctl(int fd, unsigned long cmd, void *arg); /* TCGETS/TCSETS — termios.h */

/* Этап 10: каталоги, удаление, переименование. */
int  mkdir(const char *path, int mode);  /* mode — 9 бит, 0755 для каталогов */
int  rmdir(const char *path);            /* только пустой (иначе ENOTEMPTY) */
int  unlink(const char *path);           /* только файл (иначе EISDIR)      */
int  rename(const char *old, const char *new);  /* mv: переместить/заменить */

/* Этап 10: учётные записи. uid/gid — «реальный» (у root любой, у прочих —
 * только свой). nanosleep спит задачу до истечения struct timespec. */
int  getuid(void);
int  getgid(void);
int  setuid(int uid);                    /* <0 = EPERM, если не root        */
int  setgid(int gid);
int  nanosleep(const struct timespec *req, struct timespec *rem);
                                         /* rem может быть NULL (см. time.h) */

/* Этап 11: выключение/перезагрузка. reboot() — сырой Linux-ABI с
 * магическими числами; три обёртки ниже — то, что реально зовут утилиты
 * и init. Все возвращаются только при ошибке (EPERM/EINVAL): ядро после
 * них уже остановило машину. */
int  reboot(int magic, int magic2, int cmd);
int  poweroff(void);                     /* ACPI S5: выключить питание      */
int  halt(void);                         /* оставить питание, остановить ОС */
int  restart(void);                      /* перезагрузить машину            */

/* Этап 25: применить /boot/kernel.bin к загрузочной области (LBA 17+18).
 * Аргументов нет — путь зашит в ядре, только root. Возврат 0 или -errno:
 * EPERM (не root), ENOENT (файла нет), EINVAL (размер мимо диапазона),
 * EIO (диск/сверка), EAGAIN (другой kupdate уже идёт). */
int  kupdate(void);

/* Этап 27: дождаться, пока хотя бы один из fds станет готовым к чтению
 * (kbd, mouse, пайп с данными/закрытый писатель), либо истечёт timeout_ms
 * (−1 = ждать вечно). Возвращает битмаску: бит i установлен, если fds[i]
 * готов; 0 = таймаут. Упрощённый poll(2): только чтение, максимум 16 fd
 * (POLL_NFDS_MAX), события готовности — без флагов POLLOUT/POLLPRI. */
#define POLL_NFDS_MAX 16
int  poll(const int *fds, int nfds, int timeout_ms);

/* Этап 37: мост «ed → Блокнот» для GUI, в том числе на read-only live-CD.
 * queue() возвращает 0 при живом GUI и -ENODEV в текстовой консоли (тогда
 * ed остаётся строчным); poll() забирает путь, -ENOENT — заявки нет;
 * active() — 1, если GUI держит экран (vim отказывается от full-screen). */
int  gui_edit_queue(const char *path);
int  gui_edit_poll(char *path, size_t size);
int  gui_edit_clear(void);
int  gui_edit_active(void);
int  gui_control(int op);

/* exit объявлен в stdlib.h (это «стандартная» точка входа процесса). */

#endif /* EDU_SYSCALL_H */
