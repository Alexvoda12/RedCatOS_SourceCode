/* rmdir.c — удалить ПУСТОЙ каталог (Этап 10).
 *
 * Отличие от rm принципиальное (как в Linux): rmdir снимает только
 * саму запись и только если внутри не осталось детей — иначе ошибка
 * ENOTEMPTY. «Удалить вместе с содержимым» — это rm -r, которого у нас
 * пока нет: он требует рекурсивного обхода (TODO).
 */
#include "stdio.h"
#include "syscall.h"

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(2, "usage: rmdir DIR...\n");
        return 1;
    }

    int bad = 0;
    for (int i = 1; i < argc; i++) {
        if (rmdir(argv[i]) < 0) {
            fprintf(2, "rmdir: %s: failed to remove\n", argv[i]);
            bad = 1;
        }
    }
    return bad;
}
