/* vmm.c — построение страниц ядра (identity, 4 КиБ) и универсальные map/unmap.
 *
 * ДВЕ ФАЗЫ — и вот почему нельзя сделать всё разом:
 *
 *   Фаза A («мост»): stage2 оставил page directory с 16 PSE-записями
 *   (4 МиБ) на 64 МиБ. Пока RAM не замаплена, PMM может выдать страницу
 *   ВЫШЕ 64 МиБ — и запись в неё упадёт #PF. Поэтому сначала дописываем
 *   в ЭТОТ ЖЕ directory PSE-записи до верха RAM: теперь вся физпамять
 *   доступна, и можно спокойно выделять память под новые структуры.
 *
 *   Фаза («настоящий VMM»): из PMM берём новый page directory + по
 *   page table на каждое 4-МиБ окно, заполняем PTE (P|RW, база=вирт=физ),
 *   делаем mov cr3 — и выключаем CR4.PSE. Итог: 4-КиБ гранулярность,
 *   из которой на Этапе 7 складываются user-страницы с флагом USER.
 *
 * Почему нельзя сразу фазу B: сами page table должны лежать в доступной
 * памяти — классическая «курица или яйцо» для identity-маппинга.
 */
#include "vmm.h"
#include "pmm.h"
#include "kprintf.h"
#include "kpanic.h"
#include "string.h"

#define PD_ENTRIES 1024u
#define PT_ENTRIES 1024u
#define PAGE_SIZE  4096u
#define PSE_SIZE    0x400000u      /* 4 МиБ — «плитка» stage2 */

#define PDE_PS     0x80u           /* PageSize: PDE описывает 4 МиБ */

#define BOOT_PD    0x90000u        /* page directory, построенный stage2 */

static uint32_t *kernel_pd;        /* текущий (ядерный) directory */

static inline uint32_t read_cr3(void)
{
    uint32_t v;
    __asm__ volatile("mov %%cr3, %0" : "=r"(v));
    return v;
}

static inline void write_cr3(uint32_t v)
{
    __asm__ volatile("mov %0, %%cr3" : : "r"(v) : "memory");
}

/* Запрет 4-МиБ страниц: после переключения на свой directory с флагом PS
 * у нас нет ни одной PDE — PSE можно выключать (и нужно: пока он включён,
 * ошибка в одной PDE = случайная 4-МиБ «дыра» вместо #PF на точечном уровне). */
static inline void clear_pse(void)
{
    uint32_t cr4;
    __asm__ volatile("mov %%cr4, %0" : "=r"(cr4));
    cr4 &= ~(1u << 4);              /* бит 4 = PSE */
    __asm__ volatile("mov %0, %%cr4" : : "r"(cr4) : "memory");
}

/* invlpg — сброс одной записи в TLB. Без него процессор может держать
 * устаревший перевод после изменения PTE (CR3 сбрасывает весь TLB целиком,
 * но для точечных правок дешевле invlpg). */
static inline void invlpg(uintptr_t virt)
{
    __asm__ volatile("invlpg (%0)" : : "r"(virt) : "memory");
}

void vmm_init(uintptr_t ram_top)
{
    /* Округляем вверх до 4 МиБ — по числу окон считаем PDE/PTE. */
    uint32_t windows = (uint32_t)(align_up(ram_top, PSE_SIZE) / PSE_SIZE);

    /* --- Фаза A: доделываем PSE-карту stage2 до верха RAM ---------------- */
    uint32_t *old_pd = (uint32_t *)BOOT_PD;
    for (uint32_t i = 0; i < windows; i++)
        old_pd[i] = (uint32_t)(i * PSE_SIZE) | VMM_PRESENT | VMM_WRITABLE | PDE_PS;

    /* --- Фаза B: новый directory + таблицы по 4 КиБ ---------------------- */
    uint32_t *pd = pmm_alloc_page();
    if (!pd)
        panic("vmm: no memory for page directory");
    memset(pd, 0, PAGE_SIZE);

    for (uint32_t i = 0; i < windows; i++) {
        uint32_t *table = pmm_alloc_page();
        if (!table)
            panic("vmm: no memory for page table %u", i);
        memset(table, 0, PAGE_SIZE);

        uintptr_t base = (uintptr_t)i * PSE_SIZE;
        for (uint32_t j = 0; j < PT_ENTRIES; j++)
            table[j] = (uint32_t)(base + (uintptr_t)j * PAGE_SIZE)
                       | VMM_PRESENT | VMM_WRITABLE;   /* identity! */
        pd[i] = (uint32_t)(uintptr_t)table | VMM_PRESENT | VMM_WRITABLE;
    }

    kernel_pd = pd;
    write_cr3((uint32_t)(uintptr_t)pd);   /* TLB сброшен, CR3 = наш directory */
    clear_pse();                          /* 4-МиБ страниц больше не нужно   */
}

/* Запись PDE ленивая: для нового виртуального диапазона страницу таблицы
 * берём из PMM только при первом обращении — так user space не роняет
 * полмегабайта таблиц под незанятые диапазоны. */
void vmm_map(uint32_t *pd, uintptr_t virt, uintptr_t phys, uint32_t flags)
{
    uint32_t pdi = (uint32_t)(virt >> 22);
    uint32_t pti = (uint32_t)((virt >> 12) & 0x3FF);

    if (!(pd[pdi] & VMM_PRESENT)) {
        uint32_t *table = pmm_alloc_page();
        if (!table)
            panic("vmm: no memory for page table");
        memset(table, 0, PAGE_SIZE);
        /* Флаги таблицы — супермножество флагов страницы: x86 требует
         * USER на обоих уровнях, иначе user-страница не пройдёт в ring 3. */
        pd[pdi] = (uint32_t)(uintptr_t)table | VMM_PRESENT
                  | (flags & (VMM_WRITABLE | VMM_USER));
    }

    uint32_t *table = (uint32_t *)(pd[pdi] & ~0xFFFu);
    table[pti] = (uint32_t)(phys & ~0xFFFu) | (flags & 0xFFFu);
    invlpg(virt);
}

void vmm_unmap(uint32_t *pd, uintptr_t virt)
{
    if (!(pd[virt >> 22] & VMM_PRESENT))
        return;                            /* не замаплено — нечего снимать */
    uint32_t *table = (uint32_t *)(pd[virt >> 22] & ~0xFFFu);
    table[(virt >> 12) & 0x3FF] = 0;
    invlpg(virt);
    /* SIMPLIFIED: освобождение опустевшей таблицы — TODO (нужен подсчёт
     * ссылок или проверка «все PTE пусты» при unmap). */
}

uint32_t *vmm_kernel_pd(void) { return kernel_pd; }

uintptr_t vmm_cr2(void)
{
    uintptr_t v;
    __asm__ volatile("mov %%cr2, %0" : "=r"(v));
    return v;
}

/* ===== Этап 7: адресные пространства процессов ========================== */

/* Новый PD: ядерная ПОЛОВИНА (PDE 0..255 = 0..1GiB) копируется из
 * kernel_pd БУКВАЛЬНО — это указатели на ОБЩИЕ page-таблицы identity-ядра,
 * и это правильно: ядро у всех процессов одно, а его страницы помечены
 * U/S=0, поэтому из ring 3 к ним нет доступа даже при общих PDE.
 * Пользовательская половина (256..767) обнуляется — её каждый процесс
 * наполняет сам (ELF, стек) и делает только СВОЕЙ (vmm_map + VMM_USER).
 *
 * Верхний гигабайт (768..1023 = 0xC0000000..4ГиБ) — вне user-региона,
 * там живёт только кадровый буфер консоли (fb.c). Его копируем тоже:
 * tty пишет в экран из sys_write, то есть уже с CR3 задачи, и без этой
 * записи консоль из-под процесса упала бы в #PF. Флаг USER не ставим —
 * пиксели из ring 3 трогать нельзя, а для ядра общей таблицы достаточно. */
uint32_t *vmm_create_pd(void)
{
    uint32_t *pd = pmm_alloc_page();
    if (!pd)
        return NULL;
    memset(pd, 0, PAGE_SIZE);
    memcpy(pd, kernel_pd, VMM_USER_PDE_FIRST * sizeof(uint32_t));
    for (uint32_t i = VMM_USER_PDE_LAST; i < PD_ENTRIES; i++)
        if (kernel_pd[i] & VMM_PRESENT)
            pd[i] = kernel_pd[i];
    return pd;
}

/* Обратная операция: освободить user-страницы, их page-таблицы и сам PD.
 * Ядерную половину НЕ трогаем — те таблицы разделяют все процессы. */
void vmm_destroy_pd(uint32_t *pd)
{
    if (pd == kernel_pd || !pd)
        panic("vmm: destroy of kernel address space");

    for (uint32_t i = VMM_USER_PDE_FIRST; i < VMM_USER_PDE_LAST; i++) {
        if (!(pd[i] & VMM_PRESENT))
            continue;
        uint32_t *table = (uint32_t *)(pd[i] & ~0xFFFu);
        for (uint32_t j = 0; j < PT_ENTRIES; j++)
            if (table[j] & VMM_PRESENT)
                pmm_free_page((void *)(table[j] & ~0xFFFu));
        pmm_free_page(table);
    }
    pmm_free_page(pd);
}

/* «Глубокое» копирование user-половины — это fork(): ребёнку нужны СВОИ
 * страницы (в isolation-модели), а не ссылки на чужие. Физпамять лежит
 * identity, поэтому источник читается напрямую как массив байт. */
void vmm_clone_user(uint32_t *src, uint32_t *dst)
{
    for (uint32_t i = VMM_USER_PDE_FIRST; i < VMM_USER_PDE_LAST; i++) {
        if (!(src[i] & VMM_PRESENT))
            continue;

        uint32_t *stable = (uint32_t *)(src[i] & ~0xFFFu);
        uint32_t *dtable = pmm_alloc_page();
        if (!dtable)
            panic("vmm: no memory to clone page table %u", i);
        memset(dtable, 0, PAGE_SIZE);

        for (uint32_t j = 0; j < PT_ENTRIES; j++) {
            if (!(stable[j] & VMM_PRESENT))
                continue;
            uint32_t *frame = pmm_alloc_page();
            if (!frame)
                panic("vmm: no memory to clone page");
            memcpy(frame, (void *)(stable[j] & ~0xFFFu), PAGE_SIZE);
            dtable[j] = (uint32_t)(uintptr_t)frame | (stable[j] & 0xFFFu);
        }
        dst[i] = (uint32_t)(uintptr_t)dtable | (src[i] & 0xFFFu);
    }
}

void vmm_activate(uint32_t *pd)
{
    write_cr3((uint32_t)(uintptr_t)pd);   /* cr3 = физадрес, TLB сброшен */
}

int vmm_lookup(uint32_t *pd, uintptr_t virt, uint32_t *entry)
{
    uint32_t pdi = (uint32_t)(virt >> 22);
    if (!(pd[pdi] & VMM_PRESENT))
        return 0;
    uint32_t *table = (uint32_t *)(pd[pdi] & ~0xFFFu);
    uint32_t pte = table[(virt >> 12) & 0x3FF];
    if (!(pte & VMM_PRESENT))
        return 0;
    if (entry)
        *entry = pte;
    return 1;
}
