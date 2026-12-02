/* tail.c — последние строки файла (Этап 10).
 *
 * В отличие от head, tail не может «остановиться на середине»: чтобы
 * знать, какие строки последние, файл приходится прочитать ЦЕЛИКО.
 * А если он большой? Решение — не хранить всё, а держать в буфере только
 * нужный хвост: когда кольцо переполняется, отрезаем ПЕРВУЮ строку.
 * Данные по условию задачи уже пройдены мимо, а места не прибавляется —
 * память ограничена константой, а не размером файла.
 *
 * Финал — обратный отсчёт переводов строки от конца буфера: нашли n-й
 * с конца — начали печатать с его следующего символа.
 *
 * Опция -n N (по умолчанию 10), опция -c N — последние N БАЙТ. Опции
 * разбираются ЦИКЛОМ, а не «только первая»: раньше `tail -n 5 -c 100
 * file` молча пытался открыть файлы с именами «-c» и «5». Если даны
 * обе — работает -c.
 * SIMPLIFIED: -c ограничен буфером (8191 байт), lseek нет (его нет и в
 * ядре), поэтому файл читается ЦЕЛИКО в обоих режимах.
 */
#include "stdio.h"
#include "string.h"
#include "syscall.h"

#define TAIL_BUF 8192                    /* держим хвост не больше этого */

static char buf[TAIL_BUF];
static int len;
static long cbytes = -1;                 /* -c N: хранить последние N байт
                                          * (-1 — строковый режим -n)     */

/* Дописать к хвосту n байт; при переполнении срезать первую строку. */
static void push(const char *p, int n)
{
    while (n > 0) {
        int room = TAIL_BUF - 1 - len;
        if (room <= 0) {
            int i = 0;
            while (i < len && buf[i] != '\n')
                i++;
            if (i >= len) {
                len = 0;                 /* в буфере нет '\n': строка длиннее */
            } else {
                memmove(buf, buf + i + 1, len - (i + 1));
                len -= i + 1;
            }
            continue;                    /* пересчитали место — ещё раз      */
        }
        int take = n < room ? n : room;
        memcpy(buf + len, p, take);
        len += take;
        p += take;
        n -= take;
    }
}

/* Режим -c: в буфере держим ровно последние `cbytes` байт. Срезаем
 * НАЧАЛО — ровно то, что строковый push() делает с первой строкой, только
 * без оглядки на переводы строки: для «хвоста файла» они — не границы. */
static void push_bytes(const char *p, int n)
{
    if (cbytes <= 0)                    /* -c 0: хранить нечего, всё мимо   */
        return;
    while (n > 0) {
        int room = (int)cbytes - len;

        /* room <= 0 значит «буфер полон», то есть len >= 1 (см. проверку
         * выше) — срезать есть что, и отрицательной длины не будет. */
        if (room <= 0) {
            memmove(buf, buf + 1, (size_t)(len - 1));
            len--;
            continue;
        }
        int take = n < room ? n : room;
        memcpy(buf + len, p, (size_t)take);
        len += take;
        p += take;
        n -= take;
    }
}

/* Напечатать последние n строк (без подсчёта промежуточного вывода). */
static void tail_out(int n)
{
    int end = len;

    /* Хвостовой перевод строки завершает ПОСЛЕДНЮЮ строку, а не открывает
     * ещё одну пустую — поэтому его не трогаем при отсчёте. */
    if (end > 0 && buf[end - 1] == '\n')
        end--;

    int start = 0, seen = 0;
    for (int i = end - 1; i >= 0; i--) {
        if (buf[i] == '\n') {
            seen++;
            if (seen == n) {
                start = i + 1;           /* печатаем со следующего символа   */
                break;
            }
        }
    }
    if (len > start)
        write(1, buf + start, (size_t)(len - start));
}

static int tail_fd(int fd, int n)
{
    char chunk[512];
    int r;

    while ((r = read(fd, chunk, sizeof(chunk))) > 0) {
        if (cbytes >= 0)
            push_bytes(chunk, r);
        else
            push(chunk, r);
    }
    if (r < 0)
        return -1;

    /* -c: в буфере уже ровно хвост нужной длины (или весь файл, если он
     * меньше) — печатаем всё, что накопилось. Строки в нём никого не
     * касаются: `tail -c 4` отдаёт 4 байта, даже если внутри нет '\n'. */
    if (cbytes >= 0) {
        if (len > 0)
            write(1, buf, (size_t)len);
    } else {
        tail_out(n);
    }
    return 0;
}

static int tail_path(const char *path, int n)
{
    int fd = open(path, O_RDONLY, 0);
    if (fd < 0) {
        fprintf(2, "tail: cannot open '%s'\n", path);
        return 1;
    }
    int rc = tail_fd(fd, n);
    close(fd);
    if (rc < 0)
        fprintf(2, "tail: '%s': read error\n", path);
    return rc < 0 ? 1 : 0;
}

/* Числовой аргумент опции: -1 — в строке не только цифры (в том числе
 * пустая строка: «tail -n» без аргумента не должно значить «ноль»). */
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
            return -1;
    }
    return v;
}

int main(int argc, char **argv)
{
    int n = 10;
    int i = 1;

    /* Разбор опций — ЦИКЛОМ: иначе `tail -n 5 -c 100 file` молча читал бы
     * файлы «-c» и «5» и сыпало «cannot open» вместо работы. Неизвестное
     * слово с минусом останавливает цикл и уходит в файлы («-q» →
     * понятное «cannot open '-q'», а не тихое игнорирование). */
    while (i < argc && argv[i][0] == '-' && argv[i][1] != '\0' &&
           (strcmp(argv[i], "-n") == 0 || strcmp(argv[i], "-c") == 0)) {
        if (i + 1 >= argc) {             /* «tail -c» в конце — не файл!    */
            fprintf(2, "tail: option '%s' requires an argument\n", argv[i]);
            return 1;
        }
        long v = arg_num(argv[i + 1]);
        int is_c = argv[i][1] == 'c';

        if (v < 0) {
            fprintf(2, "tail: invalid %s '%s'\n",
                    is_c ? "byte count" : "line count", argv[i + 1]);
            return 1;
        }
        if (is_c) {
            /* Буфер фиксированный (шапка файла): больше — честно
             * отказываем, а не молча отдаём меньше. Байт «впритык» на
             * один больше нельзя: push_bytes держит ровно cbytes и
             * срезает по одному. */
            if (v >= TAIL_BUF) {
                fprintf(2, "tail: byte count too large (max %d)\n",
                        TAIL_BUF - 1);
                return 1;
            }
            cbytes = v;                  /* если даны обе — -c сильнее      */
        } else {
            n = (int)v;
        }
        i += 2;
    }

    if (i >= argc)
        return tail_fd(0, n) < 0 ? 1 : 0;

    int bad = 0;
    for (; i < argc; i++)
        bad |= tail_path(argv[i], n);
    return bad;
}
