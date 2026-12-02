/* stdio.c — форматированный вывод и посимвольный ввод user-программ.
 *
 * Устройство почти дословно повторяет ядерный kprintf (lib/kprintf.c) —
 * с той разницей, что выход идёт не в VGA/COM1, а через syscall write(fd).
 * Держать два похожих форматера вместо одного «универсального» — сознательное
 * решение: ядро не может зависеть от user-кода, а libc не должна знать
 * про VGA. Расхождения в поддерживаемых спецификаторах отслеживайте по
 * шапкам обоих файлов.
 *
 * Буферизация stdout (Этап 9): stdout — ПОСТРОЧНЫЙ буфер, как glibc для
 * терминала. Символы копятся в obuf и одной записью write() уходят в
 * ядро, как только встретился '\n' (или буфер переполнен). Два выигрыша:
 *   · один syscall на строку вместо syscall'а на каждый символ;
 *   · строка АТОМАРНА: `echo hi | cat` целиком попадает в пайп одной
 *     записью, и klog не встаёт в середину пользовательского вывода
 *     (до этого echo писало в пайп по байту, читатель успевал забрать
 *     «pipe-test» без '\n', и в логе выходило «pipe-test[klog]»).
 * stderr не буферизуется — как в POSIX: ошибки должны уходить сразу.
 * SIMPLIFIED: один буфер на процесс и только для fd 1; полного (block)
 * буфера для файлов нет — всегда построчный; строка длиннее буфера
 * уходит частями (см. OUT_BUF).
 * SIMPLIFIED: возврат printf — 0, а не число символов (ни одна наша
 * программа его не читает).
 */
#include "stdio.h"
#include "string.h"
#include "syscall.h"
#include "stdarg.h"
#include "stdint.h"                     /* uint32_t и др. в форматере     */

#define OUT_BUF 256                     /* буфер stdout: строка шелла/ls    */

static char obuf[OUT_BUF];
static int  obuf_len;

/* Сбросить stdout в ядро (аналог fflush(stdout)). Вызывается самим outc
 * по '\n', явно из кода (шелл — после приглашения) и из exit(). */
void flush(void)
{
    int off = 0;
    /* Цикл — на случай частичной записи (pipe мог принять не всё):
     * потерять хвост строки нельзя. */
    while (off < obuf_len) {
        int n = write(1, obuf + off, (size_t)(obuf_len - off));
        if (n <= 0)
            break;                      /* ошибка записи: буфер освобождаем */
        off += n;
    }
    obuf_len = 0;
}

static void outc(int fd, char c)
{
    if (fd != 1) {                      /* прочие fd (stderr) — как в POSIX:
                                        * небуферизованы, пишем сразу      */
        write(fd, &c, 1);
        return;
    }
    obuf[obuf_len++] = c;
    if (c == '\n' || obuf_len == OUT_BUF)
        flush();
}

static void out_str(int fd, const char *s)
{
    if (!s)
        s = "(null)";                   /* как в glibc: видимая ошибка вместо #PF */
    while (*s)
        outc(fd, *s++);
}

/* Беззнаковое число: digits идут от младшего, поэтому печатаем с хвоста.
 * width/pad — поле вида %5u (пробел) и %05u (ноль), как в libc. */
static void out_uint(int fd, uint32_t v, int base, int upper,
                     int width, char pad)
{
    static const char lower[] = "0123456789abcdef";
    static const char upper_d[] = "0123456789ABCDEF";
    const char *digits = upper ? upper_d : lower;

    char buf[12];                       /* 2^32 = 10 цифр — с запасом      */
    int len = 0;
    do {
        buf[len++] = digits[v % (unsigned)base];
        v /= (unsigned)base;
    } while (v != 0);

    for (int i = len; i < width; i++)   /* недозаполненное поле — вперёд   */
        outc(fd, pad);
    while (len > 0)
        outc(fd, buf[--len]);
}

static void out_int(int fd, int32_t v, int width, char pad)
{
    uint32_t u = (v < 0) ? (uint32_t)(-v) : (uint32_t)v;
    if (v < 0) {
        outc(fd, '-');                   /* знак вне «длины»: %05d = -0042 */
        if (width > 0)
            width--;
    }
    out_uint(fd, u, 10, 0, width, pad);
}

/* Разбор формата. Основной цикл — по строке, спецификатор — после '%'. */
static void format(int fd, const char *fmt, va_list ap)
{
    for (const char *p = fmt; *p != '\0'; p++) {
        if (*p != '%') {
            outc(fd, *p);
            continue;
        }
        p++;
        if (*p == '\0')
            break;                       /* болтающий '%' в конце строки  */
        if (*p == '%') {
            outc(fd, '%');
            continue;
        }

        char pad = ' ';                  /* по умолчанию — пробелами       */
        int width = 0;
        if (*p == '0') {                 /* флаг '0' только перед шириной */
            pad = '0';
            p++;
        }
        while (*p >= '0' && *p <= '9') {
            width = width * 10 + (*p - '0');
            p++;
        }
        while (*p == 'l')                /* l/ll: long == int на i386; SIMPLIFIED:
                                          * 'll' (64 бита) не поддержан     */
            p++;

        switch (*p) {
        case 'c':
            outc(fd, (char)va_arg(ap, int));   /* char в аргументе — int   */
            break;
        case 's':
            out_str(fd, va_arg(ap, const char *));
            break;
        case 'd':
        case 'i':
            out_int(fd, va_arg(ap, int32_t), width, pad);
            break;
        case 'u':
            out_uint(fd, va_arg(ap, uint32_t), 10, 0, width, pad);
            break;
        case 'x':
            out_uint(fd, va_arg(ap, uint32_t), 16, 0, width, pad);
            break;
        case 'X':
            out_uint(fd, va_arg(ap, uint32_t), 16, 1, width, pad);
            break;
        case 'p':
            /* Указатель печатаем как 0xXXXXXXXX — ровно то, что делает
             * ядерный kprintf: иначе в логах шелла теряется навык. */
            out_str(fd, "0x");
            out_uint(fd, (uint32_t)(uintptr_t)va_arg(ap, void *),
                     16, 0, 8, '0');
            break;
        default:
            /* Незнакомый спецификатор — покажем глазом, а не проглотим. */
            outc(fd, '%');
            outc(fd, *p);
            break;
        }
    }
}

int fprintf(int fd, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    format(fd, fmt, ap);
    va_end(ap);
    return 0;
}

int printf(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    format(1, fmt, ap);                  /* stdout = fd 1 (см. syscall.c ядра) */
    va_end(ap);
    return 0;
}

int putchar(int c)
{
    outc(1, (char)c);                   /* через буфер: порядок с printf   */
    return c;
}

int puts(const char *s)
{
    out_str(1, s);                      /* '\n' в outc сам сбросит буфер   */
    outc(1, '\n');
    return 0;
}

/* Симуляция посимвольного ввода поверх канонического TTY. Ядро отдаёт
 * только целые строки и без '\n' (tty_readline), поэтому поднимаем строку
 * целиком и выдаём посимвольно, дописывая '\n' в конце — тогда код вида
 * «while ((c = getchar()) != '\n')» работает как на Linux.
 * Этап 9 мог бы сделать это честно (tty_readc + сырой режим через
 * TCSETS — шелл уже так и делает), но для echo-программ построчность не
 * мешает: SIMPLIFIED, чинить будем вместе с полноценной line discipline. */
static char inbuf[128];
static int  inpos, infill;

int getchar(void)
{
    if (inpos >= infill) {
        flush();                        /* stdout → stdin: как в POSIX —    *
                                        * ответ терминалу не отстаёт      */
        int n = read(0, inbuf, sizeof(inbuf) - 1);
        if (n <= 0)
            return -1;                   /* SIMPLIFIED: EOF = -1 всегда    */
        inbuf[n] = '\n';                 /* компенсируем «съеденный» \n    */
        infill = n + 1;
        inpos = 0;
    }
    return (unsigned char)inbuf[inpos++];
}
