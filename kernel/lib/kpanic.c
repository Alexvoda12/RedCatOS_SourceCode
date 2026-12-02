/* kpanic.c — фатальная остановка.
 *
 * panic() — это «красная кнопка»: мы НЕ пытаемся восстановиться, потому
 * что в неизвестном состоянии продолжать опаснее, чем остановиться и
 * прочитать лог (который через COM1 уже ушёл на хост).
 */
#include "kpanic.h"
#include "kprintf.h"
#include "irq.h"

void panic(const char *fmt, ...)
{
    irq_disable();                     /* новых прерываний не будет */

    kprintf("\n*** PANIC: ");
    va_list ap;
    va_start(ap, fmt);
    kvprintf(fmt, ap);
    va_end(ap);
    kprintf(" ***\n");

    for (;;)
        __asm__ volatile("hlt");
}
