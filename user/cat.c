/* cat.c — вывести файлы в stdout (Этап 8).
 *
 * Цепочка, ради которой всё затевалось: open → read (в цикле, по 4 КиБ)
 * → close. Ошибки уходят в fd 2 (stderr) — так их видно отдельно от
 * содержимого файлов, когда появятся редиректы (Этап 9).
 *
 * SIMPLIFIED: без опций (-n, -v); без аргументов читает stdin. stdin
 * бывает двух видов: от TTY он канонический (целые строки), из пайпа —
 * «байтовый поток»: tty/pipe отдают ровно то, что есть, и один write()
 * в stdout уходит куском (см. атомарность строки в libc/stdio.c).
 */
#include "stdio.h"
#include "string.h"
#include "syscall.h"

static char buf[4096];                  /* один общий буфер: .bss, не стек */

static int cat_fd(int fd)
{
    int n;
    while ((n = read(fd, buf, sizeof(buf))) > 0) {
        if (write(1, buf, (size_t)n) < 0) {
            fprintf(2, "cat: write error\n");
            return -1;
        }
    }
    return n;                           /* < 0 — ошибка чтения */
}

static int cat_path(const char *path)
{
    int fd = open(path, O_RDONLY, 0);
    if (fd < 0) {
        /* Отрицательный код из ядра = Linux errno (open вернул -ENOENT и т.п.) */
        fprintf(2, "cat: %s: %s\n", path, strerror(-fd));
        return 1;
    }
    int rc = cat_fd(fd);
    if (rc < 0)
        fprintf(2, "cat: %s: %s\n", path, strerror(-rc));
    close(fd);
    return rc < 0 ? 1 : 0;
}

int main(int argc, char **argv)
{
    if (argc < 2)
        return cat_fd(0) < 0 ? 1 : 0;   /* без файлов — из stdin */

    int bad = 0;
    for (int i = 1; i < argc; i++)      /* cat a b → оба файла подряд */
        bad |= cat_path(argv[i]);
    return bad;
}
