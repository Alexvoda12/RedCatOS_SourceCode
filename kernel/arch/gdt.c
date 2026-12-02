/* gdt.c — построение и загрузка собственной GDT ядра.
 *
 * Зачем ядро перезагружает GDT, если stage2 уже поставил «рабочую»?
 * Потому что ownership: GDT — часть состояния процесса, а stage2 —
 * одноразовый загрузчик. На Этапе 7 схема дополнилась: дескрипторы
 * пользователя (ring 3) и TSS — без «своей» GDT их не построить.
 */
#include "gdt.h"

/* Дескриптор сегмента x86 (8 байт). Поля собраны в одно 64-битное слово
 * — так кода меньше, чем по байтовому конструктору, и ошибиться труднее.
 *
 *   limit 0..15  | base 0..15            | base 16..23 | access | flags+limit | base 24..31
 * Формат flags: G(bit7)=1 → лимит в страницах 4К, D/B(bit6)=1 → 32-битный,
 *               AVL(bit4)=0 (не используется нами).
 */
struct gdt_entry {
    uint16_t limit_low;
    uint16_t base_low;
    uint8_t  base_mid;
    uint8_t  access;      /* P(bit7) | DPL(6-5) | S(4) | type(3-0) */
    uint8_t  flags;       /* G | D | L | AVL | limit_high(3-0)     */
    uint8_t  base_high;
} PACKED;

/* Первый операнд lgdt/lidt — 6 байт: лимит (size-1) + 32-битная база. */
struct gdt_ptr {
    uint16_t limit;
    uint32_t base;
} PACKED;

/* Task State Segment (32 бит, Intel SDM, табл. 8-1). Единственная
 * «своя» штука в нём, которая нам реально нужна, — пара ss0/esp0:
 * при входе в ring 0 из ring 3 CPU переключается именно на этот стек.
 * Остальные поля (снимки регистров) заполняются только при аппаратных
 * переключениях контекста, которых у нас нет — их держим нулями.
 * iomap_base = sizeof(tss) > лимита → таблица разрешений ввода-вывода
 * отсутствует: из ring 3 любая in/out даст #GP (пользователь не должен
 * трогать порты — это привилегия драйверов ядра). */
struct tss_entry {
    uint32_t prev_tss;
    uint32_t esp0;            /* ← верх ядерного стека текущей задачи  */
    uint32_t ss0;             /* ← селектор ядерных данных (0x10)       */
    uint32_t esp1, ss1, esp2, ss2;
    uint32_t cr3, eip, eflags;
    uint32_t eax, ecx, edx, ebx, esp, ebp, esi, edi;
    uint32_t es, cs, ss, ds, fs, gs;
    uint32_t ldt_sel;
    uint16_t trap;
    uint16_t iomap_base;
} PACKED;

/* Селекторы обязаны совпадать с gdt.h и gdt_flush.asm:
 * 0 = null, 8 = код ядра, 16 = данные ядра, 24 = код user, 32 = данные
 * user, 40 = TSS. */
#define GDT_ENTRIES 6

static struct gdt_entry gdt[GDT_ENTRIES];
static struct gdt_ptr   gdt_ptr;
static struct tss_entry tss;

void tss_set_esp0(uint32_t esp0)
{
    tss.esp0 = esp0;
}

void gdt_init(void)
{
    /* Нулевой дескриптор — обязательный: обращение к селектору 0
     * должно давать #GP, так ловятся нулевые указатели сегментов. */
    gdt[0] = (struct gdt_entry){0};

    /* Код: base=0, limit=4GiB, кольцо 0, исполняемый/читаемый, присутствует.
     * access = 10011010b: P=1 DPL=00 S=1 type=1010 (code: R/X, conforming=0)
     * flags  = 11001100b: G=1 D=1 L=0 AVL=0 limit_high=1111 */
    gdt[1] = (struct gdt_entry){
        .limit_low = 0xFFFF, .base_low = 0,
        .base_mid = 0, .access = 0x9A, .flags = 0xCF, .base_high = 0,
    };

    /* Данные: те же координаты, access = 10010010b (type=0010: R/W). */
    gdt[2] = (struct gdt_entry){
        .limit_low = 0xFFFF, .base_low = 0,
        .base_mid = 0, .access = 0x92, .flags = 0xCF, .base_high = 0,
    };

    /* Пользовательские сегменты: ВСЁ то же самое, что ядерные (плоские
     * 4 ГиБ), но DPL=3. access = P(1) DPL(11) S(1) type:
     *   код  11111010 = 0xFA (type=1010, как у ядерного кода);
     *   данные 11110010 = 0xF2 (type=0010, R/W).
     * ring 0 может использовать и эти сегменты (DPL ≥ CPL) — нам не мешает,
     * зато iret в ring 3 их признает легитимными. */
    gdt[3] = (struct gdt_entry){
        .limit_low = 0xFFFF, .base_low = 0,
        .base_mid = 0, .access = 0xFA, .flags = 0xCF, .base_high = 0,
    };
    gdt[4] = (struct gdt_entry){
        .limit_low = 0xFFFF, .base_low = 0,
        .base_mid = 0, .access = 0xF2, .flags = 0xCF, .base_high = 0,
    };

    /* TSS: S=0 (системный), type = 1001 «available 32-bit TSS»,
     * лимит байтовый (G=0), база = адрес структуры (identity → физика). */
    tss.ss0       = GDT_KDATA;
    tss.iomap_base = sizeof(tss);   /* > лимита → порты из ring3 = #GP */
    gdt[5] = (struct gdt_entry){
        .limit_low = (uint16_t)(sizeof(tss) - 1),
        .base_low  = (uint16_t)((uint32_t)&tss & 0xFFFF),
        .base_mid  = (uint8_t)(((uint32_t)&tss >> 16) & 0xFF),
        .access    = 0x89,          /* P=1 DPL=00 S=0 type=1001 */
        .flags     = 0x00,          /* G=0, лимит старшие = 0    */
        .base_high = (uint8_t)(((uint32_t)&tss >> 24) & 0xFF),
    };

    gdt_ptr.limit = sizeof(gdt) - 1;
    gdt_ptr.base  = (uint32_t)&gdt;

    gdt_flush((uint32_t)&gdt_ptr);   /* asm: lgdt + mov segs + far jmp */

    /* ltr — после lgdt (лимит берётся уже из НАШЕЙ таблицы). Выполняется
     * один раз при старте; дальше мы меняем только содержимое TSS
     * (tss_set_esp0), а не сам дескриптор. */
    __asm__ volatile("ltr %0" : : "r"((uint16_t)GDT_TSS));
}
