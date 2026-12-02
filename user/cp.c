/* cp.c — копировать файл (Этап 10; проверка каталога через fstat — Этап 11).
 *
 * Классическая «труба»: open(src) → цикл read/write → close(dst).
 * Оба fd независимы, буфер один (4 КиБ в .bss), поэтому память на размер
 * файла не растёт.
 *
 * Каталоги не копируем (рекурсии нет). Как это УЗНАВАТЬ, менялось:
 *   · Этап 10: getdents работает только у каталога и у обычного файла
 *     возвращает -ENOTDIR — «открыл и посмотрел, не упал ли». Рабочий
 *     приём, но косвенный: нужен открытый fd и превращение ошибки в ответ;
 *   · Этап 11: stat(2) появился — и здесь он взят в форме fstat(fd), а не
 *     stat(path). Разница не косметическая: stat(path) спрашивает про
 *     путь ПЕРЕД открытием, и пока мы переключаемся между вызовами, файл
 *     могут переименовать или подменить (классическая гонка stat/open);
 *     fstat по уже открытому fd отвечает про то, что у нас реально в руках.
 *     Так же поступают настоящие coreutils.
 * Ошибка формата при этом не изменилась: `cp: DIR: is a directory`
 * говорит Linux, и утилиты на неё полагаются.
 *
 * SIMPLIFIED: не копируем права (mode берётся константой 0644), нет -r,
 * нет -p, не сохраняем содержимое каталога.
 */
#include "stdio.h"
#include "string.h"
#include "syscall.h"
#include "stat.h"

static char buf[4096];                   /* общий буфер копирования */

static int copy_file(const char *src, const char *dst)
{
    int in = open(src, O_RDONLY, 0);
    if (in < 0) {
        fprintf(2, "cp: %s: %s\n", src, strerror(-in));
        return 1;
    }

    struct stat st;
    int rc = fstat(in, &st);             /* про ОТКРЫТЫЙ файл, а не путь   */
    if (rc != 0) {
        fprintf(2, "cp: %s: %s\n", src, strerror(-rc));
        close(in);
        return 1;
    }
    if (S_ISDIR(st.st_mode)) {
        fprintf(2, "cp: %s: is a directory (recursive copy not implemented)\n",
                src);
        close(in);
        return 1;
    }

    /* O_TRUNC обязателен: без него копия в существующий файл склеилась бы
     * с его хвостом (Linux там молча обрезает). */
    int out = open(dst, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (out < 0) {
        fprintf(2, "cp: %s: %s\n", dst, strerror(-out));
        close(in);
        return 1;
    }

    int n, bad = 0;
    while ((n = read(in, buf, sizeof(buf))) > 0) {
        if (write(out, buf, (size_t)n) != n) {
            fprintf(2, "cp: %s: write error\n", dst);
            bad = 1;
            break;
        }
    }
    if (n < 0) {
        fprintf(2, "cp: %s: %s\n", src, strerror(-n));
        bad = 1;
    }

    close(in);
    close(out);
    return bad;
}

int main(int argc, char **argv)
{
    if (argc < 3) {
        fprintf(2, "usage: cp SOURCE DEST\n");
        return 1;
    }
    return copy_file(argv[1], argv[2]);
}
