/* pic.h — программный контроллер прерываний Intel 8259 (две микросхемы).
 *
 * Проблема, которую решает ремап: после BIOS IRQ0..IRQ15 отвечают на
 * векторы 0x08..0x0F и 0x70..0x77 — то есть пересекаются с векторами
 * исключений CPU (0..31). Если прийти в IRQ-обработчик с незагруженной
 * IDT исключений, CPU увидит мусор и сделает triple fault. Поэтому ядро
 * ПЕРЕНАЗНАЧАЕТ IRQ на векторы 32..47 и маскирует всё, пока не готово.
 */
#ifndef REDCATOS_PIC_H
#define REDCATOS_PIC_H

#include "types.h"

#define PIC_MASTER_OFFSET 0x20   /* IRQ0..7  → векторы 32..39 */
#define PIC_SLAVE_OFFSET  0x28   /* IRQ8..15 → векторы 40..47 */

void pic_init(void);             /* ремап + маскировать все 16 линий */
void pic_eoi(int vec);           /* End-Of-Interrupt (32..47)         */
void pic_unmask(int irq);        /* разрешить линию IRQ0..15          */
void pic_mask(int irq);

#endif /* REDCATOS_PIC_H */
