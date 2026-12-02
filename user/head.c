/* head.c — первые строки файла (Этап 10).
 *
 * Главное свойство: head ОСТАНАВЛИВАЕТСЯ, как только набралось N строк, и
 * дальше файл не читает. Поэтому считать надо по кускам, а не по байтам:
 * читаем 4 КиБ, ищем переводы строки и выводим ровно тот кусок буфера, на
 * котором закончились нужные строки (лимит в буфере тоже обрезаем).
 *
 * Опция -n N (по умолчанию 10). Поиск по куску сразу вычисляет и позицию,
 * после которой читать бессмысленно — ни одного лишнего syscall'а.
 *
 * Опция -c N — первые N БАЙТ, а не строк. Она обязательна для файлов без
 * '\n' вообще: `head -c 4 /dev/zero | wc -c` должен вернуть 4, а в
 * строковом режиме head ждал бы перевод строки вечно (проверено на себе:
 * `head -c 1000 /dev/zero` без -c прочитал бесконечный нулевой файл до
 * самого конца свободного места на диске). Опции разбираются ЦИКЛОМ, а
 * не «только первая»: раньше `head -n 5 -c 100 file` молча пытался
 * открыть файлы с именами «-c» и «5». Если даны обе — работает -c.
 *
 * SIMPLIFIED: нет -q/-v; файлы без '\n' в конце дописываются как есть.
 */
#include "stdio.h"
#include "stdlib.h"
#include "string.h"
#include "syscall.h"

static char buf[4096];

/* Вывести первые n байт из fd (опция -c). 0 — ок.
 *
 * Читаем порциями НЕ больше запрошенного: иначе `head -c 4` прочитал бы
 * 4 КиБ и молча выбросил остаток — для обычного файла это лишь лишний
 * syscall, а для бесконечного (/dev/zero) — уже невосстановимая ошибка:
 * прочитанное вывалится на экран, а «вернуть» его нельзя. */
static int head_bytes_fd(int fd, long n)
{
    while (n > 0) {
        int want = n > (long)sizeof(buf) ? (int)sizeof(buf) : (int)n;
        int r = read(fd, buf, (size_t)want);

        if (r <= 0)
            return r < 0 ? -1 : 0;
        if (write(1, buf, (size_t)r) != r)
            return -1;
        n -= r;
    }
    return 0;
}

/* Вывести первые n строк из fd. 0 — ок. */
static int head_fd(int fd, int n)
{
    int left = n;                        /* сколько переводов строки ещё ждём */
    int r = 0;                           /* при n==0 цикл не крутится        */

    while (left > 0 && (r = read(fd, buf, sizeof(buf))) > 0) {
        int out = 0;
        while (out < r && left > 0) {
            out++;
            if (buf[out - 1] == '\n')
                left--;                  /* досчитали очередную строку      */
        }
        if (write(1, buf, (size_t)out) != out)
            return -1;
    }
    return r < 0 ? -1 : 0;
}

/* lines >= 0 — строки (-n), bytes >= 0 — байты (-c); байты сильнее. */
static int head_path(const char *path, int lines, long bytes)
{
    int fd = open(path, O_RDONLY, 0);
    if (fd < 0) {
        fprintf(2, "head: cannot open '%s'\n", path);
        return 1;
    }
    int rc = bytes >= 0 ? head_bytes_fd(fd, bytes) : head_fd(fd, lines);
    close(fd);
    if (rc < 0)
        fprintf(2, "head: '%s': read error\n", path);
    return rc < 0 ? 1 : 0;
}

/* Числовой аргумент опции: -1 — в строке не только цифры (в том числе
 * пустая строка: «head -n» без аргумента не должен значить «ноль»). */
static long arg_num(const char *s)
{
    long v = 0;

    if (*s == '\0')
        return -1;
    for (; *s; s++) {
        if (*s < '0' || *s > '9')
            return -1;
        v = v * 10 + (*s - '0');
        if (v > 1000000000L)
            return -1;                   /* и без того громадно             */
    }
    return v;
}

int main(int argc, char **argv)
{
    int n = 10;                          /* -n: число строк                 */
    long bytes = -1;                     /* -c: число байт (>=0 включает)  */
    int i = 1;

    /* Разбор опций — ЦИКЛОМ, а не «если первое слово -n». Иначе
     * `head -n 5 -c 100 file` молча читал бы файлы «-c» и «5» и сыпал
     * «cannot open» вместо того, чтобы выполнить команду. Неизвестное
     * слово с минусом останавливает цикл и уходит в файлы — так «-q»
     * даёт понятное «cannot open '-q'», а не тихое игнорирование. */
    while (i < argc && argv[i][0] == '-' && argv[i][1] != '\0' &&
           (strcmp(argv[i], "-n") == 0 || strcmp(argv[i], "-c") == 0)) {
        if (i + 1 >= argc) {             /* «head -n» в конце — не файл!    */
            fprintf(2, "head: option '%s' requires an argument\n", argv[i]);
            return 1;
        }
        long v = arg_num(argv[i + 1]);

        if (v < 0) {
            fprintf(2, "head: invalid %s '%s'\n",
                    argv[i][1] == 'c' ? "byte count" : "line count",
                    argv[i + 1]);
            return 1;
        }
        if (argv[i][1] == 'c')
            bytes = v;                   /* если даны обе — -c сильнее     */
        else
            n = (int)v;
        i += 2;
    }

    if (i >= argc)
        return (bytes >= 0 ? head_bytes_fd(0, bytes) : head_fd(0, n)) < 0
               ? 1 : 0;

    int bad = 0;
    for (; i < argc; i++)
        bad |= head_path(argv[i], n, bytes);
    return bad;
}
