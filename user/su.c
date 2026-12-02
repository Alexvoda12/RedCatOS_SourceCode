/* su — переход в шелл другого пользователя (docs §12.19), как в Linux:
 *
 *   su [user]     перейти в шелл user (по умолчанию root)
 *   su --help     эта справка
 *
 * КТО ЧЕМ ПЛАТИТ (правила как в Linux, с одной оговоркой):
 *   · root зовёт su без пароля — он и так всем может;
 *   · вызывающий из /etc/rudoers, цель root — СВОЙ пароль: право дано
 *     rudoers'ом, а знание пароля root ему не нужно (так alex и «входит
 *     в root», как просили);
 *   · все остальные случаи — пароль ЦЕЛЕВОГО пользователя (классический
 *     su: `su bob` спрашивает пароль bob'а).
 *
 * МЕХАНИКА (§12.19): su лежит в образе setuid-бинарником (бит 04000 —
 * mkfs.py --suid), поэтому при exec ядро подменяет эффективный uid на
 * владельца (root), а ruid вызывающего сохраняет — getuid() его и
 * отдаёт. Дальше: проверили пароль → setgid/setuid на цель (ядро
 * пропускает, мы root) → execve шелла. Наш процесс ЗАМЕНЯЕТСЯ шеллом,
 * а sh держит нас своим ребёнком, поэтому `exit` из su-шелла возвращает
 * в исходную оболочку — как в настоящей Linux-системе.
 *
 * SIMPLIFIED (честно): нет '-' (login-режима с chdir в home и чистым
 * окружением), нет -c «выполнить команду», пароль спрашивается ровно
 * один раз (нет трёх попыток), без pam/учёта входов. Пароль читается
 * raw-режимом без эха — тот же приём, что в login.
 */
#include "stdio.h"
#include "string.h"
#include "syscall.h"                    /* getuid/setuid/execve/ioctl      */
#include "pwd.h"                        /* pw_getpwnam/pw_shadow/pw_check  */
#include "termios.h"                    /* TCGETS/TCSETS: сырой режим      */

/* Терминал в сырой режим (копия из login.c, SIMPLIFIED: общий слой
 * чтения строки userland-программы пока не вынесли): ICANON/ECHO
 * выключены, поэтому пароль не уходит на экран. Повторный вызов
 * безопасен — из шелла терминал уже raw. */
static void raw_tty(void)
{
    struct termios t;

    if (ioctl(0, TCGETS, &t) == 0) {
        t.c_lflag = 0;
        ioctl(0, TCSETS, &t);
    }
}

/* Прочитать пароль-строку в raw-режиме, БЕЗ эха. Возвращает длину,
 * <0 — отмена (Ctrl+D на пустой строке). Байта 3 здесь не бывает:
 * Ctrl+C перехватывает kbd.c (§14.9) — задача получит смерть по
 * прерыванию прямо в read. */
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
                write(1, "\b \b", 3);            /* «стирающая тройка» шелла */
            }
            continue;
        }
        if (uc == 4 && len == 0)                 /* Ctrl+D на пустой — выход */
            return -1;
        if (uc >= 32 && uc < 127 && len < max - 1)
            out[len++] = (char)uc;
    }
}

/* Спросить пароль у пользователя who и сверить с /etc/shadow.
 * 0 — верный, -1 — нет (причина уже напечатана). ОДНА попытка —
 * SIMPLIFIED против трёх у настоящего su. Приглашение на stderr:
 * как в Linux, и при stdout-редиректе оно останется на терминале. */
static int ask(const char *who)
{
    char pass[64], rec[64];

    raw_tty();
    fprintf(2, "su: password for %s: ", who);
    if (read_pass(pass, sizeof(pass)) < 0) {
        fprintf(2, "\n");
        return -1;
    }
    if (pw_shadow(who, rec, sizeof(rec)) != 0)
        rec[0] = '\0';                   /* записи нет = пароль не задан    */
    if (!pw_check(rec, pass)) {
        fprintf(2, "su: Authentication failure\n");
        return -1;
    }
    return 0;
}

static void usage(int fd)
{
    fprintf(fd, "Usage: su [user]\n"
                "Switch to the shell of another user (default: root).\n"
                "  root answers with no password; a user listed in\n"
                "  \\etc\\rudoers becomes root with their OWN password;\n"
                "  otherwise the TARGET user's password is asked (Linux).\n"
                "SIMPLIFIED: no '-' login mode, no -c, one attempt.\n");
}

int main(int argc, char **argv)
{
    if (argc == 2 && (!strcmp(argv[1], "--help") || !strcmp(argv[1], "-h"))) {
        usage(1);
        return 0;
    }
    if (argc > 2 || (argc == 2 && argv[1][0] == '-')) {
        usage(2);
        return 1;
    }

    const char *target = (argc == 2) ? argv[1] : "root";
    struct pw_entry e;

    if (pw_getpwnam(target, &e) != 0) {
        fprintf(2, "su: user %s does not exist\n", target);
        return 1;
    }

    if (getuid() != 0) {                 /* root — без пароля (как в Linux) */
        const char *me = getlogin();     /* это ruid: мы ещё НЕ сменили uid */

        if (e.uid == 0 && pw_rudoers(me)) {
            /* alex ∈ rudoers → root по СВОЕМУ паролю (§12.19). */
            if (ask(me) != 0)
                return 1;
        } else if (ask(e.name) != 0) {
            /* классика Linux: пароль ЦЕЛЕВОГО пользователя. */
            return 1;
        }
    }

    /* Привилегии. Порядок как в login: gid меняется ДО uid — после
     * setuid обратно уже нельзя (см. sys_setuid/sys_setgid). */
    if (setgid(e.gid) < 0 || setuid(e.uid) < 0) {
        fprintf(2, "su: cannot set uid/gid\n");
        return 1;
    }

    /* Стать шеллом: execve заменяет образ НАШЕГО процесса — дальше код
     * выполняется, только если execve не удался. */
    char *sh_argv[] = { e.shell, NULL };
    execve(e.shell, sh_argv);
    fprintf(2, "su: %s: cannot execute\n", e.shell);
    return 1;
}
