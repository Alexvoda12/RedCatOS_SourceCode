/* pmm.h — физический менеджер памяти (Physical Memory Manager).
 *
 * Представление: битовая карта, 1 бит = страница 4 КиБ. Бит=1 — страница
 * занята, бит=0 — свободна (выбранное нами соглашение, чтобы при запуске
 * memset(0xFF) вся память была «занята по умолчанию» — безопасно).
 *
 * Почему bitmap, а не buddy/dlmalloc: O(n)-поиск приемлем при 4 ГБ
 * (миллион страниц), код прозрачен и читается за десять минут. Экономия
 * buddy-системы нам пока не нужна.
 *
 * Диапазон адресов ограничен PMM_MAX_RAM (1 ГиБ) — размер битмапы
 * статический, а значит заранее известен (см. kheap_init: петля
 * chicken-egg «чтобы выделить память под карту, нужна память» разрешена
 * статическим массивом внутри образа ядра).
 */
#ifndef REDCATOS_PMM_H
#define REDCATOS_PMM_H

#include "types.h"
#include "bootinfo.h"

#define PMM_PAGE_SIZE 4096u
#define PMM_MAX_RAM   (1u << 30)   /* 1 ГиБ: выше не поддерживаем (TODO) */

/* Округления — вспомогательные, используются и в vmm/heap. */
static inline uintptr_t align_up(uintptr_t v, uintptr_t a)
{
    return (v + a - 1) & ~(a - 1);
}
static inline uintptr_t align_down(uintptr_t v, uintptr_t a)
{
    return v & ~(a - 1);
}

/* Построить карту по E820 из boot_info: занять всё, освободить usable,
 * занять обратно low-1MiB (загрузчик/EBDA/VGA) и образ ядра. */
void  pmm_init(const struct boot_info *bi);

void *pmm_alloc_page(void);              /* NULL при нехватке          */
void *pmm_alloc_pages(uint32_t n);       /* n страниц ПОДРЯД (для vmm) */
void  pmm_free_page(void *phys);         /* panic при double free       */
void  pmm_free_pages(void *phys, uint32_t n);
void  pmm_reserve(uintptr_t start, uintptr_t end);   /* [start, end) занять */

uint32_t pmm_free_count(void);           /* свободных страниц          */
uint32_t pmm_total_count(void);          /* учтённых страниц (= ram_top/4K) */
uintptr_t pmm_ram_top(void);             /* верх RAM, округлён вверх до 4K */

#endif /* REDCATOS_PMM_H */
