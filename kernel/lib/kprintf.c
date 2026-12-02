/* kprintf.c — форматированный вывод ядра.
 *
 * Поддерживаемые спецификаторы (осознанно маленький набор):
 *   %s строка, %c символ, %d/%i знаковое, %u беззнаковое,
 *   %x/%X шестнадцатеричное, %p указатель (0x%08x), %% знак процента,
 *   модификаторы длины l/ll (64-битные аргументы),
 *   ширина и нулевой флаг: %08x, %5u (как в printf).
 *
 * Почему свой printf, а не библиотека: ядро не имеет доступа ни к чему,
 * кроме себя; а форматирование — как раз тот кусок «libc», который нужен
 * уже на первом же экране (логи в стиле dmesg).
 *
 * Вывод идёт в ОБА устройства сразу: VGA (видно в окне QEMU) и COM1
 * (видно в терминале хоста, переживает падение ядра).
 */
#include "kprintf.h"
#include "vga.h"
#include "serial.h"
#include "pit.h"
#include "irq.h"

/* След, которого НЕ должно быть на экране: движение мыши и прокрутка
 * истории не пишут в консоль ни строчки — но серийный лог (тесты грепают
 * его) обязан получить строку целиком. Пока флаг поднят, kputc молчит
 * на VGA. */
static int k_serial_only;

void kputc(char c)
{
    if (!k_serial_only)
        vga_putc(c);
    serial_putc(c);
}

/* Длина числа в заданной системе счисления — нужна для выравнивания. */
static int utoa_len(uint64_t v, int base)
{
    int len = 1;
    while ((v /= (uint64_t)base) > 0)
        len++;
    return len;
}

static void print_uint(uint64_t v, int base, int uppercase,
                       int width, char pad)
{
    static const char lower[] = "0123456789abcdef";
    static const char upper[] = "0123456789ABCDEF";
    const char *digits = uppercase ? upper : lower;

    char buf[24];                       /* 64 бита / log2(3) — более чем хватает */
    int len = utoa_len(v, base);
    int i = len;

    do {
        buf[--i] = digits[v % (unsigned)base];
        v /= (unsigned)base;
    } while (v > 0 && i > 0);

    /* Недостающие позиции — пробелом или нулём (%5u / %05u). */
    for (int p = len; p < width; p++)
        kputc(pad);
    for (int p = 0; p < len; p++)
        kputc(buf[p]);
}

void kvprintf(const char *fmt, va_list ap)
{
    while (*fmt) {
        if (*fmt != '%') {
            kputc(*fmt++);
            continue;
        }
        fmt++;                                  /* за '%' */

        /* Флаги: пока поддерживаем только '0'. */
        char pad = ' ';
        if (*fmt == '0') {
            pad = '0';
            fmt++;
        }

        /* Ширина: только десятичные цифры. */
        int width = 0;
        while (*fmt >= '0' && *fmt <= '9')
            width = width * 10 + (*fmt++ - '0');

        /* Длина: l / ll → 64 бита. */
        int longs = 0;
        while (*fmt == 'l') {
            longs++;
            fmt++;
        }

        char spec = *fmt;
        if (spec)
            fmt++;

        switch (spec) {
        case 's': {
            const char *s = va_arg(ap, const char *);
            if (!s)
                s = "(null)";
            while (*s)
                kputc(*s++);
            break;
        }
        case 'c': {
            char c = (char)va_arg(ap, int);     /* varargs: char → int */
            kputc(c);
            break;
        }
        case 'd':
        case 'i': {
            int64_t v = (longs >= 1) ? va_arg(ap, int64_t)
                                     : (int64_t)va_arg(ap, int);
            uint64_t mag;
            if (v < 0) {
                kputc('-');
                mag = (uint64_t)(-(v + 1)) + 1; /* защита от INT64_MIN */
            } else {
                mag = (uint64_t)v;
            }
            print_uint(mag, 10, 0, width, pad);
            break;
        }
        case 'u': {
            uint64_t v = (longs >= 1) ? va_arg(ap, uint64_t)
                                      : (uint64_t)va_arg(ap, unsigned);
            print_uint(v, 10, 0, width, pad);
            break;
        }
        case 'x':
        case 'X': {
            uint64_t v = (longs >= 1) ? va_arg(ap, uint64_t)
                                      : (uint64_t)va_arg(ap, unsigned);
            print_uint(v, 16, spec == 'X', width, pad);
            break;
        }
        case 'p': {
            kputc('0');
            kputc('x');
            print_uint((uint64_t)(uintptr_t)va_arg(ap, void *), 16, 0, 8, '0');
            break;
        }
        case '%':
            kputc('%');
            break;
        case '\0':
            return;                     /* формат оборвался на '%' */
        default:
            kputc('%');
            kputc(spec);                /* неизвестный — покажем как есть */
            break;
        }
    }
}

void kprintf(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    kvprintf(fmt, ap);
    va_end(ap);
}

/* Префикс в стиле Linux dmesg: [    0.000123]
 * Секунды — шириной 5, микросекунды — ровно 6 (как в настоящем ядре).
 * Разрешение у нас 10 мс (100 Гц), поэтому последние цифры будут
 * кратны 10000 — это честно, а не ошибка формата.
 *
 * Общая тело klog и klog_attr: единственное отличие — атрибут VGA, под
 * которым печатаются и префикс времени, и само сообщение. В COM1 escape
 * не отправляются (см. шапку kprintf.h) — серийный лог от цвета не меняется.
 */
static void klog_v(uint8_t attr, const char *fmt, va_list ap)
{
    uint32_t ms = uptime_ms();
    /* Save/restore, а не «вернуть серый»: пользовательский шелл мог
     * выставить свой цвет (redraw строки в середине которой ядро пишет
     * свой лог), и принудительный сброс покрасил бы остаток его строки
     * по-своему. Атрибут — состояние вывода, его нельзя «забирать». */
    uint8_t saved = vga_get_attr();

    vga_set_attr(attr);
    kputc('[');
    print_uint(ms / 1000, 10, 0, 5, ' ');
    kputc('.');
    print_uint((ms % 1000) * 1000, 10, 0, 6, '0');
    kputc(']');
    kputc(' ');

    kvprintf(fmt, ap);
    kputc('\n');
    vga_set_attr(saved);
}

void klog(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    klog_v(vga_attr(VGA_LIGHT_GREY, VGA_BLACK), fmt, ap);
    va_end(ap);
}

void klog_attr(uint8_t attr, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    klog_v(attr, fmt, ap);
    va_end(ap);
}

/* klog только в COM1: тот же префикс времени, тот же текст, но экран
 * молчит. Для служебных следов ввода (первый пакет мыши и т.п.): они
 * нужны тестам в серийном логе и не должны портить пользовательскую
 * консоль — тем более что любая строка на экране ещё и увела бы вид
 * домой через screen_sync (vga.c). */
void klog_serial(const char *fmt, ...)
{
    va_list ap;

    va_start(ap, fmt);
    k_serial_only = 1;
    klog_v(vga_attr(VGA_LIGHT_GREY, VGA_BLACK), fmt, ap);
    k_serial_only = 0;
    va_end(ap);
}

void kprintf_attr(uint8_t attr, const char *fmt, ...)
{
    va_list ap;
    uint8_t saved = vga_get_attr();     /* как в klog_v: не воруем чужой цвет */

    vga_set_attr(attr);
    va_start(ap, fmt);
    kvprintf(fmt, ap);
    va_end(ap);
    vga_set_attr(saved);
}
