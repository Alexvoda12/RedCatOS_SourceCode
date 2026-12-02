/* echo.c — печатать аргументы в stdout. Это наше /bin/echo, и сделан он
 * по образцу GNU coreutils (src/echo.c), потому что «echo как в Linux» —
 * это вовсе не «пробелы и перевод строки», а четыре опции и таблица
 * обратных слэшей, на которые рассчитывают чужие скрипты:
 *
 *   echo hello world      обычный вывод: через пробел + '\n' в конце
 *   echo -n hi            без хвостового перевода строки
 *   echo -e 'a\tb'        разобрать \t \n \x41 \u0416 ...
 *   echo -E 'a\tb'        выключить разбор (по умолчанию он и выключен)
 *   echo -ne 'a\tb'       опции можно слитно, как в getopt: -n -e
 *   echo --help           справка    (и --version — версия)
 *
 * Разбор опций повторяет coreutils дословно — это важно, потому что
 * расхождения здесь ломают именно чужие строки, а не наши:
 *
 *   · `--help` и `--version` работают, только когда это ЕДИНСТВЕННЫЙ
 *     аргумент: `echo --help me` печатает «--help me»;
 *   · дальше смотрим на слова, начинающиеся с '-': если ВСЕ буквы слова
 *     — это n/e/E, слово становится опцией; иначе оно (и всё, что за ним)
 *     печатается как текст. Поэтому `echo -q x` даёт «-q x», а не ошибку;
 *   · одиночный "-" — тоже текст;
 *   · опции разбираются только ВПЕРЕДИ аргументов: `echo a -n` даёт
 *     «a -n» — «-n» здесь уже строка, а не опция.
 *
 * Таблица escape'ов: \\ \a \b \c \e \f \n \r \t \v, \0NNN и \NNN (до
 * трёх восьмеричных цифр, \xHH (одна-две шестнадцатеричные). Поверх
 * coreutils добавлены \uHHHH и \UHHHHHHHH — их умеет встроенный echo в
 * bash; получившиеся байты UTF-8 наша консоль рисует сама (§12.12).
 *
 * SIMPLIFIED: POSIXLY_CORRECT не читается (переменных окружения у нас
 * нет), \u/\U вне диапазона Unicode и суррогаты выводятся литералом,
 * а \c просто обрывает вывод — без записи об ошибке.
 */
#include "stdio.h"
#include "string.h"
#include "version.h"      /* REDCATOS_VERSION — для --version          */

/* --- мелочь, без которой не разобрать escape ------------------------------ */

/* Шестнадцатеричная цифра → значение, -1 если это не цифра. */
static int hexv(int c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

/* Код Unicode → байты UTF-8. Наша консоль декодирует поток байт-в-байт
 * (§12.12), поэтому `\u0416` на экране становится настоящей «Ж». */
static void put_utf8(unsigned long cp)
{
    if (cp < 0x80) {
        putchar((int)cp);
    } else if (cp < 0x800) {
        putchar(0xC0 | (int)(cp >> 6));
        putchar(0x80 | (int)(cp & 0x3F));
    } else if (cp < 0x10000) {
        putchar(0xE0 | (int)(cp >> 12));
        putchar(0x80 | (int)((cp >> 6) & 0x3F));
        putchar(0x80 | (int)(cp & 0x3F));
    } else {
        putchar(0xF0 | (int)(cp >> 18));
        putchar(0x80 | (int)((cp >> 12) & 0x3F));
        putchar(0x80 | (int)((cp >> 6) & 0x3F));
        putchar(0x80 | (int)(cp & 0x3F));
    }
}

/* --- вывод ---------------------------------------------------------------- */

/* Печатает строку s. do_esc = 1 — разбирать обратные слэши (режим -e).
 * Возвращает 1, если встретился \c: дальше не печатать НИЧЕГО, включая
 * хвостовой перевод строки (так делает и GNU). */
static int print_string(const char *s, int do_esc)
{
    const char *p = s;

    while (*p) {
        /* Не escape, или слэш стоит последним символом — литерал. */
        if (!do_esc || *p != '\\' || !p[1]) {
            putchar((unsigned char)*p++);
            continue;
        }

        const char *q = p + 1;        /* первый символ последовательности */

        switch (*q) {
        case 'a': putchar('\a'); q++; break;
        case 'b': putchar('\b'); q++; break;
        case 'c': return 1;           /* \c — вывод обрывается здесь       */
        case 'e': putchar('\033'); q++; break;
        case 'f': putchar('\f');  q++; break;
        case 'n': putchar('\n');  q++; break;
        case 'r': putchar('\r');  q++; break;
        case 't': putchar('\t');  q++; break;
        case 'v': putchar('\v');  q++; break;
        case '\\': putchar('\\'); q++; break;

        case '0': case '1': case '2': case '3':
        case '4': case '5': case '6': case '7': {
            /* \0NNN (POSIX/bash) и \NNN (coreutils): до трёх восьмеричных
             * цифр. Ведущий '0' — только разделитель, в число он НЕ входит,
             * поэтому \0123 = 0123(8) = 83 = 'S', \08 = NUL, а хвост «8»
             * печатается обычным символом — ровно как в GNU. */
            unsigned val = 0;

            if (*q == '0')
                q++;
            for (int n = 0; n < 3 && *q >= '0' && *q <= '7'; n++) {
                val = val * 8 + (unsigned)(*q - '0');
                q++;
            }
            putchar((int)(val & 0xFF));    /* SIMPLIFIED: 511 → 255        */
            break;
        }

        case 'x': {
            q++;                           /* теперь — за 'x'              */
            int d = hexv(*q);
            if (d < 0) {                   /* \x без цифр — «\x» как есть  */
                putchar('\\');
                putchar('x');
                break;
            }
            unsigned val = (unsigned)d;
            q++;
            int d2 = hexv(*q);             /* вторая цифра необязательна   */
            if (d2 >= 0) {
                val = val * 16 + (unsigned)d2;
                q++;
            }
            putchar((int)(val & 0xFF));
            break;
        }

        case 'u': case 'U': {
            /* Unicode из bash: 4 или 8 шестнадцатеричных цифр. */
            const char *lit = q;           /* куда вернуться, если не вышло */
            int max = (*q == 'u') ? 4 : 8;
            unsigned long cp = 0;
            int n = 0;

            q++;
            for (; n < max; n++) {
                int d = hexv(*q);
                if (d < 0)
                    break;
                cp = cp * 16 + (unsigned long)d;
                q++;
            }
            if (!n || cp > 0x10FFFFUL || (cp >= 0xD800UL && cp <= 0xDFFFUL)) {
                /* Нет цифр, вне диапазона Unicode или суррогат: печатаем
                 * последовательность как есть — молча выдать мусор хуже. */
                putchar('\\');
                putchar((unsigned char)*lit);
                q = lit + 1;
                break;
            }
            put_utf8(cp);
            break;
        }

        default:                           /* неизвестная — литерал, как GNU */
            putchar('\\');
            putchar((unsigned char)*q);
            q++;
            break;
        }
        p = q;
    }
    return 0;
}

/* --- справка и версия ----------------------------------------------------- */

static void usage(void)
{
    printf("Usage: echo [SHORT-OPTION]... [STRING]...\n"
           "  or:  echo LONG-OPTION\n"
           "\n"
           "Echo the STRING(s) to standard output.\n"
           "\n"
           "  -n     do not output the trailing newline\n"
           "  -e     enable interpretation of backslash escapes\n"
           "  -E     disable interpretation of backslash escapes (default)\n"
           "      --help     display this help and exit\n"
           "      --version  output version information and exit\n"
           "\n"
           "If -e is in effect, the following sequences are recognized:\n"
           "\n"
           "  \\\\      backslash\n"
           "  \\a      alert (bell)\n"
           "  \\b      backspace\n"
           "  \\c      produce no further output\n"
           "  \\e      escape\n"
           "  \\f      form feed\n"
           "  \\n      new line\n"
           "  \\r      carriage return\n"
           "  \\t      horizontal tab\n"
           "  \\v      vertical tab\n"
           "  \\0NNN   byte with octal value NNN (1 to 3 digits)\n"
           "  \\xHH    byte with hexadecimal value HH (1 to 2 digits)\n"
           "  \\uHHHH  Unicode character with value HHHH (1 to 4 digits)\n"
           "  \\UHHHHHHHH  Unicode character, 1 to 8 hex digits\n");
}

static void show_version(void)
{
    /* Формат первой строки — как у coreutils: «имя (проект) версия».
     * Версия берётся из kernel/include/version.h: тот же файл, что в
     * /proc/version и в баннере, — врать о себе мы не умеем. */
    printf("echo (RedCatOS) " REDCATOS_VERSION "\n"
           "RedCatOS is an educational operating system; this utility\n"
           "follows GNU coreutils behaviour (docs, section 12.13).\n");
}

int main(int argc, char **argv)
{
    int do_esc = 0;            /* -e: разбирать обратные слэши           */
    int display_return = 1;    /* печатать ли '\n' в конце               */
    int i = 1;

    /* --help/--version coreutils понимает, только когда это единственный
     * аргумент, — иначе это просто строка. */
    if (argc == 2 && !strcmp(argv[1], "--help")) {
        usage();
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "--version")) {
        show_version();
        return 0;
    }

    /* Опции: подряд идущие слова, целиком состоящие из n/e/E. */
    for (; i < argc && argv[i][0] == '-'; i++) {
        const char *t = argv[i] + 1;

        if (!*t)
            break;                     /* одиночный "-" — это текст        */
        int ok = 1;
        for (const char *p = t; *p; p++)
            if (*p != 'n' && *p != 'e' && *p != 'E') {
                ok = 0;
                break;
            }
        if (!ok)
            break;                     /* не опции: печатать, как есть     */
        for (const char *p = t; *p; p++) {
            if (*p == 'e')
                do_esc = 1;
            else if (*p == 'E')
                do_esc = 0;
            else
                display_return = 0;    /* 'n'                              */
        }
    }

    for (int k = i; k < argc; k++) {
        if (k > i)
            putchar(' ');
        if (print_string(argv[k], do_esc)) {
            display_return = 0;        /* \c: хвостовой '\n' тоже не нужен */
            break;
        }
    }

    if (display_return)
        putchar('\n');
    flush();       /* выход без '\n' (-n): буфер обязан уйти из процесса  */
    return 0;
}
