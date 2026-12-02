/* systemconf.c — настройки системы: курсор (§14.8) и автообновление (§18).
 *
 *   systemconf cursor enable    — мышь и листание терминала колесиком есть;
 *   systemconf cursor disable   — мыши и листания колесиком нет;
 *   systemconf cursor           — показать текущее состояние;
 *
 *   systemconf updates update   — обновить систему из репозитория;
 *   systemconf updates autoupdate yes|no — включить/выключить проверку
 *                                  обновлений при каждой загрузке;
 *   systemconf updates autoupdate — показать текущее состояние;
 *
 *   systemconf process start gui — запустить графическую оболочку;
 *   systemconf process stop gui  — попросить живую GUI завершиться
 *                                  (она вернёт текстовую консоль);
 *   systemconf process status gui — running / not running (код 0/1).
 *
 * Тот же Unix-принцип, что у clear.c: ядро не знает слова «systemconf».
 * cursor — просто ioctl(KIOCCURSOR) на stdout (stdout тут tty, как
 * TCGETS/TCSETS у шелла); флаг один на оба эффекта — показ стрелки
 * указателя и прокрутку истории колесом; PgUp/PgDn с КЛАВИАТУРЫ от него
 * не зависят. Подробности — docs §14.8.
 *
 * updates собирается без единого нового syscall'а и без правок ядра —
 * всё делается из того, что userland уже умеет (docs §18):
 *
 *   · `updates update` = fork + execve(/bin/sysupdate) + waitpid: все
 *     сообщения печатает сам sysupdate, systemconf только ждёт и
 *     возвращает его код выхода — так же rc зовёт sysupdate --boot;
 *   · `updates autoupdate yes|no` = правка /etc/update.conf: находим
 *     строку ключа `auto` (строки-комментарии с '#' не трогаем — в
 *     шапке файла слова «auto» хватает) и подменяем только её, весь
 *     остальной файл уходит байт-в-байт. Разбор зеркальный sysupdate
 *     (docs §16.5): "ключ значение", '#' — комментарий, значение
 *     только yes/no.
 *
 * На live-CD корень read-only — open(O_WRONLY) честно отдаёт отказ и
 * systemconf сообщает об этом, не пытаясь обходить EROFS.
 *
 * TODO: переживать перезагрузку для cursor (хранить состояние в /etc) —
 * когда в системе появится слой конфигурации. Автообновление переживает
 * уже сейчас: его состояние — сама строка `auto` в /etc/update.conf.
 */
#include "stdio.h"
#include "stdlib.h"                     /* exit() — код 127 в ребёнке      */
#include "string.h"
#include "termios.h"                    /* KIOCCURSOR, CURSOR_* (зеркало)   */
#include "syscall.h"                    /* ioctl, open, fork, execve, ...   */

#define CFG_PATH "\\etc\\update.conf"
#define CFG_MAX  2048                   /* лимит sysupdate: файл целиком    */

static void usage(void)
{
    printf("usage: systemconf cursor enable|disable\n");
    printf("       systemconf updates update|autoupdate yes|no\n");
    printf("       systemconf process start gui\n");
    printf("       systemconf process stop gui\n");
    printf("       systemconf process status gui\n");
}

/* --- /etc/update.conf: ключ auto -----------------------------------------
 * Разбор зеркальный sysupdate (docs §16.5): строка ключа — "auto "
 * после обрезки пробелов по краям, строки с '#' — комментарии (в шапке
 * update.conf слова «auto» хватает — трогаем только настоящий ключ).
 * Файл читается целиком, с тем же пределом, что у sysupdate: конфиг,
 * а не поток. */

static int cfg_read(char *buf, int max)
{
    int fd = open(CFG_PATH, O_RDONLY, 0);
    int n, got = 0;

    if (fd < 0)
        return -1;
    while (got < max - 1) {
        n = read(fd, buf + got, (size_t)(max - 1 - got));
        if (n <= 0)
            break;
        got += n;
    }
    close(fd);
    buf[got] = 0;
    return got;
}

/* Найти строку ключа auto. Если нашли — отдаём её сырые границы
 * [*ls, *le) (le включает '\n', если он был) и значение в *on: 1 только
 * при точном "yes" — ровно так же трактует sysupdate. NULL — строки
 * нет, *on не трогаем. */
static const char *cfg_find(const char *buf, const char **ls,
                            const char **le, int *on)
{
    const char *p = buf;

    while (*p) {
        const char *nl = strchr(p, '\n');
        const char *end = nl ? nl : p + strlen(p);
        const char *s = p, *e = end;

        while (s < e && (*s == ' ' || *s == '\t'))
            s++;
        while (e > s && (e[-1] == ' ' || e[-1] == '\t'))
            e--;
        if (s < e && *s != '#' && strncmp(s, "auto ", 5) == 0) {
            const char *v = s + 5;

            while (v < e && (*v == ' ' || *v == '\t'))
                v++;
            *ls = p;
            *le = nl ? nl + 1 : end;
            *on = (e - v == 3 && strncmp(v, "yes", 3) == 0);
            return *ls;
        }
        if (!nl)
            break;
        p = nl + 1;
    }
    return NULL;
}

/* Текущее состояние: 0/1; -1 — файла нет. Строки auto нет — выключено
 * (так же её трактует сам sysupdate при чтении конфига). */
static int cfg_get(void)
{
    static char buf[CFG_MAX];
    const char *ls, *le;
    int on = 0;

    if (cfg_read(buf, sizeof(buf)) < 0)
        return -1;
    cfg_find(buf, &ls, &le, &on);
    return on;
}

/* Переписать ключ auto: 0 — готово; -1 — файла нет; -2 — запись не
 * удалась (на live-CD корень read-only — честный отказ от ядра, никаких
 * попыток обойти EROFS); -3 — файл не влез в буфер. Подменяется ТОЛЬКО
 * строка ключа: комментарии и repo уходят байт-в-байт. Новая строка
 * всегда с '\n' — ключ станет самодостаточной строкой даже в файле,
 * который не оканчивался переводом строки. */
static int cfg_set(int on)
{
    static char buf[CFG_MAX];
    static char out[CFG_MAX + 16];
    const char *ls = NULL, *le = NULL, *hit;
    const char *val = on ? "auto yes\n" : "auto no\n";
    size_t vlen = on ? 9 : 8;
    size_t pre, rest, len;
    int key = 0, fd, w;

    if (cfg_read(buf, sizeof(buf)) < 0)
        return -1;
    hit = cfg_find(buf, &ls, &le, &key);
    if (hit) {                          /* подменяем строку ключа          */
        pre = (size_t)(ls - buf);
        rest = strlen(le);
        len = pre + vlen + rest;
        if (len >= CFG_MAX)
            return -3;
        memcpy(out, buf, pre);
        memcpy(out + pre, val, vlen);
        memcpy(out + pre + vlen, le, rest);
    } else {                            /* ключа не было — дописываем      */
        len = strlen(buf);
        if (len + vlen >= CFG_MAX)
            return -3;
        memcpy(out, buf, len);
        memcpy(out + len, val, vlen);
        len += vlen;
    }

    fd = open(CFG_PATH, O_WRONLY | O_TRUNC, 0);
    if (fd < 0)
        return -2;
    w = write(fd, out, len);
    close(fd);
    return (w == (int)len) ? 0 : -2;
}

/* Запустить обновление: просто дочерний /bin/sysupdate — все сообщения,
 * вся логика и код выхода его, systemconf лишь ждёт и отдаёт как есть
 * (waitpid в этом ядре кладёт в status ровно код выхода — как в init
 * и sh). Так же rc зовёт sysupdate --boot из /etc/rc. */
static int run_update(void)
{
    char *av[] = { "sysupdate", NULL };
    int status = 0;
    int pid = fork();

    if (pid == 0) {
        execve("\\bin\\sysupdate", av);
        fprintf(2, "systemconf: cannot run \\bin\\sysupdate\n");
        exit(127);                      /* 127 — «нет файла», как в шелле */
    }
    if (pid < 0) {
        fprintf(2, "systemconf: fork failed\n");
        return 1;
    }
    waitpid(pid, &status, 0);
    return status;
}

/* systemconf updates ... */
static int updates_cmd(int argc, char **argv)
{
    if (argc == 2 && !strcmp(argv[1], "update"))
        return run_update();

    if (argc == 2 && !strcmp(argv[1], "autoupdate")) {   /* состояние     */
        int on = cfg_get();

        if (on < 0) {
            fprintf(2, "systemconf: cannot read %s\n", CFG_PATH);
            return 1;
        }
        printf("updates: autoupdate %s\n", on ? "yes" : "no");
        return 0;
    }

    if (argc == 3 && !strcmp(argv[1], "autoupdate")) {   /* установка     */
        int on, rc;

        if (!strcmp(argv[2], "yes"))
            on = 1;
        else if (!strcmp(argv[2], "no"))
            on = 0;
        else {
            usage();
            return 1;
        }
        rc = cfg_set(on);
        if (rc == -1) {
            fprintf(2, "systemconf: cannot read %s\n", CFG_PATH);
            return 1;
        }
        if (rc == -2) {
            fprintf(2, "systemconf: cannot write %s (read-only root?)\n",
                   CFG_PATH);
            return 1;
        }
        if (rc == -3) {
            fprintf(2, "systemconf: %s too long to edit\n", CFG_PATH);
            return 1;
        }
        printf("updates: autoupdate %s\n", on ? "enabled" : "disabled");
        return 0;
    }

    usage();
    return 1;
}

int main(int argc, char **argv)
{
    if (argc >= 2 && strcmp(argv[1], "updates") == 0)
        return updates_cmd(argc - 1, argv + 1);

    /* Процесс GUI — не демон: start делает execve, stop лишь передаёт
     * ядру флаг. Сама gui опрашивает его в login/desktop-циклах и
     * корректно возвращает экран текстовой консоли. */
    if (argc >= 3 && strcmp(argv[1], "process") == 0 &&
        strcmp(argv[2], "start") == 0) {
        if (argc >= 4 && strcmp(argv[3], "gui") == 0) {
            char *args[] = { "/bin/gui", NULL };

            /* Не запускаем второй экземпляр поверх живого GUI: это
             * оставило бы два владельца консоли и сломало stop. */
            if (gui_edit_active()) {
                printf("systemconf: gui is already running\n");
                return 1;
            }
            execve("/bin/gui", args);
            printf("systemconf: cannot start gui\n");
            return 1;
        }
        usage();
        return 1;
    }

    if (argc >= 4 && strcmp(argv[1], "process") == 0 &&
        strcmp(argv[2], "status") == 0 &&
        strcmp(argv[3], "gui") == 0) {
        if (gui_edit_active()) {
            printf("gui: running\n");
            return 0;
        }
        printf("gui: not running\n");
        return 1;
    }

    if (argc >= 4 && strcmp(argv[1], "process") == 0 &&
        strcmp(argv[2], "stop") == 0 &&
        strcmp(argv[3], "gui") == 0) {
        if (!gui_edit_active()) {
            printf("systemconf: gui is not running\n");
            return 1;
        }
        if (gui_control(GUI_CTL_STOP) < 0) {
            printf("systemconf: cannot stop gui\n");
            return 1;
        }
        printf("systemconf: gui stop requested\n");
        return 0;
    }

    if (argc < 2 || strcmp(argv[1], "cursor") != 0) {
        usage();
        return 1;
    }

    if (argc == 2) {                    /* без аргументов — состояние       */
        int on = ioctl(1, KIOCCURSOR, (void *)CURSOR_GET);

        if (on < 0) {
            printf("systemconf: KIOCCURSOR failed\n");
            return 1;
        }
        printf("cursor: %s\n", on ? "enabled" : "disabled");
        return 0;
    }

    if (argc == 3 && !strcmp(argv[2], "enable")) {
        ioctl(1, KIOCCURSOR, (void *)CURSOR_ON);
        printf("cursor: mouse pointer and wheel scrolling enabled\n");
        return 0;
    }
    if (argc == 3 && !strcmp(argv[2], "disable")) {
        ioctl(1, KIOCCURSOR, (void *)CURSOR_OFF);
        printf("cursor: mouse pointer and wheel scrolling disabled\n");
        return 0;
    }

    usage();
    return 1;
}
