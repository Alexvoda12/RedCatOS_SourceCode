/* pmm.c — реализация битовой карты физической памяти.
 *
 * Алгоритм pmm_init (и почему именно такой порядок):
 *   1. Найти ram_top = конец последнего диапазона E820 (усечь до PMM_MAX_RAM).
 *   2. Занять ВСЕ страницы [0, ram_top) — «всё зарезервировано, пока не
 *      доказано обратное». Инверсия флага «свободна по умолчанию» — классический
 *      приём: ошибка в E820 не должна приводить к использованию мусора.
 *   3. Освободить регионы типа 1 (usable) — это честная RAM по данным BIOS.
 *   4. Занять обратно то, что занято фактически, но E820 считает usable:
 *      · 0..1 МиБ целиком: MBR, stage2, boot_info, E820-буфер, VGA (0xA0000),
 *        EBDA, наша временная page directory (0x90000), стек (0x9C000);
 *      · образ ядра [__kernel_start, __kernel_end) — код, данные и битмап
 *        (сама битмапа лежит в .bss ядра, т.е. уже покрыта).
 *
 * Аллокатор — next-fit: курсор last_alloc продолжает поиск с прошлой
 * точки, чтобы аллокации «расползались» по памяти, а не толпились в
 * нуле (иначе фрагментация под однородными запросами ухудшается).
 */
#include "pmm.h"
#include "bootinfo.h"
#include "kprintf.h"
#include "kpanic.h"

/* Внешние символы из kernel.ld — концы образа ядра. */
extern char __kernel_start[];
extern char __kernel_end[];

#define BITS_PER_WORD 32u
#define MAX_PAGES     (PMM_MAX_RAM / PMM_PAGE_SIZE)        /* 262144 бит */
#define BITMAP_WORDS  (MAX_PAGES / BITS_PER_WORD)          /* 8192 слова = 32 КиБ */

static uint32_t bitmap[BITMAP_WORDS];
static uint32_t total_pages;
static uint32_t free_pages;
static uintptr_t ram_top;
static uint32_t next_fit;      /* курсор next-fit, в страницах */

static inline void bit_set(uint32_t pg)   { bitmap[pg / BITS_PER_WORD] |=  (1u << (pg % BITS_PER_WORD)); }
static inline void bit_clear(uint32_t pg) { bitmap[pg / BITS_PER_WORD] &= ~(1u << (pg % BITS_PER_WORD)); }
static inline int  bit_taken(uint32_t pg) { return (bitmap[pg / BITS_PER_WORD] >> (pg % BITS_PER_WORD)) & 1; }

/* Диапазон страниц, содержащих байты [start, end). */
static void mark_range(uintptr_t start, uintptr_t end, int used)
{
    if (end <= start)
        return;
    uint32_t first = (uint32_t)(start / PMM_PAGE_SIZE);
    uint32_t last  = (uint32_t)((end - 1) / PMM_PAGE_SIZE);   /* последняя включительно */

    for (uint32_t pg = first; pg <= last && pg < total_pages; pg++) {
        int taken = bit_taken(pg);
        if (used && !taken) { bit_set(pg);   free_pages--; }
        if (!used && taken) { bit_clear(pg); free_pages++; }
    }
}

void pmm_init(const struct boot_info *bi)
{
    /* --- 1. Верх физической памяти ------------------------------------ */
    ram_top = 0;
    const struct e820_entry *e820 = boot_e820(bi);
    for (uint32_t i = 0; i < bi->e820_count; i++) {
        uintptr_t end = (uintptr_t)(e820[i].base + e820[i].length);
        if (end > ram_top)
            ram_top = end;
    }
    if (ram_top == 0)
        panic("e820 map empty, cannot find RAM top");

    if (ram_top > PMM_MAX_RAM) {
        /* Усечение — не ошибка: мы просто отказываемся от памяти выше
         * статического лимита, честно сказав об этом в логе. */
        klog("pmm: RAM top %u MiB above %u MiB cap, clamping",
             (uint32_t)(ram_top >> 20), (uint32_t)(PMM_MAX_RAM >> 20));
        ram_top = PMM_MAX_RAM;
    }
    ram_top = align_up(ram_top, PMM_PAGE_SIZE);
    total_pages = (uint32_t)(ram_top / PMM_PAGE_SIZE);

    /* Печатаем карту как настоящий dmesg (BIOS-e820) — по этим строкам
     * удобно сверять, почему «свободных» страниц столько, а не столько. */
    for (uint32_t i = 0; i < bi->e820_count; i++)
        klog("e820: [%08x-%08x] type %u",
             (uint32_t)e820[i].base,
             (uint32_t)(e820[i].base + e820[i].length - 1),
             e820[i].type);

    /* --- 2. Занять всё ----------------------------------------------- */
    for (uint32_t w = 0; w < BITMAP_WORDS; w++)
        bitmap[w] = 0xFFFFFFFF;     /* и биты вне total_pages — тоже занятые */
    free_pages = 0;

    /* --- 3. Освободить usable-регионы -------------------------------- */
    for (uint32_t i = 0; i < bi->e820_count; i++) {
        if (e820[i].type != E820_USABLE)
            continue;
        uintptr_t start = (uintptr_t)e820[i].base;
        uintptr_t end   = (uintptr_t)(e820[i].base + e820[i].length);
        if (end > ram_top)
            end = ram_top;
        mark_range(start, end, 0);
    }

    /* --- 4. Занять занятое фактически -------------------------------- */
    mark_range(0, 0x100000, 1);                            /* low 1 МиБ     */
    mark_range((uintptr_t)__kernel_start,
               align_up((uintptr_t)__kernel_end, PMM_PAGE_SIZE), 1);

    next_fit = 0;
}

void pmm_reserve(uintptr_t start, uintptr_t end)
{
    mark_range(align_down(start, PMM_PAGE_SIZE),
               align_up(end, PMM_PAGE_SIZE), 1);
}

/* Общий поиск n СОСЕДНИХ свободных страниц (next-fit с заворотом).
 * Отдельная реализация для n=1 не нужна: n=1 — частный случай цепочки. */
static void *alloc_contig(uint32_t n)
{
    if (n == 0 || free_pages < n)
        return NULL;

    uint32_t run = 0;
    for (uint32_t step = 0; step < total_pages; step++) {
        uint32_t pg = (next_fit + step) % total_pages;

        if (!bit_taken(pg)) {
            if (++run == n) {
                uint32_t first = pg + 1 - n;               /* цепочка [first..pg] */
                for (uint32_t k = 0; k < n; k++) {
                    bit_set(first + k);
                    free_pages--;
                }
                next_fit = (pg + 1) % total_pages;
                return (void *)(uintptr_t)(first * PMM_PAGE_SIZE);
            }
        } else {
            run = 0;
        }
    }
    return NULL;   /* свободных по отдельности хватает, но не подряд */
}

void *pmm_alloc_page(void)     { return alloc_contig(1); }
void *pmm_alloc_pages(uint32_t n) { return alloc_contig(n); }

static void free_contig(void *phys, uint32_t n)
{
    uintptr_t addr = (uintptr_t)phys;
    if (addr % PMM_PAGE_SIZE)
        panic("pmm: free of unaligned %p", phys);
    if (addr + (uintptr_t)n * PMM_PAGE_SIZE > ram_top)
        panic("pmm: free of out-of-range %p", phys);

    uint32_t first = (uint32_t)(addr / PMM_PAGE_SIZE);
    for (uint32_t k = 0; k < n; k++) {
        if (!bit_taken(first + k))
            panic("pmm: double free of %p", phys);   /* ловим баги вызывающего */
        bit_clear(first + k);
        free_pages++;
    }
}

void pmm_free_page(void *phys)           { free_contig(phys, 1); }
void pmm_free_pages(void *phys, uint32_t n) { free_contig(phys, n); }

uint32_t pmm_free_count(void)  { return free_pages; }
uint32_t pmm_total_count(void) { return total_pages; }
uintptr_t pmm_ram_top(void)    { return ram_top; }
