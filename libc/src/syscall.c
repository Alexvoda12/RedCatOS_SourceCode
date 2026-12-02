/* syscall.c — обёртки системных вызовов (libc).
 *
 * Один внутренний макрос вместо десяти копипаст: int 0x80 кладёт номер в
 * EAX, аргументы в EBX/ECX/EDX (соглашение i386 Linux, см. syscall.h),
 * возвращает результат в EAX. "cc" и "memory" в clobber — чтобы gcc не
 * считал вызов «прозрачным»: он может менять флаги и любую память.
 */
#include "syscall.h"
#include "stdlib.h"
#include "stdint.h"                     /* uintptr_t: указатель как число */
#include "stdio.h"                      /* flush(): незавершённый stdout   */
#include "stat.h"                       /* struct stat — Этап 11           */
#include "net.h"                        /* sockaddr_in и вызовы — Этап 13  */

static int sys3(int n, int a, int b, int c)
{
    int ret;
    __asm__ volatile ("int $0x80"
                      : "=a" (ret)
                      : "a" (n), "b" (a), "c" (b), "d" (c)
                      : "memory", "cc");
    return ret;
}

/* Двухаргументный вызов — нужен SYS_SOCKETCALL (номер подвызова + указатель
 * на массив аргументов). Ровно та же конструкция, что и sys3: третий
 * регистр EDX просто не используется. */
static int sys2(int n, int a, int b)
{
    int ret;
    __asm__ volatile ("int $0x80"
                      : "=a" (ret)
                      : "a" (n), "b" (a), "c" (b)
                      : "memory", "cc");
    return ret;
}

int read(int fd, void *buf, size_t len)
{
    return sys3(SYS_READ, fd, (int)(uintptr_t)buf, (int)len);
}

int write(int fd, const void *buf, size_t len)
{
    return sys3(SYS_WRITE, fd, (int)(uintptr_t)buf, (int)len);
}

int open(const char *path, int flags, int mode)
{
    return sys3(SYS_OPEN, (int)(uintptr_t)path, flags, mode);
}

int close(int fd)
{
    return sys3(SYS_CLOSE, fd, 0, 0);
}

int pipe(int fds[2])
{
    return sys3(SYS_PIPE, (int)(uintptr_t)fds, 0, 0);
}

int dup2(int oldfd, int newfd)
{
    return sys3(SYS_DUP2, oldfd, newfd, 0);
}

int chdir(const char *path)
{
    return sys3(SYS_CHDIR, (int)(uintptr_t)path, 0, 0);
}

int getcwd(char *buf, size_t size)
{
    return sys3(SYS_GETCWD, (int)(uintptr_t)buf, (int)size, 0);
}

int ioctl(int fd, unsigned long cmd, void *arg)
{
    return sys3(SYS_IOCTL, fd, (int)cmd, (int)(uintptr_t)arg);
}

int fork(void)
{
    return sys3(SYS_FORK, 0, 0, 0);     /* 0 в EAX — только ребёнку */
}

int execve(const char *path, char *const argv[])
{
    return sys3(SYS_EXECVE, (int)(uintptr_t)path,
                (int)(uintptr_t)argv, 0);
}

int waitpid(int pid, int *status, int options)
{
    return sys3(SYS_WAITPID, pid, (int)(uintptr_t)status, options);
}

int getpid(void)
{
    return sys3(SYS_GETPID, 0, 0, 0);
}

int getdents(int fd, void *buf, size_t count)
{
    return sys3(SYS_GETDENTS, fd, (int)(uintptr_t)buf, (int)count);
}

/* --- Этап 10: каталоги, удаление, переименование --------------------------- */

int mkdir(const char *path, int mode)
{
    return sys3(SYS_MKDIR, (int)(uintptr_t)path, mode, 0);
}

int rmdir(const char *path)
{
    return sys3(SYS_RMDIR, (int)(uintptr_t)path, 0, 0);
}

int unlink(const char *path)
{
    return sys3(SYS_UNLINK, (int)(uintptr_t)path, 0, 0);
}

int rename(const char *oldpath, const char *newpath)
{
    return sys3(SYS_RENAME, (int)(uintptr_t)oldpath,
                (int)(uintptr_t)newpath, 0);
}

/* --- Этап 10: учётные записи и сон ---------------------------------------- */

int getuid(void)
{
    return sys3(SYS_GETUID, 0, 0, 0);
}

int getgid(void)
{
    return sys3(SYS_GETGID, 0, 0, 0);
}

int setuid(int uid)
{
    return sys3(SYS_SETUID, uid, 0, 0);   /* <0 = EPERM для не-root        */
}

int setgid(int gid)
{
    return sys3(SYS_SETGID, gid, 0, 0);
}

int nanosleep(const struct timespec *req, struct timespec *rem)
{
    return sys3(SYS_NANOSLEEP, (int)(uintptr_t)req, (int)(uintptr_t)rem, 0);
}

unsigned sleep(unsigned sec)
{
    struct timespec ts;
    ts.tv_sec  = (long)sec;
    ts.tv_nsec = 0;
    /* Возврат как у Linux: остаток неисполненного сна (0 — дошли до конца).
     * Ошибка (<0) у нас возможна только при мусорных tv_sec — тогда честно
     * отдаём «не уснули». */
    return nanosleep(&ts, 0) < 0 ? sec : 0;
}

/* --- Этап 11: метаданные файла ------------------------------------------- */

int stat(const char *path, struct stat *buf)
{
    return sys3(SYS_STAT, (int)(uintptr_t)path, (int)(uintptr_t)buf, 0);
}

int fstat(int fd, struct stat *buf)
{
    return sys3(SYS_FSTAT, fd, (int)(uintptr_t)buf, 0);
}

/* --- Этап 11: питание ----------------------------------------------------- */

int reboot(int magic, int magic2, int cmd)
{
    return sys3(SYS_REBOOT, magic, magic2, cmd);
}

/* Три обёртки над reboot(): утилиты не должны помнить про магические числа —
 * это забота libc, как и то, что Linux прячет за reboot(2). Возврат означает
 * «не выключились»: EPERM (не root) или EINVAL (не та команда). */
int poweroff(void)
{
    return reboot(LINUX_REBOOT_MAGIC1, LINUX_REBOOT_MAGIC2,
                  LINUX_REBOOT_CMD_POWER_OFF);
}

int halt(void)
{
    return reboot(LINUX_REBOOT_MAGIC1, LINUX_REBOOT_MAGIC2,
                  LINUX_REBOOT_CMD_HALT);
}

int restart(void)
{
    return reboot(LINUX_REBOOT_MAGIC1, LINUX_REBOOT_MAGIC2,
                  LINUX_REBOOT_CMD_RESTART);
}

/* --- Этап 25: обновление ядра ---------------------------------------------
 *
 * Аргументов нет намеренно: syscall читает ровно /boot/kernel.bin — путь
 * зашит в ядре, чтобы его нельзя было уговорить перезаписать загрузочную
 * область первым попавшимся файлом. Перед вызовом sysupdate уже сверил
 * sha256 файла с манифестом; ядро добавляет свои проверки и сверяет
 * записанное чтением обратно (см. kernel/proc/syscall.c: sys_kupdate). */

int kupdate(void)
{
    return sys3(SYS_KUPDATE, 0, 0, 0);
}

/* --- Этап 27: ожидание готовности fd (упрощённый poll) ---------------------
 *
 * GUI должен ждать сразу КИЛЬКОКО источников — клавиатуры, мыши и вывода
 * терминального шелла (его пайпа) — и просыпаться от ЛЮБОГО из них. В Linux
 * это poll/epoll, у нас — SYS_POLL с мини-ABI: массив fd + таймаут в мс
 * (−1 = ждать вечно), возврат — битмаска готовых fd (бит i = fds[i] готов,
 * 0 = таймаут). События только «готов к чтению»: POLLOUT/POLLPRI не нужны,
 * а битовая маска проще struct pollfd[]. Как и в epoll, неготовые fd задача
 * «засыпает» через sti;hlt в ядре (см. sys_poll в kernel/proc/syscall.c). */
int poll(const int *fds, int nfds, int timeout_ms)
{
    return sys3(SYS_POLL, (int)(uintptr_t)fds, nfds, timeout_ms);
}

/* --- Этап 37: очередь «ed → Блокнот» без записи на диск -------------------
 *
 * На обычном диске ed пользуется /root/.gui-edit (живой GUI помечает себя
 * /root/.gui-live). На live-CD корень SFS read-only, поэтому те же три
 * операции идут через SYS_GUIEDIT: ядро хранит одну строку пути. ed зовёт
 * queue (получает ENODEV, если GUI нет, — тогда работает строчный режим),
 * gui — poll на каждом тике; active нужен vim, чтобы отказаться от
 * полноэкранного режима в GUI-терминале, даже когда маркер не записать. */
int gui_edit_queue(const char *path)
{
    return sys3(SYS_GUIEDIT, GUI_EDIT_QUEUE, (int)(uintptr_t)path, 0);
}

int gui_edit_poll(char *path, size_t size)
{
    return sys3(SYS_GUIEDIT, GUI_EDIT_POLL, (int)(uintptr_t)path,
                (int)size);
}

int gui_edit_clear(void)
{
    return sys3(SYS_GUIEDIT, GUI_EDIT_CLEAR, 0, 0);
}

int gui_edit_active(void)
{
    return sys3(SYS_GUIEDIT, GUI_EDIT_ACTIVE, 0, 0);
}
int gui_control(int op)
{
    return sys3(SYS_GUICTL, op, 0, 0);
}

/* --- Этап 13: сокеты -------------------------------------------------------
 *
 * Все сокетные вызовы i386 Linux уходят ОДНИМ syscall'ом SYS_SOCKETCALL:
 * первый аргумент — номер подвызова, второй — указатель на массив 32-битных
 * аргументов. Так сделано исторически (чтобы не заводить отдельный номер
 * на каждый вызов), и ABI — контракт: ядро читает из массива ровно столько
 * слов, сколько положено (см. sys_socketcall в kernel/proc/syscall.c).
 *
 * Массив живёт на СТЕКЕ этого вызова: до int 0x80 его адрес остаётся
 * валидным, а дальше он ядру не нужен. */
static int socketcall(int call, const int *args)
{
    return sys2(SYS_SOCKETCALL, call, (int)(uintptr_t)args);
}

int socket(int domain, int type, int protocol)
{
    int a[3];

    a[0] = domain;
    a[1] = type;
    a[2] = protocol;
    return socketcall(1, a);
}

int connect(int fd, const struct sockaddr_in *addr, socklen_t addrlen)
{
    int a[3];

    a[0] = fd;
    a[1] = (int)(uintptr_t)addr;
    a[2] = (int)addrlen;
    return socketcall(3, a);
}

int getpeername(int fd, struct sockaddr_in *addr, socklen_t *addrlen)
{
    int a[3];

    a[0] = fd;
    a[1] = (int)(uintptr_t)addr;
    a[2] = (int)(uintptr_t)addrlen;
    return socketcall(7, a);
}

int send(int fd, const void *buf, size_t len, int flags)
{
    int a[4];

    a[0] = fd;
    a[1] = (int)(uintptr_t)buf;
    a[2] = (int)len;
    a[3] = flags;
    return socketcall(9, a);
}

int recv(int fd, void *buf, size_t len, int flags)
{
    int a[4];

    a[0] = fd;
    a[1] = (int)(uintptr_t)buf;
    a[2] = (int)len;
    a[3] = flags;
    return socketcall(10, a);
}

int sendto(int fd, const void *buf, size_t len, int flags,
           const struct sockaddr_in *to, socklen_t addrlen)
{
    int a[6];

    a[0] = fd;
    a[1] = (int)(uintptr_t)buf;
    a[2] = (int)len;
    a[3] = flags;
    a[4] = (int)(uintptr_t)to;
    a[5] = (int)addrlen;
    return socketcall(11, a);
}

int recvfrom(int fd, void *buf, size_t len, int flags,
             struct sockaddr_in *from, socklen_t *fromlen)
{
    int a[6];

    a[0] = fd;
    a[1] = (int)(uintptr_t)buf;
    a[2] = (int)len;
    a[3] = flags;
    a[4] = (int)(uintptr_t)from;
    a[5] = fromlen ? (int)(uintptr_t)fromlen : 0;
    return socketcall(12, a);
}

void exit(int status)
{
    flush();                            /* stdout построчный: строка без    *
                                        * '\n' обязана уйти ДО смерти      *
                                        * задачи (иначе пропал бы промпт) */
    sys3(SYS_EXIT, status, 0, 0);
    /* Ядро из SYS_EXIT не возвращается (задача → ZOMBIE, свитч). Цикл —
     * честность кода: если бы вернулись, дальше был бы мусор, а не падение. */
    for (;;)
        ;
}
