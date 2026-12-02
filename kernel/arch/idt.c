/* idt.c — построение таблицы дескрипторов прерываний (IDT).
 *
 * Каждая запись — «гейт»: куда бежать (offset), на каком селекторе
 * (ядро, 0x08), кольцо-источник (DPL) и тип гейта.
 *
 * Тип гейта 0x8E = 11101110b:
 *   P=1 (присутствует), DPL=00 (только ring 0: int из ring 3 на наши
 *        векторы не пройдёт), S=0 (сегментный), type=1110 (32-bit
 *        interrupt gate). Единственное исключение — гейт syscall 0x80
 *        с DPL=3 и типом 0xF (trap gate), см. idt_init (Этап 7/9).
 *
 * Interrupt gate сам выставляет IF=0 на время обработки. Поэтому для
 * syscall'а обязателен TRAP gate (последняя nibble 0xF): блокирующие
 * read/write спят на hlt и ждут прерываний — см. подробности в idt_init.
 */
#include "idt.h"
#include "gdt.h"
#include "irq.h"

struct idt_entry {
    uint16_t offset_low;    /* биты 0..15 адреса обработчика */
    uint16_t selector;      /* селектор кода ядра — 0x08    */
    uint8_t  zero;          /* должен быть 0                */
    uint8_t  type;          /* 0x8E: P|DPL|S|type           */
    uint16_t offset_high;   /* биты 16..31 адреса            */
} PACKED;

struct idt_ptr {
    uint16_t limit;
    uint32_t base;
} PACKED;

#define IDT_ENTRIES 129        /* 0..128: индекс 128 = гейт syscall 0x80 */

/* Таблица стабов из isr.asm (isr_table[0..47]). */
extern uint32_t isr_table[48];
extern void isr128(void);      /* стаб int 0x80 (isr.asm) */

static struct idt_entry idt[IDT_ENTRIES];
static struct idt_ptr   idt_ptr;

/* type: 0x8E = interrupt gate, DPL=0 (из ring 3 недоступен) — это защита:
 * пользователь не может «позвать» наше исключение или IRQ своей int'ой.
 * 0xEF = trap gate с DPL=3 — так сделан ЕДИНСТВЕННЫЙ гейт 0x80
 * (0xEE был бы interrupt gate'ом с DPL=3 — и syscall'ы зависали бы на hlt). */
static void idt_set_gate(int vec, uint32_t handler, uint8_t type)
{
    idt[vec].offset_low  = (uint16_t)(handler & 0xFFFF);
    idt[vec].selector    = GDT_KCODE;
    idt[vec].zero        = 0;
    idt[vec].type        = type;
    idt[vec].offset_high = (uint16_t)(handler >> 16);
}

void idt_init(void)
{
    for (int i = 0; i < 48; i++)
        idt_set_gate(i, isr_table[i], 0x8E);

    /* Syscall: DPL=3 → int 0x80 из ring 3 проходит, всё остальное из
     * user'а — нет. Промежуток 48..127 остаётся с P=0 (не присутствует):
     * случайная int туда даст #PF по IDT, что тоже слышно в логах.
     *
     * ВАЖНО (Этап 9): тип гейта 0xEF = trap gate, А НЕ interrupt gate!
     * Последняя nibble типа — это и есть выбор: 0xE = interrupt gate
     * (CPU сам выполняет cli при входе), 0xF = trap gate (IF не трогается).
     * С interrupt gate'ом (0xEE) блокирующие syscall'ы мертвы: sys_read
     * из tty спит на hlt, ожидая IRQ0/IRQ1, а с IF=0 прерывание не придёт
     * никогда — гость «замерзал» после первого read(0) и получал только
     * 57 тиков таймера вместо 800 за 8 с. Так ловился баг Этапа 9:
     * mask-проверка «0xEE — это же DPL=3, стало быть trap» была ошибочной.
     *
     * Почему trap gate безопасен (ядро non-preemptive, §6.6):
     *   · вложенный IRQ приходит с CS=ring0 → sched_timer не переключает
     *     задачи (квант смотрит только на ring 3) — середина syscall'а
     *     не прервётся по чужому кадру;
     *   · обработчики IRQ (kbd/pit) не трогают ни кучу, ни диск, ни fd. */
    idt_set_gate(0x80, (uint32_t)isr128, 0xEF);

    idt_ptr.limit = sizeof(idt) - 1;
    idt_ptr.base  = (uint32_t)&idt;

    /* lidt — единственная часть, которую нельзя выразить на C.
     * "=m"(idt_ptr) — входная операнда «память»: gcc сам возьмёт её адрес. */
    __asm__ volatile("lidt %0" : : "m"(idt_ptr));
}
