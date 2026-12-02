/* shutdown.c — выключение и перезагрузка RedCatOS.
 *
 *   shutdown                 выключить питание (наш исходный вариант)
 *   shutdown now             то же, время указано явно
 *   shutdown -h now          выключить (ACPI S5); -h — как в sysvinit
 *   shutdown -P now          то же, только systemd-сленг (--poweroff)
 *   shutdown -H now          остановить ОС, питание остаётся включённым
 *   shutdown -r now          перезагрузить
 *   shutdown -b              legacy-синоним: остановить ОС, машина жива
 *   shutdown +5              то же через 5 минут — спим в userspace
 *   shutdown -k now          НЕ выключать: только напечатать (dry-run)
 *   shutdown --help/--version
 *
 * Разбор повторяет настоящий (sysvinit/util-linux): опции и время можно
 * писать в любом порядке, из «действий» побеждает последнее, а время —
 * слово `now` либо `+минуты`. Ради честности оставлены два отказа, и
 * оба объяснены в тексте ошибки, а не спрятаны:
 *
 *   · `hh:mm` отвергается: стенных часов у нас нет — RTC не читаем,
 *     поэтому «через 5 минут» мы посчитать можем, а «в 23:40» — нет
 *     (SIMPLIFIED);
 *   · `-c` (отмена) невозможна: сигналов у нас нет, а спящий процесс
 *     другой команды разбудить нечем. Лучше честный отказ, чем вид,
 *     что отменили.
 *
 * Проверка uid (root) — в ЯДРЕ, в sys_reboot: утилита здесь ничего не
 * решает и решать не может. Удачный вызов не возвращается никогда.
 */
#include "stdio.h"
#include "string.h"
#include "stdlib.h"     /* sleep() — для отложенного выключения          */
#include "syscall.h"    /* poweroff()/halt()/restart()                   */
#include "version.h"    /* REDCATOS_VERSION — для --version              */

enum action { ACT_POWEROFF, ACT_HALT, ACT_REBOOT };

/* Имена действий: их же печатает настоящий shutdown в своих сообщениях. */
static const char *const what[] = { "poweroff", "halt", "reboot" };

static void usage(void)
{
    printf("Usage: shutdown [OPTIONS] [TIME]\n"
           "Bring the RedCatOS system down.\n"
           "\n"
           "  -h, -P, --poweroff  power off the machine (default)\n"
           "  -H, -b              halt the system, leave the power on\n"
           "  -r, --reboot        reboot the machine\n"
           "  -k                  print the message, but do nothing\n"
           "  -c, --cancel        cancel a pending shutdown\n"
           "                      (not supported: no signals in RedCatOS)\n"
           "      --help          display this help and exit\n"
           "      --version       output version information and exit\n"
           "\n"
           "TIME is 'now' (default) or +MINUTES.\n"
           "The 'hh:mm' form needs a wall clock, which we do not read.\n");
}

static void show_version(void)
{
    printf("shutdown (RedCatOS) " REDCATOS_VERSION "\n"
           "RedCatOS is an educational operating system; this utility\n"
           "follows the sysvinit/util-linux command line (docs, 12.13).\n");
}

/* Отмена: честный отказ вместо тихой бездейственности. */
static int refuse_cancel(void)
{
    fprintf(2, "shutdown: -c is not supported\n"
               "          there are no signals in RedCatOS, so a pending\n"
               "          shutdown cannot be interrupted (SIMPLIFIED)\n");
    return 1;
}

/* 'now' | '+минуты'. Возврат -1 — формат не поддерживается. */
static int parse_time(const char *s, unsigned *minutes)
{
    if (!strcmp(s, "now")) {
        *minutes = 0;
        return 0;
    }
    if (s[0] == '+') {
        unsigned v = 0;
        const char *p = s + 1;

        if (!*p)
            return -1;                  /* «+» без цифр                   */
        for (; *p; p++) {
            if (*p < '0' || *p > '9')
                return -1;
            v = v * 10 + (unsigned)(*p - '0');
            if (v > 24 * 60)            /* больше суток — почти наверняка  */
                return -1;              /* опечатка, а не план             */
        }
        *minutes = v;
        return 0;
    }
    return -1;
}

int main(int argc, char **argv)
{
    enum action act = ACT_POWEROFF;
    const char *time_arg = NULL;
    unsigned minutes = 0;
    int dry = 0;
    int rc;

    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];

        if (!strcmp(a, "--help"))       { usage(); return 0; }
        if (!strcmp(a, "--version"))    { show_version(); return 0; }
        if (!strcmp(a, "--reboot"))     { act = ACT_REBOOT;   continue; }
        if (!strcmp(a, "--poweroff"))   { act = ACT_POWEROFF; continue; }
        if (!strcmp(a, "--halt"))       { act = ACT_HALT;     continue; }
        if (!strcmp(a, "--cancel") || !strcmp(a, "-c"))
            return refuse_cancel();

        if (a[0] == '-' && a[1]) {
            /* Короткие опции могут идти кучей (-rh): из «действий»
             * побеждает последнее, как и в настоящем getopt. */
            int ok = 1;

            for (const char *p = a + 1; *p; p++) {
                switch (*p) {
                case 'r':                act = ACT_REBOOT;   break;
                case 'h': case 'p':
                case 'P':                act = ACT_POWEROFF; break;
                case 'H': case 'b':      act = ACT_HALT;     break;
                case 'k':                dry = 1;            break;
                case 'c':                return refuse_cancel();
                default:                 ok = 0;             break;
                }
                if (!ok)
                    break;
            }
            if (!ok) {
                fprintf(2, "shutdown: invalid option '%s'\n", a);
                fprintf(2, "Try 'shutdown --help' for more information.\n");
                return 1;
            }
            continue;
        }

        if (time_arg) {
            fprintf(2, "shutdown: unexpected argument '%s'\n", a);
            fprintf(2, "Try 'shutdown --help' for more information.\n");
            return 1;
        }
        time_arg = a;
    }

    if (time_arg && parse_time(time_arg, &minutes) < 0) {
        fprintf(2, "shutdown: invalid time argument '%s'\n", time_arg);
        fprintf(2, "          TIME must be 'now' or +MINUTES\n");
        return 1;
    }

    if (dry) {
        /* -k: до выключения не доходим вообще — сон на 5 минут перед
         * «только напечатать» был бы издевательством над пользователем. */
        if (minutes)
            printf("shutdown: (-k) the system would go down for %s "
                   "in %u minute(s)\n", what[act], minutes);
        else
            printf("shutdown: (-k) the system would go down for %s\n",
                   what[act]);
        return 0;
    }

    if (minutes) {
        printf("shutdown: the system is going down for %s in %u minute(s)\n",
               what[act], minutes);
        sleep(minutes * 60);            /* nanosleep(2), планер не занят   */
    }

    printf("shutdown: the system is going down for %s NOW!\n", what[act]);

    switch (act) {
    case ACT_POWEROFF: rc = poweroff(); break;
    case ACT_HALT:     rc = halt();     break;
    default:           rc = restart();  break;
    }

    /* Дошли сюда — значит, ядро отклонило (привилегия или мусор). */
    fprintf(2, "shutdown: failed (%d): %s\n", rc, strerror(-rc));
    return rc < 0 ? -rc : 1;
}
