/* irq.h — каркас прерываний: общая структура кадра и диспетчер.
 *
 * ВАЖНОЕ сокращение, вокруг которого построено всё архитектура:
 * все 48 векторов (32 исключения + 16 IRQ) входят в одну ассемблерную
 * «общую точку» (isr_common в isr.asm), которая собирает ВСЕ регистры
 * в один кадр irq_frame и зовёт C-функцию irq_dispatch().
 *
 * Благодаря этому:
 *   · обработчики на C получают одинаковый аргумент-структуру;
 *   · KDB сможет дампить регистры прямо из этого кадра (Этап KDB);
 *   · в ассемблере нет ни строчки логики — только сохранение стека.
 */
#ifndef REDCATOS_IRQ_H
#define REDCATOS_IRQ_H

#include "types.h"

/* Порядок полей — ЗЕРКАЛО ассемблерного порядка push-ов в isr.asm:
 * первый элемент структуры = самый НИЗКИЙ адрес в стеке (стек растёт вниз).
 *
 * isr.asm сначала кладёт сегменты, потом pushad — тогда на низком адресе
 * оказывается pushad-блок (EDI первым), выше — gs,fs,es,ds, и это дословно
 * повторяет поля ниже. ВАЖНО: сверяйте оба места при любых правках: однажды
 * порядок push-ов был обратным, из-за чего векторы и EIP совпадали случайно
 * (16+32 = 32+16), а GP-регистры в дампах KDB ехали на 16 байт. */
struct irq_frame {
    /* pushad: снизу вверх — EDI, ESI, EBP, ESP*, EBX, EDX, ECX, EAX
     * (ESP* — значение ESP до pushad, оно нам не нужно, но поле сохраняет
     * структуру «как в учебнике»). */
    uint32_t edi, esi, ebp, esp_dummy, ebx, edx, ecx, eax;
    /* push ds; push es; push fs; push gs → снизу вверх: gs, fs, es, ds */
    uint32_t gs, fs, es, ds;
    uint32_t vec;           /* номер вектора (0..31 исключения, 32..47 IRQ,
                             * 0x80 — syscall)                             */
    uint32_t err;           /* код ошибки CPU (для большинства исключений = 0)*/
    uint32_t eip, cs, eflags;
    /* Эти два слова CPU добавляет ТОЛЬКО при смене кольца (ring3→ring0):
     * в кадре их нет у прерываний из ядра. Читать их можно лишь после
     * проверки (f->cs & 3) — иначе это будут чужие байты выше кадра.
     * Этап 7: сюда входит int 0x80 и все исключения из ring 3. */
    uint32_t user_esp, user_ss;
};

typedef void (*irq_handler_t)(struct irq_frame *f);

void irq_register(int vec, irq_handler_t h);   /* vec = 32..47               */
void irq_dispatch(struct irq_frame *f);        /* вызывается из isr.asm     */

/* Управление прерываниями (инструкции sti/cli).
 * irq_save/irq_restore — «атомарный» по духу захват флага IF:
 * сохраняем EFLAGS, снимаем прерывания, ... , возвращаем EFLAGS как был.
 * Нужен, чтобы читать 64-битный jiffies без гонки с обработчиком таймера. */
static inline void irq_disable(void) { __asm__ volatile("cli"); }
static inline void irq_enable(void)  { __asm__ volatile("sti"); }

static inline uint32_t irq_save(void)
{
    uint32_t flags;
    __asm__ volatile("pushf; pop %0; cli" : "=r"(flags) : : "memory");
    return flags;
}

static inline void irq_restore(uint32_t flags)
{
    __asm__ volatile("push %0; popf" : : "r"(flags) : "memory");
}

#endif /* REDCATOS_IRQ_H */
