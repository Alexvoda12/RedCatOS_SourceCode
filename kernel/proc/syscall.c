/* syscall.c — обработчики системных вызовов (Этапы 7-9).
 *
 * Диспетчер прост: вынуть номер/аргументы из кадра, вызвать, положить
 * результат в f->eax (его iret вернёт в EAX user'у). Номера и аргументы —
 * см. syscall.h (соглашение i386 Linux).
 *
 * Порядок обработчиков отражает «слои»: syscall'ы задач (exit/fork/...)
 * живут в task.c, а здешний файл — маршрутизация и таблица fd.
 *
 * Таблица fd — «struct file в миниатюре» (переработка Этапа 9):
 *   · все 16 слотов — указатели на struct vfs_file с полем kind;
 *   · 0,1,2 при spawn заполняются статическими TTY-объектами (task.c);
 *   · read/write смотрят на kind (VFS/TTY/PIPE) и access (ACC_R/W) —
 *     ровно так, как f_op решает, куда уйдёт байт;
 *   · dup2 подменяет слот — так stdout перенаправляется в файл/пайп.
 */
#include "syscall.h"
#include "task.h"
#include "irq.h"
#include "tty.h"
#include "vga.h"    /* vga_cursor_enable — KIOCCURSOR (systemconf cursor) */
#include "kprintf.h"
#include "vfs.h"
#include "pipe.h"
#include "kbd.h"     /* kbd_pending — готовность TTY для SYS_POLL (Этап 27) */
#include "devfs.h"   /* devfs_node.ready — готовность /dev для SYS_POLL      */
#include "sock.h"    /* сокеты: sock_file_new/sock_read/... (Этап 13)   */
#include "pit.h"     /* jiffies_get/PIT_HZ: срок nanosleep (Этап 10) */
#include "power.h"   /* power_off/halt/restart — sys_reboot (Этап 11) */
#include "ata.h"     /* ata_read/write_sectors — sys_kupdate (Этап 25)  */
#include "stat.h"    /* struct stat — sys_stat/sys_fstat (Этап 11)     */
#include "procfs.h"  /* procfs_size — «живой» размер /proc-файла       */
#include "string.h"

/* --- статические потоки TTY ------------------------------------------------
 *
 * Один объект на ВСЕ задачи: refs огромен по построению, чтобы закрытие
 * fd у одной задачи не «прикончило» stdin у другой (в Linux те же
 * файлы в /proc/<pid>/fd — просто ссылки на общие struct file). */
#define TTY_REFS_BASE 0x10000000
struct vfs_file tty_stdin_obj = {
    .kind = FILE_TTY, .access = ACC_R, .refs = TTY_REFS_BASE,
};
struct vfs_file tty_stdout_obj = {
    .kind = FILE_TTY, .access = ACC_W, .refs = TTY_REFS_BASE,
};

/* --- очередь «ed → Блокнот» (Этап 37) ------------------------------------
 *
 * Файловый мост /root/.gui-live + /root/.gui-edit работает на диске, но
 * на live-CD корень SFS только для чтения: ed не может ни заметить GUI,
 * ни оставить заявку. Поэтому появился крошечный kernel-backed канал
 * (SYS_GUIEDIT): ed кладёт путь в глобальную строку, GUI забирает её на
 * ближайшем тике. Это не файловая система и не IPC общего вида — одна
 * ячейка ровно под одну команду, как и /root/.gui-edit. */
#define GUI_EDIT_MAX 256
static char gui_edit_req[GUI_EDIT_MAX];
static int  gui_edit_pending;

/* --- копирование из user-памяти ---------------------------------------- */

/* Общая для syscall'ов, которым нужен путь/строка: вызывающий должен
 * успеть проверить терминатор ДО того, как другой поток сменит память
 * (у нас поток один на адрес — SIMPLIFIED, без проверки на гонку). */
size_t user_strcpy(char *dst, const char *src, size_t max)
{
    size_t i = 0;
    while (i + 1 < max && src[i] != '\0') {
        dst[i] = src[i];
        i++;
    }
    dst[i] = '\0';
    return i;
}

/* --- пути: cwd + нормализация (Этап 9) → Windows-стиль (Этап 20) ----------
 *
 * Абсолютные пути из шелла приходят как есть; относительные ("cat f.txt",
 * "bin\ls") склеиваются с cwd задачи. Нормализация — на лету, при сборке
 * результата: ".." просто укорачивает уже накопленное, "." и пустые
 * компоненты пропускаются.
 *
 * Этап 20 (docs §20) добавил к прежним правилам три вещи — ровно те, что
 * делает путём «вашим» настоящий Windows:
 *   · буква диска: "C:\bin\sh" — абсолютный путь на единственный диск
 *     системы; "D:" не существует → -ENOENT, как «файл не найден»;
 *   · '\' — разделитель наравне с '/': и "C:\x", и "/x", и "x\y" — пути;
 *   · регистр не важен: компонент копируется в нижний регистр, поэтому
 *     /ETC/VERSION находит etc/version.
 * Канон ВНИЗУ не изменился (по-прежнему "/"+lowercase) — vfs, devfs и
 * procfs ниже этого уровня ничего не заметили. Один вход, одно место. */
int path_resolve(const char *in, char *out, size_t max)
{
    if (!in || !in[0] || max < 2)
        return -ENOENT;

    /* Шаг 0 (Этап 20): буква диска. "C:" (в любом регистре) снимаем
     * здесь же: после снятия "C:\x" — абсолютный, "C:x" — относительный
     * (как в cmd: относительно текущего каталога диска). */
    const char *in0 = in;
    if (in[1] == ':' &&
        ((in[0] >= 'a' && in[0] <= 'z') || (in[0] >= 'A' && in[0] <= 'Z'))) {
        if (in[0] != 'c' && in[0] != 'C')
            return -ENOENT;              /* такого диска в системе нет   */
        in0 = in + 2;
        if (!in0[0])
            in0 = "/";                   /* "C:" — корень диска           */
    }

    /* Шаг 1: абсолютный вид. joined — на стеке ядра (syscall-кадр +
     * 256 байт укладывается в 8 КиБ стека задачи). '\' после буквы диска
     * делает путь абсолютным, как и '/'. */
    char joined[256];
    const char *src = in0;
    if (in0[0] != '/' && in0[0] != '\\') {
        const char *cwd = task_current()->cwd;
        size_t cl = strlen(cwd);
        if (cl + 1 + strlen(in0) + 1 > sizeof(joined))
            return -ENAMETOOLONG;
        memcpy(joined, cwd, cl);
        joined[cl] = '/';
        strcpy(joined + cl + 1, in0);
        src = joined;
    }

    /* Шаг 2: разбор компонент → out (out всегда начинается с '/'). */
    size_t olen = 1;
    out[0] = '/';
    out[1] = '\0';

    const char *p = src;
    while (*p) {
        while (*p == '/' || *p == '\\')
            p++;                          /* дубли и "///a" == "/a"        */
        if (!*p)
            break;
        const char *start = p;
        while (*p && *p != '/' && *p != '\\')
            p++;
        size_t clen = (size_t)(p - start);

        if (clen == 1 && start[0] == '.')
            continue;                        /* "." — ничего не делаем   */
        if (clen == 2 && start[0] == '.' && start[1] == '.') {
            if (olen > 1) {                  /* убрать последний компонент */
                size_t i = olen;
                while (i > 0 && out[i - 1] != '/')
                    i--;                     /* i = позиция после '/'     */
                olen = (i > 1) ? i - 1 : 1;  /* "/a/b" → "/a", "/a" → "/" */
                out[olen] = '\0';
            }
            continue;
        }
        if (clen > SFS_NAME_MAX)
            return -ENAMETOOLONG;

        if (olen + clen + 2 > max)
            return -ENAMETOOLONG;
        if (olen > 1)
            out[olen++] = '/';               /* разделитель перед компонентой */
        for (size_t i = 0; i < clen; i++) {
            char c = start[i];
            if (c >= 'A' && c <= 'Z')
                c += 32;                     /* регистр не важен (Этап 20) */
            out[olen++] = c;
        }
        out[olen] = '\0';
    }
    return 0;
}

/* Общий пролог syscall'ов, принимающих путь: скопировать строку из
 * user-памяти и привести к абсолютному нормализованному виду
 * (path_resolve снимает ".", ".." и дубли '/'). 0 — ок, <0 — код. */
static int path_from_user(const char *upath, char *out, size_t max)
{
    char raw[128];
    user_strcpy(raw, upath, sizeof(raw));
    return path_resolve(raw, out, max);
}

/* --- таблица fd --------------------------------------------------------- */

/* Объект для fd или NULL (занят ли слот). Любой слот 0..FD_MAX —
 * обычный указатель: 0..2 ничем не отличаются от 3..15 (Этап 9). */
static struct vfs_file *fd_get(int fd)
{
    if (fd < 0 || fd >= FD_MAX)
        return NULL;
    return task_current()->fd[fd];
}

/* Положить открытый файл в первый свободный слот (закрытый stdin может
 * освободиться — тогда open честно получит fd 0, как в Linux). */
static int fd_alloc(struct vfs_file *f)
{
    struct task *t = task_current();
    for (int i = 0; i < FD_MAX; i++) {
        if (!t->fd[i]) {
            t->fd[i] = f;
            return i;
        }
    }
    return -ENFILE;                       /* таблица заполнена (Linux-код)  */
}

/* --- read/write: единый диспетчер по f->kind (Этап 9) -------------------- */

static int sys_write(int fd, const char *buf, uint32_t len)
{
    struct vfs_file *f = fd_get(fd);
    if (!f)
        return -EBADF;
    if (!(f->access & ACC_W))
        return -EBADF;                 /* Linux: писать в read-only fd нельзя */

    switch (f->kind) {
    case FILE_TTY:
        /* buf — user-адрес, текущий CR3 его видит. VGA + COM1 уводят
         * оба потока: stdout и stderr склеены в один объект. */
        for (uint32_t i = 0; i < len; i++)
            tty_putc(buf[i]);
        return (int)len;
    case FILE_PIPE:
        return pipe_write(f->pipe, buf, len);   /* может заблокироваться */
    case FILE_SOCK:
        return sock_write(f->sock, buf, len);   /* TCP: ждёт ACK каждого
                                                 * сегмента (Этап 13)     */
    case FILE_VFS:
        return vfs_file_write(f, buf, len);     /* запись на диск (Этап 9) */
    }
    return -EBADF;
}

static int sys_read(int fd, char *buf, uint32_t len)
{
    struct vfs_file *f = fd_get(fd);
    if (!f)
        return -EBADF;
    if (!(f->access & ACC_R))
        return -EBADF;

    switch (f->kind) {
    case FILE_TTY:
        /* Канонический режим (по умолчанию) — строка ввода с редактирова-
         * нием в ядре, как всегда. Raw (шлл переключил через ioctl
         * TCSETS) — по одному сырому байту: эхо и редактор строк теперь
         * дела пользовательского пространства (bash + libreadline). */
        if (tty_canonical())
            return tty_readline(buf, len);
        return tty_readc(buf, len);     /* SIMPLIFIED: ≤ 1 байт за вызов */
    case FILE_PIPE:
        return pipe_read(f->pipe, buf, len);    /* может заблокироваться */
    case FILE_SOCK:
        return sock_read(f->sock, buf, len);    /* ждёт байты/EOF (Этап 13) */
    case FILE_VFS:
        return vfs_file_read(f, buf, len);
    }
    return -EBADF;
}

/* --- open/close (переработаны в Этапе 9) --------------------------------- */

static int sys_open(const char *upath, int flags, uint32_t mode)
{
    int acc = flags & O_ACCMODE;
    if (acc != O_RDONLY && acc != O_WRONLY && acc != O_RDWR)
        return -EINVAL;                 /* мусорные биты в flags */

    char path[128];
    int rc = path_from_user(upath, path, sizeof(path));
    if (rc != 0)
        return rc;

    struct vfs_inode ino;
    rc = vfs_lookup(path, &ino);
    if (rc == FS_OK) {
        if ((flags & O_CREAT) && (flags & O_EXCL))
            return -EEXIST;             /* O_CREAT|O_EXCL на существующем */
    } else if (rc == FS_ENOENT && (flags & O_CREAT)) {
        /* mode — третий аргумент open() (Linux-ABI): 9 бит прав.
         * Биты пишем в inode честно, но покамест никто их не читает:
         * TODO — проверка rwx при open и +x при execve вместе с
         * группами и DAC. Это НЕ входит в 12 этапов: без /etc/group и
         * без полей gid в inode (их в формате нет) проверка свелась бы
         * до «owner против остальных», а такое ложно выглядит защищённым —
         * см. docs §12.5 п. 23. uid в inode уже есть, когда решимся. */
        rc = vfs_create(path, (uint16_t)(mode & 0777u), &ino);
        if (rc != FS_OK)
            return rc;
    } else if (rc != FS_OK) {
        return rc;                      /* ENOENT/ENOTDIR/... — как есть */
    }

    if (S_ISDIR(ino.raw.mode) && acc != O_RDONLY)
        return -EISDIR;                 /* каталог писать нельзя (Linux)  */

    /* /proc (Этап 11): виртуальная ФС только на чтение — Linux отдаёт
     * здесь EROFS, и не зря: записать в /proc/meminfo физически некуда,
     * его содержимое пересоздаётся при каждом чтении. Лучше сказать
     * «нет такого места», чем принять байты и тихо их выбросить.
     *
     * /dev — НЕ этот случай: df (устройство) пишется, просто молча
     * выбрасывается (см. devfs.h). Проверяем оба поля разом, но с
     * противоположным знаком — иначе `curl -o /dev/null` вернулся бы
     * к той самой EROFS, ради избавления от которой появился /dev. */
    if (ino.pf && acc != O_RDONLY)
        return -EROFS;

    if ((flags & O_TRUNC) && acc != O_RDONLY && !ino.df) {
        rc = vfs_truncate(&ino, 0);
        if (rc != FS_OK)
            return rc;
    }

    struct vfs_file *f = vfs_file_new(&ino);
    if (!f)
        return -ENOMEM;
    switch (acc) {
    case O_RDONLY: f->access = ACC_R; break;
    case O_WRONLY: f->access = ACC_W; break;
    default:       f->access = ACC_R | ACC_W; break;
    }
    f->append = (flags & O_APPEND) ? 1 : 0;

    int fd = fd_alloc(f);
    if (fd < 0) {
        vfs_file_close(f);             /* слотов нет — ссылку отдаём обратно */
        return fd;
    }
    return fd;
}

static int sys_close(int fd)
{
    struct task *t = task_current();
    struct vfs_file *f = fd_get(fd);
    if (!f)
        return -EBADF;
    t->fd[fd] = NULL;
    vfs_file_close(f);                  /* refs--; при 0 объект освободится
                                         * (для TTY — статика, просто refs--) */
    return 0;
}

/* --- dup2/pipe/chdir/getcwd/ioctl (Этап 9) -------------------------------- */

static int sys_dup2(int oldfd, int newfd)
{
    struct task *t = task_current();
    struct vfs_file *f = fd_get(oldfd);
    if (!f)
        return -EBADF;
    if (newfd < 0 || newfd >= FD_MAX)
        return -EBADF;
    if (oldfd == newfd)
        return newfd;                   /* Linux: no-op, но oldfd обязан быть */
    if (t->fd[newfd])
        vfs_file_close(t->fd[newfd]);   /* занятый слот — Linux закрывает молча */
    t->fd[newfd] = f;
    vfs_file_get(f);                    /* два fd — один объект (общий offset!) */
    return newfd;
}

static int sys_pipe(int *ufds)
{
    struct vfs_file *rd, *wr;
    int rc = pipe_open(&rd, &wr);
    if (rc != 0)
        return rc;

    int fd_r = fd_alloc(rd);
    if (fd_r < 0) {
        vfs_file_close(rd);
        vfs_file_close(wr);
        return -ENFILE;
    }
    int fd_w = fd_alloc(wr);
    if (fd_w < 0) {
        struct task *t = task_current();
        t->fd[fd_r] = NULL;             /* откат: первый конец уже занят слот */
        vfs_file_close(rd);
        vfs_file_close(wr);
        return -ENFILE;
    }
    /* user-память: текущий CR3 активен — пишем напрямую (как в getdents). */
    ufds[0] = fd_r;
    ufds[1] = fd_w;
    return 0;
}

static int sys_chdir(const char *upath)
{
    char abs[128];
    int rc = path_from_user(upath, abs, sizeof(abs));
    if (rc != 0)
        return rc;

    struct vfs_inode ino;
    rc = vfs_lookup(abs, &ino);
    if (rc != FS_OK)
        return rc;
    if (!S_ISDIR(ino.raw.mode))
        return -ENOTDIR;
    strcpy(task_current()->cwd, abs);   /* уже нормализован path_resolve */
    return 0;
}

static int sys_getcwd(char *ubuf, uint32_t size)
{
    const char *cwd = task_current()->cwd;
    size_t len = strlen(cwd);
    if (size == 0)
        return -EINVAL;
    if (len + 1 > size)
        return -ERANGE;                 /* Linux возвращает ERANGE */
    strcpy(ubuf, cwd);                  /* user-адрес — пишем напрямую */
    return (int)len;
}

static int sys_ioctl(int fd, uint32_t cmd, uint32_t arg)
{
    struct vfs_file *f = fd_get(fd);
    if (!f || f->kind != FILE_TTY)
        return -ENOTTY;                 /* Linux: «не тот объект» */
    if (cmd == TCGETS) {
        struct termios tmp;
        tty_get_termios(&tmp);
        memcpy((void *)(uintptr_t)arg, &tmp, sizeof(tmp));
        return 0;
    }
    if (cmd == TCSETS) {
        struct termios tmp;
        memcpy(&tmp, (void *)(uintptr_t)arg, sizeof(tmp));
        tty_set_termios(&tmp);
        return 0;
    }
    if (cmd == KIOCCURSOR) {
        /* systemconf cursor: флаг живёт в vga.c (там гасится и стрелка).
         * CURSOR_GET — вернуть состояние 0/1, иначе переключить. */
        if (arg == CURSOR_GET)
            return vga_cursor_enabled();
        vga_cursor_enable(arg == CURSOR_ON);
        return 0;
    }
    if (cmd == KIOCGUI) {
        /* «Экран занят GUI» (Этап 27): GUI_ON — заморозить консоль под ЭТОЙ
         * задачей (пиксельный слой + стрелка/выделение/колесо), GUI_OFF —
         * вернуть, GUI_GET — вернуть 0/1. Свой pid повторно → 0 (не ошибка);
         * чужой уже держит → −EBUSY. Смерть владельца размораживает экран
         * сама (task_exit → vga_screen_unfreeze_pid), поэтому здесь не ждём
         * «честного» GUI_OFF. Зеркало констант — libc/include/termios.h. */
        int me = task_current()->pid;
        if (arg == GUI_GET)
            return vga_screen_frozen_by(me);
        return vga_screen_freeze(arg == GUI_ON, me);
    }
    return -ENOTTY;                     /* SIMPLIFIED: прочие ioctl не умеем */
}

/* SYS_GUIEDIT(op, path, buf, len): мини-очередь заявки редактора.
 *
 *   0 QUEUE  — только при замороженном экране (GUI жив); копирует путь.
 *   1 POLL   — забрать путь в user-буфер; -ENOENT, если заявки нет.
 *   2 CLEAR  — забыть недоставленную заявку (старт/выход GUI).
 *   3 ACTIVE — 1, если GUI держит экран; 0 в текстовой консоли.
 *
 * Очередь намеренно одна: ed — короткая foreground-команда, ей не нужен
 * параллельный поток заявок. Строка копируется из user-памяти сразу же,
 * поэтому вышедший ed не оставляет висячего указателя. */
static int sys_guiedit(int op, uint32_t arg1, uint32_t arg2)
{
    if (op == GUI_EDIT_ACTIVE)
        return vga_screen_frozen() ? 1 : 0;

    if (op == GUI_EDIT_QUEUE) {
        if (!vga_screen_frozen())
            return -ENODEV;             /* GUI нет — ed остаётся строчным  */
        if (arg1)
            user_strcpy(gui_edit_req, (const char *)(uintptr_t)arg1,
                        sizeof(gui_edit_req));
        else
            gui_edit_req[0] = '\0';
        gui_edit_pending = 1;
        return 0;
    }

    if (op == GUI_EDIT_POLL) {
        size_t len;
        if (!gui_edit_pending)
            return -ENOENT;
        len = strlen(gui_edit_req);
        if (!arg1 || arg2 < len + 1)
            return -ENOSPC;
        memcpy((void *)(uintptr_t)arg1, gui_edit_req, len + 1);
        gui_edit_pending = 0;
        return (int)len;
    }

    if (op == GUI_EDIT_CLEAR) {
        gui_edit_pending = 0;
        return 0;
    }
    return -EINVAL;
}

static int gui_stop_pending = 0;

static int sys_guictl(int op)
{
    if (op == GUI_CTL_STOP)
        gui_stop_pending = 1;
    else if (op == GUI_CTL_CLEAR)
        gui_stop_pending = 0;
    else if (op == GUI_CTL_POLL) {
        int r = gui_stop_pending;
        gui_stop_pending = 0;
        return r;
    } else
        return -EINVAL;
    return 0;
}


/* --- опрос готовности fd (SYS_POLL, Этап 27) ------------------------------
 *
 * GUI должен ждать сразу несколько источников ввода/вывода — клавиатуру,
 * мышь и пайп терминального шелла — и просыпаться от любого из них. Linux
 * решает это poll/epoll, у нас — SYS_POLL с мини-ABI (см. libc poll()):
 * массив fd + таймаут, возврат — битмаска готовых. Эта функция отвечает
 * на вопрос «готов ли один fd к немедленному read», зеркалируя диспетчер
 * sys_read по полю kind: что может прочитать, не заблокировавшись, — то
 * и готово.
 *
 * SIMPLIFIED против Linux:
 *   · только чтение (нет POLLOUT/POLLPRI) — GUI ничего не пишет в опраши-
 *     ваемое, а писать в сокет/пайп он умеет без poll;
 *   · сокеты не опрашиваются (возвращаем «не готов») — у сокетов нет
 *     готовности-к-чтению без тонкостей TCP (net_poll живёт внутри сокет-
 *     вызовов), а GUI сокеты не держит. TODO: sock_ready, если понадобится;
 *   · обычный файл/каталог на диске и /proc всегда «готов»: их read не
 *     блокируется (только /dev/mouse и пайпы умеют ждать). */
static int fd_ready(int fd)
{
    struct vfs_file *f = fd_get(fd);
    if (!f)
        return 0;                        /* свободный слот — не готов        */
    if (!(f->access & ACC_R))
        return 0;                        /* писать-можно fd читать нельзя    */

    switch (f->kind) {
    case FILE_TTY:
        /* Готовность TTY = есть символы в kbd-буфере. В каноническом
         * режиме tty_readline доберёт строку по мере поступления, но для
         * опроса «ввод ждёт» достаточно буфера клавиатуры. */
        return kbd_pending() > 0;
    case FILE_PIPE:
        /* Данные в кольце есть либо писателей не осталось (там read
         * вернёт 0 = EOF — poll обязан разбудить читателя). */
        return pipe_ready(f->pipe);
    case FILE_SOCK:
        return 0;                        /* см. SIMPLIFIED выше               */
    case FILE_VFS:
        if (f->inode.df && f->inode.df->ready)
            return f->inode.df->ready();  /* /dev/mouse: mouse_pending > 0    */
        return 1;                        /* файл/каталог/proc: read не ждёт   */
    }
    return 0;
}

/* SYS_POLL(fds, nfds, timeout_ms): битмаска готовых fd, 0 = таймаут.
 * nfds ограничено POLL_NFDS_MAX (16 — столько же, сколько слотов fd).
 * timeout_ms < 0 — ждать вечно. Как и в epoll, задача «засыпает» между
 * опросами через sti;hlt — IRQ12/IRQ1 разбудят CPU, и цикл перепроверит
 * готовность. Ctrl+C (killed) убивает по-настоящему, иначе GUI висел бы
 * в вечном opросе. */
static int sys_poll(const int *ufds, int nfds, int timeout_ms)
{
    int fds[POLL_NFDS_MAX];
    int n;

    if (nfds < 0 || nfds > POLL_NFDS_MAX)
        return -EINVAL;
    n = nfds;

    /* Снять fd из user-памяти ОДИН раз в начале: дальше работаем со своей
     * копией, чтобы ядро не блокировалось на каждый опрос на user-странице
     * (и чтобы возвращаемая маска строилась по тому, что реально спросили). */
    for (int i = 0; i < n; i++)
        fds[i] = ufds[i];

    uint64_t deadline = 0;               /* 0 = бессрочно                       */
    if (timeout_ms >= 0) {
        /* Мс → тики, округляя ВВЕРХ: тик = 1000/PIT_HZ мс (= 10 мс при
         * PIT_HZ=100). Дробный тик — это ещё тик ожидания, поэтому +
         * (тикмс−1) перед делением. */
        const uint32_t tick_ms = 1000u / PIT_HZ;
        uint64_t ticks = ((uint64_t)timeout_ms + tick_ms - 1) / tick_ms;
        deadline = jiffies_get() + (ticks ? ticks : 1);
    }

    for (;;) {
        struct task *self = task_current();
        int mask = 0;

        for (int i = 0; i < n; i++)
            if (fd_ready(fds[i]))
                mask |= (1 << i);
        if (mask)
            return mask;                 /* кто-то готов — возвращаем маску   */

        if (self && self->killed)
            task_exit(TASK_EXIT_INTERRUPTED);

        if (timeout_ms >= 0 && jiffies_get() >= deadline)
            return 0;                    /* таймаут                             */

        __asm__ volatile("sti; hlt");    /* спим до следующего IRQ              */

        /* Уступить CPU, если кому-то есть что делать (главный баг
         * Этапа 27): этот цикл спит в КОЛЬЦЕ 0, а квант (sched_timer)
         * переключает только кадры из кольца 3 — без явного schedule()
         * «спящий» опрашиватель держал бы процессор, и вся ОС
         * останавливалась: ш-задачи, ждущие ввода из пайпа, никогда
         * не получали бы CPU. Как у idle task 0: каждый IRQ
         * перепроверяет готовность и отдаёт CPU приготовшейся. */
        if (sched_any_ready())
            schedule();
    }
}


/* --- каталоги, удаление, переименование (Этап 10) ------------------------- */

static int sys_mkdir(const char *upath, uint32_t mode)
{
    char path[128];
    int rc = path_from_user(upath, path, sizeof(path));
    if (rc != 0)
        return rc;
    struct vfs_inode ino;
    return vfs_mkdir(path, (uint16_t)(mode & 0777u), &ino);
}

static int sys_unlink(const char *upath)
{
    char path[128];
    int rc = path_from_user(upath, path, sizeof(path));
    if (rc != 0)
        return rc;
    return vfs_unlink(path);
}

static int sys_rmdir(const char *upath)
{
    char path[128];
    int rc = path_from_user(upath, path, sizeof(path));
    if (rc != 0)
        return rc;
    return vfs_rmdir(path);
}

static int sys_rename(const char *uold, const char *unew)
{
    char oldp[128], newp[128];
    int rc = path_from_user(uold, oldp, sizeof(oldp));
    if (rc != 0)
        return rc;
    rc = path_from_user(unew, newp, sizeof(newp));
    if (rc != 0)
        return rc;
    return vfs_rename(oldp, newp);
}

/* --- учётные записи: uid/gid (Этап 10, §12.19) ----------------------------
 *
 * Два uid вместо трёх (SIMPLIFIED против Linux: там ruid/euid/suid):
 *   · uid      — эффективный: КЕМ считается задача, от него зависят
 *                проверки привилегий в этих же вызовах;
 *   · ruid     — реальный: КТО запустил процесс. Обычно равны uid;
 *                расходятся только внутри setuid-бинарника (su/rudo,
 *                exec с битом S_ISUID) между подменой образа и его
 *                собственным setuid — там ruid и хранит вызывающего.
 * Нет групп (gid — одно число, доступ к нему никто не проверяет), нет
 * saved-uid («вернуться обратно» после понижения нельзя — так же после
 * setuid у login). Проверка mode-битов при open — TODO (вместе с DAC);
 * бит S_ISUID при exec применяется — см. task_execve (§12.19). */
static int sys_getuid(void)
{
    /* Как в Linux: getuid возвращает РЕАЛЬНЫЙ uid. Для обычных задач
     * ruid == uid, а rudo/su читают здесь именно вызывающего (§12.19). */
    return task_current()->ruid;
}

static int sys_getgid(void)
{
    return task_current()->gid;
}

static int sys_setuid(uint32_t u)
{
    struct task *t = task_current();
    if ((int32_t)u < 0)
        return -EINVAL;
    /* Правило Linux: root (эфф. uid 0) ставит любой, остальные — только
     * свой текущий (для них это no-op). Следствие, на котором держится
     * login: после setuid(1000) root'ом уже не стать. Меняем ОБА uid:
     * rudo перед exec поднимает себя до root и обязан тут же стать им и
     * по ruid — иначе запущенный id показал бы вызывающего, а не 0. */
    if (t->uid != 0 && t->uid != (int32_t)u)
        return -EPERM;
    t->uid = t->ruid = (int32_t)u;
    return 0;
}

static int sys_setgid(uint32_t g)
{
    struct task *t = task_current();
    if ((int32_t)g < 0)
        return -EINVAL;
    /* Привилегия определяется ЭФФЕКТИВНЫМ uid, а не текущим gid (как в
     * Linux: CAP_SETGID даёт euid 0). Ключ по gid ломал su/rudo: после
     * setuid-exec их uid уже 0, а gid ещё вызывающего — setgid(target)
     * вернул бы EPERM. SIMPLIFIED: без групп, gid — одно число. */
    if (t->uid != 0 && t->gid != (int32_t)g)
        return -EPERM;
    t->gid = (int32_t)g;
    return 0;
}

/* --- nanosleep (Этап 10) --------------------------------------------------
 *
 * timespec на i386 — два 32-битных поля {tv_sec, tv_nsec}. Сон устроен
 * «сон на объекте»: block_obj = TASK_ON_TIMER, срок = jiffies, а будит
 * IRQ0 через sched_wake_timers (sched.c). Поэтому здесь нет ни поллинга,
 * ни своей очереди таймеров — время у нас ОДНО, и оно у таймера.
 * SIMPLIFIED: rem всегда {0,0}: сигналов нет, прервать сон нечем. */
static int sys_nanosleep(const uint32_t *ureq, uint32_t *urem)
{
    int32_t sec  = (int32_t)ureq[0];
    int32_t nsec = (int32_t)ureq[1];
    if (sec < 0 || nsec < 0 || nsec >= 1000000000)
        return -EINVAL;

    if (urem) {                          /* user-память открыта (CR3 задачи) */
        urem[0] = 0;
        urem[1] = 0;
    }

    uint64_t ticks = (uint64_t)(uint32_t)sec * PIT_HZ +
                     (uint64_t)(uint32_t)nsec / (1000000000u / PIT_HZ);
    if (ticks == 0)
        return 0;                        /* меньше одного тика — не спим */

    struct task *t = task_current();
    /* «Срок» и уход в сон — одна секция: иначе IRQ0 мог бы успеть
     * разбудить нас ДО того, как мы стали BLOCKED, и пробуждение
     * потерялось бы (lost wakeup — та же логика, что в task_wait). */
    uint32_t fl = irq_save();
    t->wake_jiffies = jiffies_get() + ticks;
    t->block_obj = TASK_ON_TIMER;
    t->state = TASK_BLOCKED;
    irq_restore(fl);

    schedule();

    /* Прерван во сне (Ctrl+C, §14.9)? Умираем вместо штатного 0. */
    if (t->killed)
        task_exit(TASK_EXIT_INTERRUPTED);
    return 0;
}

/* --- getdents (Этап 8) --------------------------------------------------
 *
 * Формат записи — struct linux_dirent из i386 Linux (libc/include/dirent.h):
 *
 *   +0   d_ino     (4)  номер inode;
 *   +4   d_off     (4)  курсор ПОСЛЕ этой записи («сдвиг» для следующего);
 *   +8   d_reclen  (2)  длина записи целиком, выровнена по 4 (= sizeof(long)
 *                       на i386);
 *   +10  d_name    (…)  NUL-имя;
 *   ...  [pad]          выравнивание до d_reclen;
 *   -1   d_type    (1)  последний байт записи: DT_DIR=4 / DT_REG=8.
 *
 * Выравнивание по 4 и d_type «хвостом» — не выкрутас, а ровно то, что
 * делает Linux: так парсеру достаточно знать reclen, чтобы найти дескриптор
 * типа, и записями можно набить буфер любой чётной длины.
 */
struct linux_dirent {                  /* зеркало из libc (два места = ABI) */
    uint32_t d_ino;
    int32_t  d_off;
    uint16_t d_reclen;
    char     d_name[];
};
_Static_assert(__builtin_offsetof(struct linux_dirent, d_name) == 10,
               "d_name должен начинаться с offset 10");

#define DT_DIR 4
#define DT_REG 8
#define DIRENT_BASE 10                     /* offsetof(..., d_name)        */
#define DIRENT_ALIGN(n) (((n) + 3u) & ~3u) /* выравнивание по sizeof(long)  */

static int sys_getdents(int fd, char *buf, uint32_t count)
{
    struct vfs_file *f = fd_get(fd);
    if (!f)
        return -EBADF;
    if (!S_ISDIR(f->inode.raw.mode))
        return -ENOTDIR;

    uint32_t used = 0;
    for (;;) {
        uint32_t saved = f->offset;     /* откат, если запись не влезла     */
        char name[32];                  /* имя в SFS ≤ 27 символов + NUL    */
        uint32_t ino = 0;
        uint16_t mode = 0;              /* тип ребёнка: S_IFDIR / S_IFREG   */
        int rc = vfs_readdir(&f->inode, &f->offset, name, &ino, &mode);
        if (rc == -1)
            return (int)used;           /* конец каталога (0 = пусто)       */
        if (rc < 0)
            return used ? (int)used : rc;

        uint32_t namelen = (uint32_t)strlen(name);
        uint32_t reclen = DIRENT_ALIGN(DIRENT_BASE + namelen + 2); /* NUL+type */
        if (used + reclen > count) {
            f->offset = saved;          /* вернём эту же запись в следующем
                                         * вызове — как делает Linux       */
            if (used == 0)
                return -EINVAL;         /* буфер меньше одной записи       */
            return (int)used;
        }

        /* Пишем в user-память напрямую: текущий CR3 активен, все user-
         * страницы открыты на запись (vmm). Косвенный указатель вместо
         * memcpy — потому что запись может начаться по нечётному адресу. */
        struct linux_dirent *d = (struct linux_dirent *)(void *)(buf + used);
        d->d_ino = ino;
        d->d_off = (int32_t)f->offset;
        d->d_reclen = (uint16_t)reclen;
        memcpy(d->d_name, name, namelen + 1);
        buf[used + reclen - 1] = S_ISDIR(mode) ? DT_DIR : DT_REG;
        used += reclen;
    }
}

/* --- stat/fstat (Этап 11) -------------------------------------------------
 *
 * stat(2) — вторая половина работы каталога рядом с getdents: тот отдаёт
 * «какие ЗАПИСИ есть», а stat — «что за ФАЙЛ стоит за этим именем (или за
 * fd)». Без него невозможно ни `ls -l` (права, владелец, размер), ни
 * приличная проверка «а это каталог?» в cp.
 *
 * Оба вызова собирают struct stat из одного источника — struct vfs_inode:
 * в SFS уже лежат mode/uid/links/size, а /proc (Этап 11) сам кладёт туда
 * и тип, и «размер», потому что proc_fill рендерит содержимое в момент
 * lookup. Остальное в структуре — честные нули: SFS не хранит времён
 * (см. stat.h), и подделывать их под правдоподобную «дату» хуже, чем
 * показать, чего у нас нет.
 *
 * st_dev различает ЧЕТЫРЕ наших «устройства»: ФС на диске, /proc, /dev и
 * то, что живёт в ядре без пути (tty, концы пайпа). Настоящий Linux берёт
 * major:minor из superblock'а; суперблок есть только у первого, поэтому
 * числа маленькие и свои (SIMPLIFIED: настоящей таблицы major:minor нет). */
#define STAT_DEV_DISK 1
#define STAT_DEV_PROC 2
#define STAT_DEV_KERN 3
#define STAT_DEV_DEV  4

static void stat_from_inode(const struct vfs_inode *ino, struct stat *st)
{
    memset(st, 0, sizeof(*st));
    st->st_dev     = ino->pf ? STAT_DEV_PROC
                   : ino->df ? STAT_DEV_DEV
                             : STAT_DEV_DISK;
    st->st_ino     = ino->ino;
    st->st_mode    = ino->raw.mode;
    st->st_nlink   = (uint16_t)ino->raw.links;
    st->st_uid     = ino->raw.uid;
    st->st_gid     = 0;                 /* SIMPLIFIED: поля gid в SFS нет  */
    st->st_blksize = (int32_t)SFS_BLOCK_SIZE;

    if (ino->pf) {
        /* /proc: размер — длина строки, которую рендерер дал бы СЕЙЧАС, а
         * не та, что запомнилась в inode при lookup: fstat работает по
         * копии, лежащей в открытом fd, и копия могла состариться. */
        int sz = procfs_size(ino);
        st->st_size   = sz > 0 ? sz : 0;
        st->st_blocks = 0;              /* байтов на диске нет — и блоков  */
    } else {
        st->st_size  = (int32_t)ino->raw.size;
        /* POSIX велит считать блоки по 512, а ФС выдаёт по 1024: берём
         * ceil(size/1024)·2, потому что аллокатор SFS всегда занимает
         * целые килобайты — иначе st_blocks совпал бы с настоящим ls
         * только на ровных размерах. */
        st->st_blocks = (int32_t)(((ino->raw.size + SFS_BLOCK_SIZE - 1) /
                                   SFS_BLOCK_SIZE) * (SFS_BLOCK_SIZE / 512u));
    }
}

static int sys_stat(const char *upath, struct stat *ust)
{
    if (!ust)
        return -EINVAL;
    char path[128];
    int rc = path_from_user(upath, path, sizeof(path));
    if (rc != 0)
        return rc;

    struct vfs_inode ino;
    rc = vfs_lookup(path, &ino);
    if (rc != FS_OK)
        return rc;                      /* ENOENT/ENOTDIR — как есть        */
    stat_from_inode(&ino, ust);
    return 0;
}

static int sys_fstat(int fd, struct stat *ust)
{
    if (!ust)
        return -EINVAL;
    struct vfs_file *f = fd_get(fd);
    if (!f)
        return -EBADF;
    if (f->kind == FILE_VFS) {
        stat_from_inode(&f->inode, ust);
        return 0;
    }

    /* Не файл с диска. Linux для tty отдаёт S_IFCHR, для конца канала —
     * S_IFIFO, и это не косметика: по типу судят, «по-файлово» ли читать
     * (конвейерные утилиты смотрят на S_ISFIFO). Содержимое — нули: у tty
     * нет ни размера, ни настоящего inode; st_ino = номер fd, чтобы два
     * разных конца не выглядели одним объектом (SIMPLIFIED). */
    memset(ust, 0, sizeof(*ust));
    ust->st_dev     = STAT_DEV_KERN;
    ust->st_ino     = (uint32_t)fd;
    ust->st_nlink   = 1;
    ust->st_blksize = 4096;
    ust->st_mode    = (f->kind == FILE_TTY) ? (uint16_t)(S_IFCHR | 0666u)
                                            : (uint16_t)(S_IFIFO | 0600u);
    return 0;
}

/* --- выключение машины (Этап 11) ---------------------------------------- */

/* reboot(2) — Linux-совместимый ABI: две магические константы и команда.
 * В Linux третий аргумент (edi) — «аргумент команды» (например, путь к
 * образу для LINUX_REBOOT_CMD_RESTART2); у нас ABI передаёт только
 * EBX/ECX/EDX, поэтому он опущен (SIMPLIFIED).
 *
 * Это ЕДИНСТВЕННОЕ место в системе, где проверяется привилегия — и
 * проверка это не DAC (права на файлы всё ещё TODO), а грубое «имеет ли
 * процесс право убить машину»: в Linux за него отвечает CAP_SYS_BOOT.
 * Без четырёх строк ниже любой `cat` мог бы выключить систему. */
static int sys_reboot(uint32_t magic, uint32_t magic2, uint32_t cmd)
{
    if (magic != LINUX_REBOOT_MAGIC1 || magic2 != LINUX_REBOOT_MAGIC2)
        return -EINVAL;                 /* перепутали порядок аргументов    */
    if (task_current()->uid != 0)
        return -EPERM;                  /* обычному пользователю — нельзя   */

    switch (cmd) {
    case LINUX_REBOOT_CMD_POWER_OFF:
        klog("reboot: power off requested by pid %d", task_current()->pid);
        power_off();                    /* не возвращается                  */
    case LINUX_REBOOT_CMD_HALT:
        klog("reboot: halt requested by pid %d", task_current()->pid);
        power_halt();
    case LINUX_REBOOT_CMD_RESTART:
        klog("reboot: restart requested by pid %d", task_current()->pid);
        power_restart();
    default:
        return -EINVAL;
    }
}

/* --- обновление ядра (Этап 25): «самопись» на месте -----------------------
 *
 * Загрузочная цепочка (boot.asm → stage2) читает ядро с фиксированных
 * секторов: LBA 17 — заголовок (struct mkimage: 'EDU1', entry, размеры),
 * LBA 18.. — тело образа. Ядро, стоящее в ОЗУ, может перезаписать свою
 * КОПИЮ на диске — на этом построен весь канал обновления ядра: никакого
 * загрузчика в этой схеме нет и сырой доступ к дискетам из userspace
 * не нужен (и быть не должен — кому он в системе, решает только ядро).
 *
 * Порядок записи — единственная защита от обрыва питания:
 *   1. тело (LBA 18..): новый образ пишется ЦЕЛИКОМ, заголовок пока
 *      СТАРЫЙ (загрузчик в этот момент ещё видит старую пару);
 *   2. сверка: записанное прочитывается заново и сравнивается с файлом
 *      сектор за сектором — битый сектор виден ДО переключения;
 *   3. заголовок (LBA 17) — одним сектором, ПОСЛЕДНИМ.
 * Обрыв до шага 3 оставляет на диске битое тело при (в целом) валидной
 * старой магии — загрузчик увидит несоответствие и встанет с ошибкой,
 * а не загрузит мусор. Это осознанный компромисс, а не гарантия:
 * полноценный откат «при обрыве грузится старое ядро» требует A/B-слотов
 * и правки загрузчика — отдельный Этап (docs §16.4, «Чего схема не
 * делает»). Восстановление после обрыва — пересборка образа с флешки.
 *
 * Файл-источник — /boot/kernel.bin, путь ЗАШИТ: syscall без аргументов,
 * чтобы его нельзя было уговорить перезаписать загрузочную область
 * первым попавшимся файлом. Перед вызовом sysupdate сверил sha256 файла
 * с манифестом; здесь остаются грубые проверки (разумный размер). */
#define KUP_HDR_LBA     17      /* LBA заголовка — согласовано с boot.asm   */
#define KUP_BODY_LBA    18      /* LBA тела — и с tools/mkimage.py          */
#define KUP_PATH        "/boot/kernel.bin"
#define KUP_MAGIC       0x31554445u /* 'EDU1' LE — ровно MAGIC из mkimage  */
#define KUP_MIN_BYTES   512u           /* меньше сектора — не образ          */
#define KUP_MAX_BYTES   (268u * 1024u) /* потолок SFS: 12+256 блоков по 1 КиБ
                                        * (268 КиБ < 384 КиБ стейджинга в
                                        * boot.asm — действует самый узкий)  */

/* Рабочие буферы статические, не стековые: syscall-стек (8 КиБ) держать
 * лишний килобайт подряд не стоит, а одновременных kupdate не бывает —
 * защищаемся флагом (параллельный вызов — EAGAIN, §12-любимый приём). */
static uint8_t      g_kup_buf[512];   /* сектор на запись/чтение заголовка */
static uint8_t      g_kup_sec[512];   /* сектор тела из файла              */
static uint8_t      g_kup_chk[512];   /* сектор, прочитанный обратно       */
static int          g_kup_busy;       /* флаг «kupdate уже идёт»           */

static int sys_kupdate(void)
{
    struct vfs_inode ino;
    uint32_t size, sectors, entry;
    int rc, n;

    if (task_current()->uid != 0)
        return -EPERM;                  /* только root — как в sys_reboot  */
    if (g_kup_busy)
        return -EAGAIN;                 /* второй kupdate параллельно      */

    g_kup_busy = 1;
    rc = vfs_lookup(KUP_PATH, &ino);
    if (rc != FS_OK) {
        klog("kupdate: %s не найден — обновляться нечем", KUP_PATH);
        g_kup_busy = 0;
        return rc == FS_ENOENT ? -ENOENT : -EIO;
    }
    if (!S_ISREG(ino.raw.mode)) {       /* каталог/устройство — не образ  */
        klog("kupdate: %s — не обычный файл", KUP_PATH);
        g_kup_busy = 0;
        return -EINVAL;
    }

    size = ino.raw.size;
    if (size < KUP_MIN_BYTES || size > KUP_MAX_BYTES) {
        klog("kupdate: размер %u вне диапазона %u..%u — отклонено",
             size, KUP_MIN_BYTES, KUP_MAX_BYTES);
        g_kup_busy = 0;
        return -EINVAL;
    }
    sectors = (size + 511) / 512;

    /* Старый заголовок нужен заодно как источник entry: адрес входа
     * (0x100000) — константа проекта, но переписывать его «из головы»
     * нельзя — заголовок это истина для загрузчика, и новый обязан
     * унаследовать то, что там записано. */
    if (ata_read_sectors(KUP_HDR_LBA, 1, g_kup_buf) != 0) {
        klog("kupdate: заголовок с LBA %u не читается", KUP_HDR_LBA);
        g_kup_busy = 0;
        return -EIO;
    }
    if (*(const uint32_t *)g_kup_buf != KUP_MAGIC) {
        klog("kupdate: на диске битый заголовок (магия не 'EDU1') — "
             "применять образ нельзя, спасает только пересборка ISO");
        g_kup_busy = 0;
        return -EIO;
    }
    entry = *(const uint32_t *)(g_kup_buf + 4);

    klog("kupdate: %s: %u байт (%u секторов) → LBA %u..",
         KUP_PATH, size, sectors, KUP_BODY_LBA);

    /* --- шаг 1: тело образа --------------------------------------------- */
    for (uint32_t s = 0; s < sectors; s++) {
        memset(g_kup_sec, 0, sizeof(g_kup_sec));
        n = vfs_read(&ino, s * 512, g_kup_sec, 512);
        if (n < 0) {
            klog("kupdate: чтение файла на секторе %u не удалось", s);
            g_kup_busy = 0;
            return -EIO;
        }
        /* последний сектор добит нулями memset: за концом файла на диске
         * не должно остаться мусора от старого, более длинного образа */
        if (ata_write_sectors(KUP_BODY_LBA + s, 1, g_kup_sec) != 0) {
            klog("kupdate: запись сектора %u не удалась — образ НЕ применён",
                 s);
            g_kup_busy = 0;
            return -EIO;
        }
    }

    /* --- шаг 2: сверка прочитанного (диск мог соврать — проверяем) ------- */
    for (uint32_t s = 0; s < sectors; s++) {
        memset(g_kup_sec, 0, sizeof(g_kup_sec));
        n = vfs_read(&ino, s * 512, g_kup_sec, 512);
        if (n < 0 ||
            ata_read_sectors(KUP_BODY_LBA + s, 1, g_kup_chk) != 0 ||
            memcmp(g_kup_sec, g_kup_chk, 512) != 0) {
            klog("kupdate: сверка НЕ сошлась на секторе %u — образ "
                 "не применён, заголовок не тронут", s);
            g_kup_busy = 0;
            return -EIO;
        }
    }
    klog("kupdate: тело записано, сверка прочитанного — сходится");

    /* --- шаг 3: заголовок — ОДНИМ сектором, ПОСЛЕДНИМ -------------------- */
    memset(g_kup_buf, 0, sizeof(g_kup_buf));
    *(uint32_t *)(g_kup_buf + 0)  = KUP_MAGIC;
    *(uint32_t *)(g_kup_buf + 4)  = entry;
    *(uint32_t *)(g_kup_buf + 8)  = size;
    *(uint32_t *)(g_kup_buf + 12) = sectors;
    if (ata_write_sectors(KUP_HDR_LBA, 1, g_kup_buf) != 0 ||
        ata_read_sectors(KUP_HDR_LBA, 1, g_kup_chk) != 0 ||
        memcmp(g_kup_buf, g_kup_chk, 16) != 0) {
        klog("kupdate: заголовок записать не удалось — ядро НЕ применено "
             "(старое тело перезаписано, повторите обновление)");
        g_kup_busy = 0;
        return -EIO;
    }

    klog("kupdate: заголовок LBA %u записан (entry 0x%08x, %u байт) — "
         "вступит в силу после перезагрузки", KUP_HDR_LBA, entry, size);
    g_kup_busy = 0;
    return 0;
}

/* --- сокеты (Этап 13) ----------------------------------------------------
 *
 * В i386 Linux сокетов нет в «перечисленных» syscall'ах: все они идут
 * через один мультиплексор SYS_SOCKETCALL (102) — первый аргумент это
 * номер подвызова, второй указатель на МАССИВ 32-битных аргументов в
 * user-памяти. Так исторически сделано, и ABI — контракт: наш libc
 * шлёт ровно так же (libc/src/net.c).
 *
 * Читаем СТРОГО столько слов, сколько положено подвызову (таблица nargs):
 * массив может упираться в границу страницы, а demand-paging'а у нас нет
 * (docs §4) — лишний байт дал бы page fault без вины вызывающего. */

static int sock_fd_get(int fd, struct socket **out)
{
    struct vfs_file *f = fd_get(fd);

    if (!f)
        return -EBADF;
    if (f->kind != FILE_SOCK)
        return -ENOTSOCK;
    *out = f->sock;
    return 0;
}

static int sys_socketcall(uint32_t call, const int32_t *uargs)
{
    /* Ноль = «подвызов не поддерживается». Номера — из i386 Linux. */
    static const uint8_t nargs[16] = {
        [1] = 3,   /* socket(domain, type, protocol)     */
        [3] = 3,   /* connect(fd, addr, addrlen)         */
        [7] = 3,   /* getpeername(fd, addr, addrlen*)    */
        [9] = 4,   /* send(fd, buf, len, flags)          */
        [10] = 4,  /* recv(fd, buf, len, flags)          */
        [11] = 6,  /* sendto(fd, buf, len, fl, to, al)   */
        [12] = 6,  /* recvfrom(fd, buf, len, fl, fr, al) */
    };
    int32_t a[6];
    struct socket *s;
    uint32_t n;
    int rc;

    if (call >= sizeof(nargs) || !(n = nargs[call]))
        return -ENOSYS;                    /* bind/listen/accept — TODO     */
    for (uint32_t i = 0; i < n; i++)
        a[i] = uargs[i];

    switch (call) {
    case 1: {                               /* socket(domain, type, proto)  */
        struct vfs_file *f;
        int fd;

        if (a[0] != AF_INET)
            return -EAFNOSUPPORT;          /* UNIX/S_PACKET не делаем       */
        if (a[1] != SOCK_STREAM && a[1] != SOCK_DGRAM)
            return -EINVAL;
        if (a[2] != 0)
            return -EINVAL;                /* протокол выбирает только тип  */
        if (!net_ready())
            return -ENETDOWN;              /* Linux: «интерфейса нет»       */
        f = sock_file_new((int)a[1]);
        if (!f)
            return -ENFILE;
        fd = fd_alloc(f);
        if (fd < 0) {
            vfs_file_close(f);
            return -ENFILE;
        }
        return fd;
    }

    case 3: {                               /* connect(fd, addr, addrlen)   */
        struct sockaddr_in sa;

        rc = sock_fd_get((int)a[0], &s);
        if (rc != 0)
            return rc;
        if (a[2] < (int32_t)sizeof(sa))
            return -EINVAL;                /* короткий sockaddr — не берём */
        memcpy(&sa, (const void *)(uintptr_t)a[1], sizeof(sa));
        if (sa.sin_family != AF_INET)
            return -EAFNOSUPPORT;
        if (s->type == SOCK_STREAM && s->state == TCP_ESTABLISHED)
            return -EISCONN;
        return sock_connect(s, sa.sin_addr, sa.sin_port);
    }

    case 7: {                               /* getpeername(fd, addr, alen*)  */
        struct sockaddr_in sa;
        int32_t ulen;

        rc = sock_fd_get((int)a[0], &s);
        if (rc != 0)
            return rc;
        if (a[2] == 0 || a[1] == 0)
            return -EINVAL;
        /* a[2] — УКАЗАТЕЛЬ на socklen_t (как в Linux): сначала читаем
         * «сколько места есть», потом пишем туда ровно столько, сколько
         * влезает, а в указатель возвращаем полный размер адреса. */
        ulen = *(int32_t *)(uintptr_t)a[2];
        if (ulen < 0)
            return -EINVAL;
        memset(&sa, 0, sizeof(sa));
        sa.sin_family = AF_INET;
        sa.sin_port = s->rport;
        sa.sin_addr = s->rip;
        if (ulen > 0)
            memcpy((void *)(uintptr_t)a[1], &sa,
                   (size_t)(ulen < (int32_t)sizeof(sa) ? ulen
                                                       : (int32_t)sizeof(sa)));
        *(int32_t *)(uintptr_t)a[2] = (int32_t)sizeof(sa);
        return 0;
    }

    case 9:                                 /* send(fd, buf, len, flags)    */
    case 10:                                /* recv(fd, buf, len, flags)    */
        rc = sock_fd_get((int)a[0], &s);
        if (rc != 0)
            return rc;
        /* SIMPLIFIED: flags (a[3]) принимаем и игнорируем — MSG_PEEK и
         * MSG_WAITALL в учебной системе никому не нужны. */
        if (a[1] == 0 && a[2] != 0)
            return -EFAULT;
        if (call == 9)
            return sock_write(s, (const void *)(uintptr_t)a[1],
                              (uint32_t)a[2]);
        return sock_read(s, (void *)(uintptr_t)a[1], (uint32_t)a[2]);

    case 11: {                              /* sendto(..., to, addrlen)     */
        struct sockaddr_in sa;
        uint32_t dip = 0;
        uint16_t dport = 0;

        rc = sock_fd_get((int)a[0], &s);
        if (rc != 0)
            return rc;
        if (a[4] != 0) {
            if (a[5] < (int32_t)sizeof(sa))
                return -EINVAL;
            memcpy(&sa, (const void *)(uintptr_t)a[4], sizeof(sa));
            if (sa.sin_family != AF_INET)
                return -EAFNOSUPPORT;
            dip = sa.sin_addr;
            dport = sa.sin_port;
        }
        if (a[1] == 0 && a[2] != 0)
            return -EFAULT;
        return sock_sendto(s, (const void *)(uintptr_t)a[1],
                           (uint32_t)a[2], dip, dport);
    }

    case 12: {                              /* recvfrom(..., fr, alen*)      */
        struct sockaddr_in sa;
        int n2;

        rc = sock_fd_get((int)a[0], &s);
        if (rc != 0)
            return rc;
        /* ВАЖНО: у recvfrom (в отличие от sendto) addrlen приходит
         * УКАЗАТЕЛЕМ — Linux так и делает: сначала читает «сколько места
         * есть», потом пишет туда «сколько получилось». */ {
            int32_t ulen = a[5] ? *(int32_t *)(uintptr_t)a[5]
                                : (int32_t)sizeof(sa);
            int32_t ncopy;

            if (ulen < 0)
                return -EINVAL;
            n2 = sock_recvfrom(s, (void *)(uintptr_t)a[1], (uint32_t)a[2],
                               a[4] != 0 ? &sa : NULL);
            if (n2 >= 0 && a[4] != 0) {
                ncopy = ulen < (int32_t)sizeof(sa) ? ulen
                                                   : (int32_t)sizeof(sa);
                if (ncopy > 0)
                    memcpy((void *)(uintptr_t)a[4], &sa, (size_t)ncopy);
            }
            if (n2 >= 0 && a[5] != 0)
                *(int32_t *)(uintptr_t)a[5] = (int32_t)sizeof(sa);
        }
        return n2;
    }

    default:
        return -ENOSYS;
    }
}

void syscall_dispatch(struct irq_frame *f)
{
    int32_t num = (int32_t)f->eax;
    int32_t ret;

    switch (num) {
    case SYS_EXIT:
        task_exit((int)f->ebx);         /* не возвращается: → ZOMBIE → свитч */
        ret = 0;
        break;
    case SYS_FORK:
        ret = task_fork(f);             /* EAX ребёнка там уже выставлен в 0 */
        break;
    case SYS_READ:
        ret = sys_read((int)f->ebx, (char *)(uintptr_t)f->ecx, f->edx);
        break;
    case SYS_WRITE:
        ret = sys_write((int)f->ebx, (const char *)(uintptr_t)f->ecx, f->edx);
        break;
    case SYS_OPEN:
        /* open(path, flags, mode): ebx = путь, ecx = флаги, edx = mode
         * (Linux-ABI: mode читается только при O_CREAT). */
        ret = sys_open((const char *)(uintptr_t)f->ebx, (int)f->ecx, f->edx);
        break;
    case SYS_CLOSE:
        ret = sys_close((int)f->ebx);
        break;
    case SYS_CHDIR:
        ret = sys_chdir((const char *)(uintptr_t)f->ebx);
        break;
    case SYS_GETCWD:
        /* getcwd(buf, size): 0-код = длина пути (Linux возвращает len),
         * <0 = ERANGE/EINVAL. */
        ret = sys_getcwd((char *)(uintptr_t)f->ebx, f->ecx);
        break;
    case SYS_PIPE:
        /* pipe(int fds[2]): ebx = user-указатель на int[2]. */
        ret = sys_pipe((int *)(uintptr_t)f->ebx);
        break;
    case SYS_SOCKETCALL:
        /* socketcall(int call, const int *args): подвызов + массив
         * аргументов (Этап 13; расклад — в sys_socketcall). */
        ret = sys_socketcall((uint32_t)f->ebx,
                             (const int32_t *)(uintptr_t)f->ecx);
        break;
    case SYS_DUP2:
        ret = sys_dup2((int)f->ebx, (int)f->ecx);
        break;
    case SYS_IOCTL:
        /* ioctl(fd, cmd, arg): cmd — Linux-числа TCGETS/TCSETS (tty.h)
         * плюс свой KIOCCURSOR (systemconf cursor). */
        ret = sys_ioctl((int)f->ebx, f->ecx, f->edx);
        break;
    case SYS_GETDENTS:
        /* getdents(fd, buf, count): заполняет buf linux_dirent-записями,
         * возвращает число байт или 0 (конец каталога). */
        ret = sys_getdents((int)f->ebx, (char *)(uintptr_t)f->ecx, f->edx);
        break;
    case SYS_WAITPID:
        /* waitpid(pid, stat_loc, ...): ebx = pid (-1 = любой ребёнок),
         * ecx = указатель на int, куда положить код выхода. */
        ret = task_wait((int)f->ebx, (int *)(uintptr_t)f->ecx);
        break;
    case SYS_EXECVE:
        ret = task_execve((const char *)(uintptr_t)f->ebx,
                          (char *const *)(uintptr_t)f->ecx);
        break;
    case SYS_GETPID:
        ret = task_current_pid();
        break;

    /* --- Этап 10 --- */
    case SYS_MKDIR:
        ret = sys_mkdir((const char *)(uintptr_t)f->ebx, f->ecx);
        break;
    case SYS_UNLINK:
        ret = sys_unlink((const char *)(uintptr_t)f->ebx);
        break;
    case SYS_RMDIR:
        ret = sys_rmdir((const char *)(uintptr_t)f->ebx);
        break;
    case SYS_RENAME:
        ret = sys_rename((const char *)(uintptr_t)f->ebx,
                         (const char *)(uintptr_t)f->ecx);
        break;
    case SYS_GETUID:
        ret = sys_getuid();
        break;
    case SYS_GETGID:
        ret = sys_getgid();
        break;
    case SYS_SETUID:
        ret = sys_setuid(f->ebx);
        break;
    case SYS_SETGID:
        ret = sys_setgid(f->ebx);
        break;
    case SYS_NANOSLEEP:
        /* nanosleep(req, rem): оба — user-указатели на struct timespec
         * (два int32: секунды, наносекунды), rem может быть NULL. */
        ret = sys_nanosleep((const uint32_t *)(uintptr_t)f->ebx,
                            (uint32_t *)(uintptr_t)f->ecx);
        break;
    case SYS_REBOOT:
        /* reboot(magic, magic2, cmd): аргументы в EBX/ECX/EDX. */
        ret = sys_reboot(f->ebx, f->ecx, f->edx);
        break;
    case SYS_KUPDATE:
        /* kupdate(): обновление ядра (Этап 25) — аргументов нет, путь
         * /boot/kernel.bin зашит в ядре (см. sys_kupdate). */
        ret = sys_kupdate();
        break;
    case SYS_POLL:
        /* poll(fds, nfds, timeout_ms): опрос готовности fd (Этап 27) —
         * ebx = user-массив fd, ecx = их число, edx = таймаут в мс (−1 = ждать
         * вечно). Возвращает битмаску готовых fd, 0 = таймаут. */
        ret = sys_poll((const int *)(uintptr_t)f->ebx, (int)f->ecx,
                       (int)f->edx);
        break;
    case SYS_GUIEDIT:
        /* guiedit(op, arg1, arg2, len): очередь ed → Блокнот (Этап 37),
         * в том числе на read-only live-CD. */
        ret = sys_guiedit((int)f->ebx, f->ecx, f->edx);
        break;
    case SYS_GUICTL:
        ret = sys_guictl((int)f->ebx);
        break;
    case SYS_STAT:
        /* stat(path, buf): ebx = путь, ecx = указатель на struct stat. */
        ret = sys_stat((const char *)(uintptr_t)f->ebx,
                       (struct stat *)(uintptr_t)f->ecx);
        break;
    case SYS_FSTAT:
        ret = sys_fstat((int)f->ebx, (struct stat *)(uintptr_t)f->ecx);
        break;
    default:
        klog("syscall: %d not implemented (ENOSYS)", num);
        ret = -ENOSYS;
        break;
    }

    f->eax = (uint32_t)ret;
}
