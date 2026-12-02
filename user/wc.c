/* wc.c — посчитать строки, слова и байты (Этап 10).
 *
 * Считаем ПОТОКОВО: один проход по кускам по 4 КиБ, три счётчика. Отсюда
 * и приём «inword»: словом считается любой непробельный символ, за которым
 * шла пробельная зона — так граница слова ловится одним флагом, без
 * хранения предыдущего символа.
 *
 * Опции как у настоящего wc: -l -w -c, их можно склеивать (-wc).
 * Если не указана ни одна — печатаются все три колонки.
 *
 * SIMPLIFIED: нет «total» при нескольких файлах, нет выравнивания в
 * колонку (настоящий wc подгоняет под самый широкий счётчик).
 */
#include "stdio.h"
#include "string.h"
#include "syscall.h"

struct counts {
    unsigned lines, words, bytes;
};

static char buf[4096];

static void count_fd(int fd, struct counts *c)
{
    int inword = 0;
    int n;

    while ((n = read(fd, buf, sizeof(buf))) > 0) {
        for (int i = 0; i < n; i++) {
            char ch = buf[i];
            c->bytes++;

            if (ch == '\n')
                c->lines++;

            if (ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r') {
                inword = 0;              /* зона пробелов — флаг опускаем  */
            } else if (!inword) {
                inword = 1;
                c->words++;              /* первый символ нового слова      */
            }
        }
    }
}

static void emit(unsigned v)             /* печать одной выбранной колонки */
{
    printf("%u", v);
}

int main(int argc, char **argv)
{
    int want_l = 0, want_w = 0, want_c = 0;
    int i = 1;

    /* Разбор опций: первый аргумент со '-', дальше могут идти файлы.
     * -wc — это то же самое, что -w -c (стандартный приём getopt). */
    for (; i < argc && argv[i][0] == '-' && argv[i][1]; i++) {
        for (const char *o = argv[i] + 1; *o; o++) {
            switch (*o) {
            case 'l': want_l = 1; break;
            case 'w': want_w = 1; break;
            case 'c': want_c = 1; break;
            default:
                fprintf(2, "wc: invalid option -- '%c'\n", *o);
                return 1;
            }
        }
    }
    if (!want_l && !want_w && !want_c)
        want_l = want_w = want_c = 1;   /* без опций — все три             */

    int bad = 0;
    if (i >= argc) {                    /* файлов нет — читаем stdin       */
        struct counts c = {0, 0, 0};
        count_fd(0, &c);
        if (want_l) { emit(c.lines); }
        if (want_w) { if (want_l) printf(" "); emit(c.words); }
        if (want_c) { if (want_l || want_w) printf(" "); emit(c.bytes); }
        printf("\n");
        return 0;
    }

    for (; i < argc; i++) {
        int fd = open(argv[i], O_RDONLY, 0);
        if (fd < 0) {
            fprintf(2, "wc: %s: cannot open\n", argv[i]);
            bad = 1;
            continue;
        }
        struct counts c = {0, 0, 0};
        count_fd(fd, &c);
        close(fd);

        if (want_l) emit(c.lines);
        if (want_w) { if (want_l) printf(" "); emit(c.words); }
        if (want_c) { if (want_l || want_w) printf(" "); emit(c.bytes); }
        printf(" %s\n", argv[i]);
    }
    return bad;
}
