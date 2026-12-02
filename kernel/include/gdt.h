/* gdt.h — глобальная таблица дескрипторов.
 *
 * stage2 оставил нам ВРЕМЕННУЮ GDT (её мы видели в boot/stage2.asm).
 * Теперь таблица — ответственность ядра: только ядро знает, какие сегменты
 * ему нужны в дальнейшем (сюда добавится TSS на Этапе 7 — TODO).
 *
 * В 32-битной защите сегментация почти выключена: все сегменты — «плоские»
 * (base=0, limit=4GiB), работает только разделение R/X и R/W + кольца.
 */
#ifndef REDCATOS_GDT_H
#define REDCATOS_GDT_H

#include "types.h"

/* Селекторы — фиксированы схемой и совпадают с stage2 (это важно:
 * после lgdt мы мгновенно продолжаем работать с теми же селекторами). */
#define GDT_KCODE 0x08   /* 0x08: ring0, R/X */
#define GDT_KDATA 0x10   /* 0x10: ring0, R/W */
#define GDT_UCODE 0x18   /* 0x18: ring3, R/X — индекс 3 */
#define GDT_UDATA 0x20   /* 0x20: ring3, R/W — индекс 4 */
#define GDT_TSS   0x28   /* 0x28: TSS (индекс 5), загружается через ltr    */

/* Селекторы С правом кольца (RPL=3) — ровно те, что кладутся в кадр iret:
 * CS=0x1B, SS=0x23. Отличие от GDT_UCODE/UDATA — в двух младших битах. */
#define USER_CS (GDT_UCODE | 3)
#define USER_DS (GDT_UDATA | 3)

void gdt_init(void);                    /* построить GDT и загрузить её */
void gdt_flush(uint32_t gdt_ptr_addr);  /* asm: lgdt + перезагрузка сегментов */

/* TSS.esp0 — верх ядерного стека ТЕКУЩЕЙ задачи. CPU берёт его при входе
 * в ring 0 из ring 3 (смена стека): без актуального esp0 int 0x80 из
 * user'а упал бы, читая мусор из старого стека. Вызывается при каждом
 * переключении задачи (kernel/proc/sched.c). */
void tss_set_esp0(uint32_t esp0);

#endif /* REDCATOS_GDT_H */
