/* power_cmd.h — общая начинка /bin/reboot, /bin/poweroff и /bin/halt.
 *
 * В Linux эти три имени — симлинки на одну программу (systemd или
 * sysvinit/shutdown), и копировать один и тот же код трижды было бы ровно
 * тем дублированием, от которого этот проект старается уходить. Своих
 * симлинков у нас нет (SFS умеет только обычные файлы), поэтому «одна
 * программа, три имени» сделана иначе: разбор опций, справка и вызов
 * reboot(2) лежат здесь, а в каждом .c остаются имя и нужная команда.
 *
 *   reboot   [-f] [--help] [--version]   перезагрузить машину
 *   poweroff [-f] [...]                  выключить питание (ACPI S5)
 *   halt     [-f] [...]                  остановить ОС, питание остаётся
 *
 * -f/--force принимаем и игнорируем: в Linux он отключает проверки
 * процессов и ФС перед выключением, а у нас проверять нечего — мы и так
 * идём «жёстким» путём. Принимать опцию всё равно надо: скрипты, написанные
 * для настоящей системы, не должны падать у нас с «invalid option».
 *
 * Важно: вся проверка привилегий живёт в ЯДРЕ (sys_reboot, uid == 0) —
 * утилита здесь ничего не решает и не может решить (§12.11).
 */
#ifndef REDCATOS_POWER_CMD_H
#define REDCATOS_POWER_CMD_H

#include "stdio.h"
#include "string.h"
#include "syscall.h"
#include "version.h"      /* REDCATOS_VERSION — для --version            */

/* Что просим ядро сделать. Значения совпадают с LINUX_REBOOT_CMD_* из
 * reboot(2), но обёртки libc (poweroff/halt/restart) их прячут за собой. */
enum power_action { POWEROFF, HALT, RESTART };

static void pc_usage(const char *name)
{
    printf("Usage: %s [-f] [OPTION]...\n"
           "\n"
           "%s: bring the RedCatOS machine down.\n"
           "\n"
           "  -f, --force   do not check for running processes\n"
           "                (accepted for compatibility; we never check)\n"
           "      --help    display this help and exit\n"
           "      --version output version information and exit\n"
           "\n"
           "The check for privileges (root) is done by the kernel, not here.\n",
           name, name);
}

static void pc_version(const char *name)
{
    printf("%s (RedCatOS) " REDCATOS_VERSION "\n"
           "RedCatOS is an educational operating system; this utility\n"
           "follows the util-linux/sysvinit command line (docs, 12.13).\n",
           name);
}

/* Разбор аргументов + вызов reboot(2). Возврат — код выхода процесса:
 * 0 только если мы НЕ дошли до выключения (справка/версия). */
static int power_main(int argc, char **argv, const char *name,
                      enum power_action action)
{
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];

        if (!strcmp(a, "--help")) {
            pc_usage(name);
            return 0;
        }
        if (!strcmp(a, "--version")) {
            pc_version(name);
            return 0;
        }
        if (!strcmp(a, "-f") || !strcmp(a, "--force"))
            continue;                   /* см. комментарий в шапке        */
        if (a[0] == '-' && a[1]) {
            fprintf(2, "%s: invalid option '%s'\n", name, a);
            fprintf(2, "Try '%s --help' for more information.\n", name);
            return 2;                   /* код 2 — как в GNU на ошибку опции */
        }
        /* Слово без опций (например `reboot now`) игнорируем: getopt тоже
         * останавливается на первом не-параметре и молчит. */
    }

    int rc;

    switch (action) {
    case POWEROFF: rc = poweroff(); break;
    case HALT:     rc = halt();     break;
    default:       rc = restart();  break;
    }

    /* Сюда доходим ТОЛЬКО при ошибке: после удачного reboot(2) ядро уже
     * остановило машину, и возврата нет. Обычно это EPERM — «запустил не
     * от root»; текст берём у strerror, а не выдумываем свой. */
    fprintf(2, "%s: %s\n", name, rc < 0 ? strerror(-rc) : "failed");
    return 1;
}

#endif /* REDCATOS_POWER_CMD_H */
