/* rudo — выполнить команду с привилегиями другой учётной записи
 * (docs §12.19), как в Linux:
 *
 *   rudo [-u user] command [args]    (по умолчанию — от root)
 *   rudo --help                      эта справка
 *
 * УСЛОВИЯ (порядок как в настоящем rudo: сначала политика, потом пароль):
 *   1. вызывающий — root (тогда дальше ничего не спрашиваем) ИЛИ его
 *      имя лежит в /etc/rudoers; иначе — знаменитая строка про incident;
 *   2. СВОЙ пароль (не чужой!), одна попытка: право дал rudoers,
 *      а личность доказывает пароль вызывающего;
 *   3. setgid/setuid на цель и exec команды.
 *
 * МЕХАНИКА (§12.19): rudo — setuid-бинарник в образе (бит 04000, см.
 * mkfs.py --suid): при exec ядро делает эффективным uid владельца
 * (root), а ruid вызывающего сохраняет — по нему getuid() здесь и
 * узнаёт, кто зовёт, пока rudo сам не станет целью через setuid.
 *
 * SIMPLIFIED (честно): нет policy-файлов (только список в rudoers), нет
 * timestamp-кэша пароля (спрашиваем на каждый запуск), нет syslog'а —
 * об успешных запусках молчим, как настоящий rudo в терминал, только
 * без строк в журнал; аргументы -g/-E/-i/-s не реализованы.
 */
#include "stdio.h"
#include "string.h"
#include "syscall.h"                    /* getuid/setuid/execve/ioctl      */
#include "pwd.h"                        /* pw_getpwnam/pw_rudoers/pw_check */
#include "termios.h"                    /* TCGETS/TCSETS: сырой режим      */

/* Терминал в сырой режим (копия из login.c, SIMPLIFIED: общий слой
 * чтения строки userland-программы пока не вынесли). Без этого пароль
 * ушёл бы на экран — как и в login/su. Безопасно вызывать повторно. */
static void raw_tty(void)
{
    struct termios t;

    if (ioctl(0, TCGETS, &t) == 0) {
        t.c_lflag = 0;
        ioctl(0, TCSETS, &t);
    }
}

/* Прочитать пароль-строку без эха. Возвращает длину, <0 — отмена
 * (Ctrl+D на пустой строке). Байта 3 не бывает: Ctrl+C перехватывает
 * kbd.c (§14.9). Копия login'овской read_line — SIMPLIFIED. */
static int read_pass(char *out, int max)
{
    int len = 0;

    for (;;) {
        char c;
        if (read(0, &c, 1) != 1)
            return -1;

        unsigned char uc = (unsigned char)c;

        if (uc == '\r' || uc == '\n') {          /* Enter */
            write(1, "\n", 1);
            out[len] = '\0';
            return len;
        }
        if (uc == 8 || uc == 127) {              /* Backspace */
            if (len > 0) {
                len--;
                write(1, "\b \b", 3);
            }
            continue;
        }
        if (uc == 4 && len == 0)                 /* Ctrl+D на пустой — выход */
            return -1;
        if (uc >= 32 && uc < 127 && len < max - 1)
            out[len++] = (char)uc;
    }
}

/* Свой пароль вызывающего: 0 — верный, -1 — нет. Приглашение на stderr
 * (как в Linux): при stdout-редиректе оно останется на терминале. */
static int ask(const char *who)
{
    char pass[64], rec[64];

    raw_tty();
    fprintf(2, "rudo: password for %s: ", who);
    if (read_pass(pass, sizeof(pass)) < 0) {
        fprintf(2, "\n");
        return -1;
    }
    if (pw_shadow(who, rec, sizeof(rec)) != 0)
        rec[0] = '\0';                   /* записи нет = пароль не задан    */
    if (!pw_check(rec, pass)) {
        fprintf(2, "rudo: 1 incorrect password attempt\n");
        return -1;
    }
    return 0;
}

static void usage(int fd)
{
    fprintf(fd, "Usage: rudo [-u user] command [args]\n"
                "Run a command as another user (default: root).\n"
                "The caller must be listed in \\etc\\rudoers (root always\n"
                "is) and answers with their OWN password.\n");
}

/* Путь команды → execve: «id» → "/bin/id" — тот же приём, что в sh
 * (SIMPLIFIED: единственный каталог PATH). Возвращает -1, если exec
 * не удался (в т.ч. имя длиннее буфера — «not found» ниже). */
static int exec_cmd(char *const argv[])
{
    char bin[128];
    const char *path = argv[0];

    /* Этап 20: путь с '\' или буквой диска — уже абсолютный, уходит как
     * есть (ядро разберёт оба стиля); иначе — имя из \bin. */
    char c0 = path[0];
    int rooted = (c0 == '/' || c0 == '\\') ||
                 (c0 && path[1] == ':' &&
                  ((c0 >= 'a' && c0 <= 'z') || (c0 >= 'A' && c0 <= 'Z')));
    if (!rooted) {
        if (strlen(path) + 6 > sizeof(bin))
            return -1;                    /* имя длиннее буфера — «not found» */
        memcpy(bin, "/bin/", 5);
        strcpy(bin + 5, path);
        path = bin;
    }
    execve(path, argv);
    return -1;
}

int main(int argc, char **argv)
{
    int i = 1;                            /* индекс команды в argv           */
    const char *target_name = "root";

    if (argc == 2 && (!strcmp(argv[1], "--help") || !strcmp(argv[1], "-h"))) {
        usage(1);
        return 0;
    }
    if (argc >= 3 && !strcmp(argv[1], "-u")) {
        target_name = argv[2];
        i = 3;
    } else if (argc >= 2 && argv[1][0] == '-') {
        usage(2);                         /* неизвестная опция (help выше)   */
        return 1;
    }
    if (i >= argc) {
        fprintf(2, "rudo: a command is required\n");
        usage(2);
        return 1;
    }

    struct pw_entry e;
    if (pw_getpwnam(target_name, &e) != 0) {
        fprintf(2, "rudo: %s: unknown user\n", target_name);
        return 1;
    }

    if (getuid() != 0) {
        /* ruid — вызывающий: мы ещё не меняли uid. Проверка политики
         * ДО пароля: постороннему пароль не предлагаем (§12.19). */
        const char *me = getlogin();

        if (!pw_rudoers(me)) {
            fprintf(2, "rudo: %s is not in the rudoers file. "
                       "This incident will be reported.\n", me);
            return 1;
        }
        if (ask(me) != 0)
            return 1;
    }

    /* Привилегии: gid до uid (как в login — после setuid обратно нельзя). */
    if (setgid(e.gid) < 0 || setuid(e.uid) < 0) {
        fprintf(2, "rudo: cannot set uid/gid\n");
        return 1;
    }

    char *cmd[9];                         /* ядро принимает до 8 аргументов  */
    int n = 0;
    while (i < argc && n < 8)
        cmd[n++] = argv[i++];
    cmd[n] = NULL;

    exec_cmd(cmd);
    fprintf(2, "rudo: %s: command not found\n", cmd[0]);
    return 127;
}
