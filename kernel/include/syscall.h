/* syscall.h — ABI системных вызовов RedCatOS (Этапы 7-8).
 *
 * Соглашение — ЗАЙМСТВОВАНО у i386 Linux (см. docs §6.6, решение этапа):
 *   · вход:      int 0x80 (гейт в IDT с DPL=3);
 *   · номер:     EAX;
 *   · аргументы: EBX, ECX, EDX (у Linux — до 6, нам хватает 3);
 *   · результат: EAX (минус = код ошибки, те же числа, что в errno).
 *
 * Почему Linux-номера, а не свои: шелл и утилиты Этапа 8-10 будут
 * писаться «по-настоящему», а пересчёт номеров в логах учения ломает
 * сопоставление с книжками и strace. Номера взяты из усечённого списка
 * Linux i386: не заняты = наши, остальные = ENOSYS.
 */
#ifndef REDCATOS_SYSCALL_H
#define REDCATOS_SYSCALL_H

#include "types.h"

struct irq_frame;

#define SYS_EXIT    1
#define SYS_FORK    2
#define SYS_READ    3
#define SYS_WRITE   4
#define SYS_OPEN    5      /* Этап 8: открыть файл → fd                    */
#define SYS_CLOSE   6      /* Этап 8: закрыть fd (снимает ссылку на файл)   */
#define SYS_WAITPID 7
#define SYS_UNLINK  10     /* Этап 10: удалить файл (rmdir — отдельно)      */
#define SYS_EXECVE  11
#define SYS_CHDIR   12     /* Этап 9: сменить рабочий каталог задачи       */
#define SYS_GETPID  20
#define SYS_SETUID  23     /* Этап 10: сменить uid (root может любой)      */
#define SYS_GETUID  24     /* Этап 10: текущий uid (login/id)              */
#define SYS_RENAME  38     /* Этап 10: mv — переместить/переименовать       */
#define SYS_MKDIR   39     /* Этап 10: создать каталог                     */
#define SYS_RMDIR   40     /* Этап 10: удалить пустой каталог              */
#define SYS_PIPE    42     /* Этап 9: анонимный канал → fd[0], fd[1]       */
#define SYS_SETGID  46     /* Этап 10: сменить gid                         */
#define SYS_GETGID  47     /* Этап 10: текущий gid                         */
#define SYS_IOCTL   54     /* Этап 9: TCGETS/TCSETS — сырой режим TTY      */
#define SYS_DUP2    63     /* Этап 9: подменить fd (редирект вывода)       */
#define SYS_REBOOT  88     /* Этап 11: выключение/перезагрузка (Linux ABI)  */
#define SYS_SOCKETCALL 102 /* Этап 13: мультиплексор сокетов (i386 Linux)  */
#define SYS_STAT   106     /* Этап 11: метаданные файла по пути             */
#define SYS_FSTAT  108     /* Этап 11: то же по уже открытому fd            */
#define SYS_NANOSLEEP 162  /* Этап 10: спать до срока (jiffies-таймер)     */
#define SYS_GETDENTS 141   /* Этап 8: читать каталог; i386 Linux getdents   */
#define SYS_GETCWD  183    /* Этап 9: текущий каталог → строку             */
#define SYS_KUPDATE 200    /* Этап 25: записать /boot/kernel.bin в загрузочную
                            * область (LBA 17+18). Проектный вызов — аналога
                            * в Linux нет; номер вне занятых здесь (диспетчер
                            * знает только свою таблицу, см. syscall.c).     */
#define SYS_POLL   201     /* Этап 27: опрос «готовности» fd (mini-poll для
                            * GUI: stdin + /dev/mouse + пайп терминала).
                            * Проектный вызов: в Linux poll(2) живёт в
                            * socketcall и принимает struct pollfd — нам
                            * нужно ровно «есть ли что читать», поэтому
                            * ABI проще: int fds[], int nfds, int timeout_ms,
                            * возврат — битовая маска готовых (0 = таймаут). */
#define POLL_NFDS_MAX 16   /* предельное fd в одном опросе: ровно столько
                            * слотов fd у задачи (FD_MAX). Зеркало libc.    */
#define SYS_GUIEDIT 202    /* Этап 37: очередь «ed → Блокнот» без записи на
                            * read-only live-CD. op в EBX:
                            *   0 — положить путь (ECX),
                            *   1 — забрать путь (ECX — буфер, EDX — размер),
                            *   2 — очистить, 3 — «GUI жив?».
                            * Очередь хранится в ядре и принимается только
                            * при замороженном GUI (vga_screen_frozen). */
#define GUI_EDIT_QUEUE  0
#define GUI_EDIT_POLL   1
#define GUI_EDIT_CLEAR  2
#define GUI_EDIT_ACTIVE 3
#define SYS_GUICTL 203   /* GUI control: stop/clear/poll */
#define GUI_CTL_STOP   1
#define GUI_CTL_CLEAR  2
#define GUI_CTL_POLL   0

/* Флаги open() — биты взяты у i386 Linux (0100, 0200, 01000, 02000):
 * набор ОДИН В ОДИН, чтобы шелл писался «по-настоящему». Поддерживаются
 * все: чтение/запись/создание/обрезание/дозапись (Этап 9). */
#define O_RDONLY 0
#define O_WRONLY 1
#define O_RDWR   2
#define O_ACCMODE 3
#define O_CREAT  0x040    /* создать, если нет        (0100)               */
#define O_EXCL   0x080    /* только вместе с O_CREAT, ошибка если есть     */
#define O_TRUNC  0x200    /* обнулить при открытии на запись (01000)       */
#define O_APPEND 0x400    /* каждая запись — в конец    (02000)            */

/* reboot(2) — Linux требует ДВЕ магические константы перед командой.
 * Это не суеверие: защищает от того, что число в EBX случайно совпало
 * с командой, потому что программист перепутал порядок аргументов.
 * Выключить машину должно быть невозможно по недосмотру. */
#define LINUX_REBOOT_MAGIC1        0xfee1deadu
#define LINUX_REBOOT_MAGIC2        6774754u
#define LINUX_REBOOT_CMD_RESTART   0x01234567u
#define LINUX_REBOOT_CMD_POWER_OFF 0x4321fedcu
#define LINUX_REBOOT_CMD_HALT      0xcdef0123u

/* Коды ошибок — те же числа, что в Linux errno (краткий хвост). */
#define EPERM    1
#define ENOENT   2
#define EIO      5
#define EBADF    9
#define ECHILD   10
#define EAGAIN   11
#define ENOMEM   12
#define EACCES   13          /* нет прав (setuid отклонён — Этап 10)        */
#define EFAULT   14
#define EBUSY    16          /* rmdir("/")                                */
#define EEXIST   17
#define ENODEV   19          /* нет устройства/подсистемы (GUI не запущен)  */
#define ENOTDIR  20
#define EISDIR   21
#define EINVAL   22
#define ENFILE   23          /* таблица fd процесса заполнена               */
#define ENOTTY   25          /* ioctl не на том объекте                     */
#define ENOSPC   28          /* нет места на диске (свободных блоков)       */
#define EROFS    30          /* запись на read-only носитель (CD) и в /proc */
#define EPIPE    32          /* запись в пайп без читателей (вместо SIGPIPE)*/
#define ERANGE   34          /* getcwd: буфер меньше пути                   */
#define ENAMETOOLONG 36
#define ENOSYS   38
#define ENOTEMPTY 39         /* rmdir: каталог не пуст (Этап 10)           */
#define ENOTSOCK 88          /* Этап 13: fd — не сокет                     */
#define EADDRINUSE 98        /* Этап 13: локальный порт занят              */
#define EAFNOSUPPORT 97      /* Этап 13: семейство адресов не поддерживается */

/* Сетевые коды (Этап 13) — те же числа, что в Linux errno. Интернет-утилиты
 * (curl) различают по ним «DNS не ответил», «порт закрыт», «нет шлюза»:
 * curl переводит их в свои коды выхода 6/7/28. */
#define ENETDOWN 100         /* сетевой интерфейс отключён (нет карты)     */
#define ENETUNREACH 101      /* нет маршрута до назначения                 */
#define ECONNRESET 104       /* соединение разорвано пиром (RST)           */
#define EISCONN  106         /* сокет уже соединён                         */
#define ENOTCONN 107         /* операция требует соединения                */
#define ETIMEDOUT 110        /* не дождались ответа (SYN/ARP/ACK)          */
#define ECONNREFUSED 111     /* пир отклонил соединение (RST на SYN)       */
#define EHOSTUNREACH 113     /* хост недоступен: ARP молчит                */

/* Копия строки из user-памяти в буфер ядра: общий инструмент syscall'ов,
 * принимающих пути (open) и аргументы (execve). Нетерпимо к NULL src —
 * возвращает длину скопированного без NUL (0 = либо пусто, либо EFAULT —
 * SIMPLIFIED: не различаем «мусорный указатель» и пустую строку). */
size_t user_strcpy(char *dst, const char *src, size_t max);

/* Привести путь к абсолютному от cwd текущей задачи и нормализовать
 * ("..", ".", повторные '/'): out получает строку ≤ max. 0 / <0 (-ENOENT
 * для пустого пути, -ENAMETOOLONG). Общий для open/chdir/execve (Этап 9). */
int path_resolve(const char *in, char *out, size_t max);

/* Статические stdin/stdout-объекты (kind = FILE_TTY, определены в
 * syscall.c): их кладут в fd[0..2] при spawn — см. task_init_stdio. */
struct vfs_file;
extern struct vfs_file tty_stdin_obj;
extern struct vfs_file tty_stdout_obj;

/* Диспетчер: вызывается из irq_dispatch по вектору 0x80. Читает номер
 * и аргументы из кадра, пишет результат обратно в f->eax. */
void syscall_dispatch(struct irq_frame *f);

#endif /* REDCATOS_SYSCALL_H */
