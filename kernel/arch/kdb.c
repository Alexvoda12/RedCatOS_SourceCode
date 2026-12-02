/* kdb.c — ядерный отладчик: дамп кадра irq_frame + пауза (Ctrl+Alt+D).
 *
 * Откуда берутся регистры: ВСЕ прерывания и исключения проходят через
 * isr.asm → irq_dispatch → handler(struct irq_frame *f). Значит, в момент
 * вызова из IRQ1-обработчика f содержит регистры ПРЕРВАННОГО кода —
 * ровно то, что нужно для отладки «что ядро делало в этот момент».
 *
 * Пауза (см. комментарий в kdb.h): interrupts выключены, цикл опрашивает
 * статусный порт контроллера 8042 (0x64, бит 0 = «есть байт в 0x60»).
 * Нажатие любой клавиши == байт в буфере → выходим. SIMPLIFIED: на паузе
 * клавиши трактуются «сырые» (минуя kbd-декодирование) и съедаются —
 * оператор знает, что во время останова ввод не обрабатывается.
 */
#include "kdb.h"
#include "irq.h"
#include "kprintf.h"
#include "port.h"
#include "kbd.h"

#define KBD_DATA_PORT 0x60
#define KBD_STAT_PORT 0x64

void kdb_dumpf(const struct irq_frame *f, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    kprintf("KDB: ");
    kvprintf(fmt, ap);
    va_end(ap);
    kprintf("\n");

    if (!f) {
        klog("KDB: no irq_frame (called outside interrupt context)");
        return;
    }

    /* Тот же формат, что был в irq.c: по четыре регистра в строке —
     * на 80 колонках укладывается и глазу удобно сравнивать. */
    klog("  eax=%08x ebx=%08x ecx=%08x edx=%08x",
         f->eax, f->ebx, f->ecx, f->edx);
    klog("  esi=%08x edi=%08x ebp=%08x esp=%08x",
         f->esi, f->edi, f->ebp, f->esp_dummy);
    klog("  eip=%08x cs=%08x eflags=%08x vec=%u err=%u",
         f->eip, f->cs, f->eflags, f->vec, f->err);
    klog("  ds=%08x es=%08x fs=%08x gs=%08x",
         f->ds, f->es, f->fs, f->gs);

    if (f->vec == 14) {                 /* #PF: адрес виновника в CR2 */
        uint32_t cr2;
        __asm__ volatile("mov %%cr2, %0" : "=r"(cr2));
        klog("  CR2 (fault address) = %08x", cr2);
    }
}

void kdb_enter(struct irq_frame *f, const char *reason)
{
    irq_disable();      /* мир заморожен: на паузе не бывает ни таймера,
                         * ни вложенных прерываний (для KDB это свойство,
                         * а не недостаток — «время стоит»). */

    kdb_dumpf(f, "%s - system paused", reason);
    klog("KDB: press any key to continue");

    /* Опрос вместо hlt: с IF=0 инструкция hlt не разбудится ничем,
     * кроме NMI, — цикл стал бы вечным.
     *
     * Ждём именно MAKE-код (бит7 = 0): байты с битом 7 — это отпускания,
     * и среди них будут хвосты самой комбинации Ctrl+Alt+D (d-up, alt-up,
     * ctrl-up). Без этой проверки пауза завершалась бы сразу после того,
     * как оператор отпустил бы три пальца, — отладчик не успел бы даже
     * показать дамп. */
    for (;;) {
        if (inb(KBD_STAT_PORT) & 0x01) {    /* байт есть в буфере 8042 */
            uint8_t sc = inb(KBD_DATA_PORT);
            if (!(sc & 0x80))               /* make = НОВОЕ нажатие    */
                break;
        }
    }

    /* Отпускания, «съеденные» опросом и потерянные из-за останова,
     * не должны оставить Ctrl/Alt «зажатыми» — сбрасываем. */
    kbd_clear_mods();

    klog("KDB: resumed");
}
