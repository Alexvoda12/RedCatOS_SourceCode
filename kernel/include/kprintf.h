/* kprintf.h — «printf» ядра.
 *
 * Два уровня:
 *   kprintf(fmt, ...) — как printf, но без переводов строк;
 *   klog(fmt, ...)    — то же + префикс времени в стиле Linux dmesg:
 *                       [    0.000123] сообщение
 *
 * Вывод идёт одновременно в VGA и COM1 (см. kputc в kprintf.c).
 *
 * ЦВЕТ (RedCatOS): *_attr принимают атрибут VGA (см. vga_attr) и красят
 * текст ТОЛЬКО на мониторе — в COM1 байты уходят без escape, чтобы
 * серийный лог оставался чистым ASCII (его же грепают тесты).
 *
 * ПРАВИЛО ПРОЕКТА: все строки, попадающие в klog/kprintf/panic, — только
 * ASCII. Стандартный VGA-шрифт не содержит кириллицы, и вместо текста
 * получится мусор (в настоящих ядрах dmesg тоже английский). Русский
 * язык живёт в комментариях к коду — друг другу не мешает.
 */
#ifndef REDCATOS_KPRINTF_H
#define REDCATOS_KPRINTF_H

#include "types.h"

/* va_list — это встроенные средства gcc (__builtin_va_*), потому что
 * <stdarg.h> у нас нет (-nostdinc). Для clang тоже работают __builtin_*. */
typedef __builtin_va_list va_list;
#define va_start(ap, last) __builtin_va_start(ap, last)
#define va_arg(ap, type)   __builtin_va_arg(ap, type)
#define va_end(ap)         __builtin_va_end(ap)

void kvprintf(const char *fmt, va_list ap);
void kprintf(const char *fmt, ...);
void klog(const char *fmt, ...);     /* [  время] сообщение \n */
void klog_serial(const char *fmt, ...);
    /* то же, но только в COM1: экран молчит (служебные следы ввода,
     * которые не должны портить консоль и будить вид из screen_sync) */

/* Те же две функции, но с цветом: атрибут включается на время вывода и
 * тут же сбрасывается (поэтому «забытый» цвет исключён конструкцией). */
void kprintf_attr(uint8_t attr, const char *fmt, ...);
void klog_attr(uint8_t attr, const char *fmt, ...);

/* Символический вывод — в VGA и serial сразу. */
void kputc(char c);

#endif /* REDCATOS_KPRINTF_H */
