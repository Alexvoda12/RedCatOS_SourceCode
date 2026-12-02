/* login.c — войти в систему (Этап 10) и ворота первого входа (boot gate).
 *
 * ДВА РЕЖИМА ОДНОЙ ПРОГРАММЫ:
 *   1) argv-форма (`login bob`) — смена пользователя ВНУТРИ сеанса:
 *      спросить имя (или взять из аргумента), пароль без эха, сверить
 *      с /etc/shadow, понизить привилегии, уйти в home и execve шелла;
 *   2) gate-форма (без аргументов, её дёргает init после rc, docs §12.18)
 *      — «ворота» между загрузкой и первым шеллом. Пока войти не
 *      удалось, НЕ ВЫХОДИМ из цикла: опечатка — снова приглашение,
 *      как у настоящего getty. Имя, которого ещё нет в системе, на
 *      СВЕЖЕЙ установке (обычных пользователей нет) превращается в
 *      СОЗДАНИЕ учётной записи: спросить пароль дважды и позвать
 *      userscontrol — login не пишет /etc/passwd сам (одна задача — одна
 *      программа). Успешное создание сразу входит в систему.
 *
 * Что делает настоящий login (и что здесь сохранено один в один):
 *   1) спрашивает имя;
 *   2) спрашивает пароль БЕЗ эха;
 *   3) сверяет с /etc/shadow и, при несовпадении, отвечает без
 *      разборов «нет такого пользователя» или «неверный пароль» —
 *      враг не должен узнать, какая половина не так;
 *   4) понижает привилегии (setgid → setuid);
 *   5) execve СВОЕГО шелла: login превращается в sh и сам исчезает.
 *
 * Почему строку ввода читаем руками: шелл, запустивший login, оставил
 * глобальный termios TTY в raw-режиме (c_lflag = 0), а вернуть его
 * некому — он один на весь терминал (см. docs §6.5). Значит, Backspace
 * и эхо делаем сами: для имени печатаем символ, для пароля — ничего.
 * На всякий случай raw выставляем и сами (raw_tty): из init терминал
 * приходит с ICANON/ECHO, и без этого пароль ушёл бы на экран.
 *
 * Рабочий каталог: argv-форма уходит в home (так и было), а gate-форма
 * НЕ меняет каталог — первый сеанс стартует там, где стоял init (/),
 * как и до появления login. Форматы и хэши — libc/include/pwd.h.
 *
 * SIMPLIFIED: без pam/utmp/wtmp (учётки входов не пишутся), без
 * проверки «не занято ли уже сеансом», повторные попытки не ограничены,
 * пароль в argv userscontrol'а виден в /proc (см. create_user).
 */
#include "stdio.h"
#include "string.h"
#include "stdlib.h"                     /* exit — для дочерней ветки        */
#include "syscall.h"
#include "pwd.h"
#include "termios.h"                    /* TCGETS/TCSETS: сырой режим       */

/* Та же команда, что и для всего остального с учётками (§12.20): add —
 * добавить. Пароль идёт в argv — так же, как шёл он у useradd'а, и виден
 * в /proc (SIMPLIFIED, см. шапку файла). */
#define USERSCONTROL "\\bin\\userscontrol"

/* Терминал в сырой режим: ICANON и ECHO выключены — read(0) отдаёт
 * сырые байты, а эхо рисуем сами (см. шапку). Повторный вызов безопасен:
 * из интерактивного шелла терминал уже сырой. */
static void raw_tty(void)
{
    struct termios t;

    if (ioctl(0, TCGETS, &t) == 0) {
        t.c_lflag = 0;
        ioctl(0, TCSETS, &t);
    }
}

/* Система «свежая»? В /etc/passwd нет НИ ОДНОЙ записи, кроме root.
 * Именно тогда неизвестное имя трактуем не как опечатку, а как
 * приглашение создать первого пользователя. Файл читаем целиком в
 * стек (как init читает /etc/rc): 1 КиБ на 16-кибном стеке — норма. */
static int no_regular_users(void)
{
    int fd = open("\\etc\\passwd", O_RDONLY, 0);
    if (fd < 0)
        return 1;                       /* файла нет — система пустая       */

    char buf[1024];
    int n = 0, r;
    while ((r = read(fd, buf + n, sizeof(buf) - 1 - n)) > 0)
        n += r;
    close(fd);
    buf[n] = 0;

    char *p = buf;
    while (*p) {
        char *line = p;
        while (*p && *p != '\n')
            p++;
        char eol = *p;
        *p = 0;

        /* Имя — всё до первого ':'. Пустые строки и '#' пропускаем. */
        if (line[0] && line[0] != '#') {
            int i = 0;
            while (line[i] && line[i] != ':')
                i++;
            int is_root = (i == 4 && !strncmp(line, "root", 4));
            if (i > 0 && !is_root)
                return 0;               /* есть обычный пользователь        */
        }
        if (!eol)
            break;
        p++;
    }
    return 1;
}

/* Создать учётку вызовом НАСТОЯЩЕГО userscontrol (действие add): он сам
 * проверяет имя, берёт свободный uid, дописывает passwd/shadow и делает
 * home, а ещё и сам печатает, что пошло не так. Возвращает код выхода
 * (0 — успех); причины неудачи остаются на экране — их напечатал
 * userscontrol. */
static int create_user(const char *name, const char *pass)
{
    int pid = fork();

    if (pid < 0) {
        fprintf(2, "login: fork failed\n");
        return -1;
    }
    if (pid == 0) {
        char *argv[] = { USERSCONTROL, (char *)name, (char *)pass,
                         "add", NULL };
        execve(USERSCONTROL, argv);
        fprintf(2, "login: %s not found\n", USERSCONTROL);
        exit(127);
    }

    int status = -1;
    waitpid(pid, &status, 0);
    return status;                      /* 0 — только при чистом выходе 0   */
}

/* Прочитать строку в raw-режиме. echo=1 — печатать символы, 0 — молча.
 * Возвращает длину, <0 — отмена (Ctrl+D на пустой строке). Байта 3
 * здесь не бывает: Ctrl+C перехватывает kbd.c (§14.9) — из него login
 * получает либо смерть по прерыванию (argv-форма из шелла), либо ничего
 * (gate-форма: init не прерывается). */
static int read_line(char *out, int max, int echo)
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
                if (echo)
                    write(1, "\b \b", 3);        /* «стирающая тройка» как в шелле */
            }
            continue;
        }
        if (uc == 4 && len == 0)                 /* Ctrl+D на пустой — выход */
            return -1;
        if (uc >= 32 && uc < 127 && len < max - 1) {
            out[len++] = (char)uc;
            if (echo)
                write(1, &c, 1);
        }
    }
}

int main(int argc, char **argv)
{
    char name[PW_NAME_MAX];
    char pass[64];
    char again[64];
    char rec[96];
    struct pw_entry e;
    int prompted = (argc < 2);         /* gate: имя спрашиваем, не берём    */
    int fresh = 0;                     /* система без обычных пользователей */
    int created = 0;                   /* эту учётку только что создали     */

    raw_tty();

    /* Сменить пользователя может только root. Наш login работает ровно
     * с теми привилегиями, с которыми его запустил: getuid() отдаёт
     * РЕАЛЬНЫЙ uid (§12.19), поэтому запущенный из su/rudo (они сами
     * прошли свою проверку пароля и rudoers) проходит, а чужой шелл —
     * нет: ядро (sys_setuid) отдаёт не-root'у только его собственный
     * uid. Раньше отказ приходился уже ПОСЛЕ верного пароля и с
     * невнятной причиной — «login: cannot set uid/gid» на пустом пароле
     * root. Теперь отказ приходит сразу и с ясной причиной. Гейт
     * при загрузке идёт от init'а, то есть от root, — его это не касается. */
    if (getuid() != 0) {
        fprintf(2, "login: only root can switch users\n");
        return 1;
    }

    if (prompted && no_regular_users()) {
        fresh = 1;
        printf("no user accounts yet: a new name creates an account\n");
    }

    for (;;) {
        /* 1. Имя. */
        if (!prompted) {
            if (strlen(argv[1]) >= sizeof(name)) {
                fprintf(2, "login: name too long\n");
                return 1;
            }
            strcpy(name, argv[1]);
        } else {
            printf("login: ");
            flush();
            if (read_line(name, sizeof(name), 1) <= 0) {
                fprintf(2, "\nLogin incorrect\n");
                continue;              /* gate крутится, пока не войдём     */
            }
        }

        if (pw_getpwnam(name, &e) != 0) {
            /* Нет записи: либо создать (свежая установка, имя ввели с
             * экрана), либо ровно одно «Login incorrect» на обе причины
             * — см. шапку. */
            if (fresh && prompted) {
                printf("creating user '%s'\n", name);
                printf("Password: ");
                flush();
                if (read_line(pass, sizeof(pass), 0) < 0) {
                    fprintf(2, "\nLogin incorrect\n");
                    continue;
                }
                printf("Confirm password: ");
                flush();
                if (read_line(again, sizeof(again), 0) < 0) {
                    fprintf(2, "\nLogin incorrect\n");
                    continue;
                }
                if (strcmp(pass, again) != 0) {
                    fprintf(2, "passwords don't match\n");
                    continue;
                }
                if (create_user(name, pass) != 0)
                    continue;   /* почему не вышло — напечатал userscontrol */
                if (pw_getpwnam(name, &e) != 0) {
                    fprintf(2, "login: new user disappeared\n");
                    return 1;
                }
                created = 1;           /* пароль только что подтверждён     */
            } else {
                fprintf(2, "Login incorrect\n");
                if (!prompted)
                    return 1;
                continue;
            }
        }

        if (!created) {
            /* 2. Пароль — без эха. */
            printf("Password: ");
            flush();
            if (read_line(pass, sizeof(pass), 0) < 0) {
                fprintf(2, "\nLogin incorrect\n");
                if (!prompted)
                    return 1;
                continue;
            }

            /* 3. Проверка. Нет записи в shadow = пароль не задан (пустой). */
            if (pw_shadow(e.name, rec, sizeof(rec)) != 0)
                rec[0] = '\0';

            if (!pw_check(rec, pass)) {
                fprintf(2, "Login incorrect\n");
                if (!prompted)
                    return 1;
                continue;
            }
        }

        /* 4. Привилегии. Порядок важен: gid меняется ДО uid, потому что
         *    после setuid(root→user) обратно уже нельзя (так же в Linux). */
        if (setgid(e.gid) < 0 || setuid(e.uid) < 0) {
            fprintf(2, "login: cannot set uid/gid\n");
            return 1;
        }

        /* 5. Каталог — только в argv-форме (смена юзера внутри сеанса);
         *    gate входит там, где стоял init. */
        if (!prompted && chdir(e.home) < 0) {
            fprintf(2, "login: %s: cannot chdir, using \\\n", e.home);
            chdir("\\");
        }

        /* 6. Стать шеллом: execve заменяет образ НАШЕГО процесса — дальше
         *    код выполняется только если execve не удался. */
        char *sh_argv[] = { e.shell, 0 };
        execve(e.shell, sh_argv);
        fprintf(2, "login: %s: cannot execute\n", e.shell);
        return 1;
    }
}
