/* idt.h — таблица дескрипторов прерываний (Interrupt Descriptor Table).
 *
 * IDT говорит CPU, по какому адресу бежать, когда случается:
 *   · исключение (деление на ноль, #PF, #GP — векторы 0..31);
 *   · аппаратное прерывание IRQ (после ремапа PIC — векторы 32..47);
 *   · программное прерывание int N (на Этапе 7 так будут работать syscalls).
 */
#ifndef REDCATOS_IDT_H
#define REDCATOS_IDT_H

#include "types.h"

void idt_init(void);              /* построить все 48 гатей + lidt */

#endif /* REDCATOS_IDT_H */
