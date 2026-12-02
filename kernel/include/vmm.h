/* vmm.h — виртуальная память: страницы ядра и (с Этапа 7) процессы.
 *
 * Схема после Этапа 4:
 *   0x00000000..ram_top  — identity-map ядра, 4 КиБ страницы (PTE);
 *   всё выше             — не замаплено → обращение = #PF (ловим!).
 *
 * Этап 4 решает задачу-мост: stage2 оставил нам PSE-карту (4 МиБ «плитки»),
 * а для user space (Этап 7) нужны 4-КиБ гранулярность и разные права
 * на страницу. Поэтому vmm_init строит полноценный page directory,
 * мгновенно переключается на него и выключает CR4.PSE.
 *
 * ВАЖНОЕ следствие identity-маппинга (коррекция к плану Этапа 1):
 * ядро занимает [0, ram_top) виртуально, значит пользовательское
 * пространство НЕ МОЖЕТ начинаться с 0x00400000 — это физическая RAM,
 * занятая ядром и драйверами. User-код будет грузиться выше лимита RAM
 * (см. docs §5.3, расчёт на Этап 7).
 */
#ifndef REDCATOS_VMM_H
#define REDCATOS_VMM_H

#include "types.h"

/* Флаги PTE/PDE (младшие 12 бит записи x86). */
#define VMM_PRESENT  0x001u
#define VMM_WRITABLE 0x002u
#define VMM_USER     0x004u

/* user-регион (Этап 7): PDE 256..767 = 0x40000000..0xC0000000.
 * Ниже — identity-ядро (0..1GiB), выше 0xC0000000 — пусто. */
#define VMM_USER_PDE_FIRST 256u
#define VMM_USER_PDE_LAST  768u   /* невключительно */

void  vmm_init(uintptr_t ram_top);      /* двухфазный переход с PSE */
uint32_t *vmm_kernel_pd(void);          /* ядерный PD (для копирования в процесс) */
void  vmm_map(uint32_t *pd, uintptr_t virt, uintptr_t phys, uint32_t flags);
void  vmm_unmap(uint32_t *pd, uintptr_t virt);
uintptr_t vmm_cr2(void);                /* адрес последнего #PF */

/* --- Этап 7: адресные пространства процессов ------------------------- */
uint32_t *vmm_create_pd(void);          /* новый PD: ядерные PDE скопированы,
                                         * user-половина обнулена          */
void  vmm_destroy_pd(uint32_t *pd);     /* освободить user-страницы, таблицы
                                         * и сам PD (ядерные — общие!)      */
void  vmm_clone_user(uint32_t *src, uint32_t *dst); /* deep copy user-половины */
void  vmm_activate(uint32_t *pd);       /* mov cr3 (сброс TLB)             */
int   vmm_lookup(uint32_t *pd, uintptr_t virt, uint32_t *entry); /* 1 если P */

#endif /* REDCATOS_VMM_H */
