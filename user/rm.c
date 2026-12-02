/* rm.c — удалить файлы (Этап 10).
 *
 * Основа — unlink(2): убрать РЕБЁНКА из родительского каталога и снять
 * ссылку на инод. Инод уничтожается только когда ссылок стало ноль —
 * «последний откроет — тому достанется», если файл был открыт (симуляция
 * POSIX-семантики удаления, см. inode_drop в kernel/fs/vfs.c).
 *
 * Каталоги rm НЕ удаляет (как в Linux без -r): на это есть rmdir, а
 * рекурсивный обход — отдельная и не тривиальная задача (TODO).
 */
#include "stdio.h"
#include "syscall.h"
#include "string.h"   /* strerror: текст ошибки вместо "error -2" */

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(2, "usage: rm FILE...\n");
        return 1;
    }

    int bad = 0;
    for (int i = 1; i < argc; i++) {
        int rc = unlink(argv[i]);
        if (rc < 0) {
            /* -EISDIR приходит, когда под именем каталог: rm честно
             * отказывается, вместо чтобы молча ломать дерево. */
            if (rc == -EISDIR)
                fprintf(2, "rm: %s: is a directory\n", argv[i]);
            else
                fprintf(2, "rm: %s: %s\n", argv[i], strerror(-rc));
            bad = 1;
        }
    }
    return bad;
}
