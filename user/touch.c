/* touch.c — создать файл, а существующий «не тронуть» (Этап 10).
 *
 * Приём, на котором держится вся семантика touch: открыть на ЗАПИСЬ с
 * O_CREAT, но БЕЗ O_TRUNC — файл либо создаётся пустым (его size=0), либо
 * открывается как есть и остаётся прежним.
 *
 * SIMPLIFIED: время модификации SFS не хранит вообще (в inode нет полей
 * mtime/atime), поэтому «обновить штамп времени» мы физически не можем —
 * настоящий touch здесь выполняет ровно половину своей работы.
 */
#include "stdio.h"
#include "syscall.h"
#include "string.h"   /* strerror: текст ошибки вместо "error -2" */

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(2, "usage: touch FILE...\n");
        return 1;
    }

    int bad = 0;
    for (int i = 1; i < argc; i++) {
        /* O_WRONLY|O_CREAT: создать, если нет; без O_TRUNC — если есть,
         * содержимое сохраняется. Права 0644 — «владелец пишет, все читают». */
        int fd = open(argv[i], O_WRONLY | O_CREAT, 0644);
        if (fd < 0) {
            fprintf(2, "touch: %s: %s\n", argv[i], strerror(-fd));
            bad = 1;
            continue;
        }
        close(fd);
    }
    return bad;
}
