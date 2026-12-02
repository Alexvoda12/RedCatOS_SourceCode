/* mkdir.c — создать каталоги (Этап 10).
 *
 * mkdir(2) принимает список путей, как все настоящие утилиты: mkdir a b c
 * Создание каталога — это НОВАЯ запись в родительском каталоге + свежий
 * инод, нулевого размера (см. vfs_mkdir в kernel/fs/vfs.c).
 *
 * SIMPLIFIED: у нас нет umask, поэтому запрашиваем 0755 сразу (Linux
 * берёт 0777 & ~umask); права никем не проверяются (см. §12.5).
 */
#include "stdio.h"
#include "string.h"   /* strerror: причину отказа, а не безликий «cannot»  */
#include "syscall.h"

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(2, "usage: mkdir DIR...\n");
        return 1;
    }

    int bad = 0;
    for (int i = 1; i < argc; i++) {
        int rc = mkdir(argv[i], 0755);
        if (rc < 0) {
            /* Так же, как cat/ls/rm: «Read-only file system» на CD или
             * «File exists» вместо безликих слов об отказе. */
            fprintf(2, "mkdir: %s: %s\n", argv[i], strerror(-rc));
            bad = 1;
        }
    }
    return bad;
}
