/* heap.c — реализация kmalloc/kfree (first-fit + split + слияние).
 *
 * Три операции, на которых держится весь алгоритм:
 *
 *   kmalloc(n): идём по списку с головы (first-fit) до первого свободного
 *       блока не меньше нужного; если «лишнее» >= MIN_BLOCK — режем блок
 *       пополам (split), иначе отдаём целиком (фрагмент меньше заголовка
 *       некуда вставить — экономнее придержать).
 *
 *   kfree(p): снимаем флаг USED, затем слияние вперёд (проверяем адресную
 *       смежность!) и назад (prev не храним → ищем с головы, O(n) — честно
 *       помечено в коде; оптимизация — двусвязный список, TODO).
 *
 *   рост арены: пока НЕ реализован — kheap_init резервирует KHEAP_SIZE
 *       у PMM, исчерпание возвращает NULL (TODO: sbrk-style расширение).
 *
 * Почему first-fit, а не best-fit: на учебных нагрузках разница незаметна,
 * а first-fit не требует второго прохода «до конца» и быстрее освобождает
 * начало списка после kfree.
 */
#include "heap.h"
#include "pmm.h"
#include "kprintf.h"
#include "kpanic.h"

/* Внешний символ из kernel.ld. */
extern char __kernel_end[];

#define HDR_SIZE  8u                 /* uint32_t size + struct heap_block* next */
#define USED_BIT  0x1u               /* бит0 в size = «блок занят» */
#define ALIGNMENT 8u                 /* payload кратен 8 */
#define MIN_BLOCK (HDR_SIZE + 8u)    /* блок меньше этого не делим */

struct heap_block {
    uint32_t size;             /* размер payload'а (+ USED_BIT)  */
    struct heap_block *next;   /* следующий блок по адресу       */
};

static struct heap_block *heap_head;
static uintptr_t heap_base_addr;
static uint32_t used_bytes;

/* --- журнал последних освобождений ---------------------------------------
 * «double free of 0x11e620» сам по себе бесполезен: неизвестно, КТО снял
 * этот блок в ПЕРВЫЙ раз. Полный стек хранить дорого и не нужно — хватает
 * кольца из 16 пар «(адрес, вызвавший kfree)»: адрес возврата берётся
 * __builtin_return_address(0) прямо в kfree, поэтому кадровые указатели
 * для этого не требуются. Паника печатает всё кольцо — этого обычно
 * хватает, чтобы найти виновника по nm/kernel.elf. */
#define FREE_LOG_N 16
static struct { uintptr_t ptr; uintptr_t from; } free_log[FREE_LOG_N];
static int free_log_i;

static void free_log_dump(void)
{
    for (int i = 0; i < FREE_LOG_N; i++) {
        int k = (free_log_i + i) % FREE_LOG_N;   /* от старых к новым */
        if (free_log[k].ptr)
            klog("heap: freed %08x by %08x",
                 (uint32_t)free_log[k].ptr, (uint32_t)free_log[k].from);
    }
}

static inline void *payload_of(struct heap_block *b) { return (char *)b + HDR_SIZE; }
static inline struct heap_block *block_of(void *p)   { return (struct heap_block *)((char *)p - HDR_SIZE); }
static inline uint32_t block_size(struct heap_block *b) { return b->size & ~USED_BIT; }
static inline int block_used(struct heap_block *b)   { return (b->size & USED_BIT) != 0; }

void kheap_init(void)
{
    /* Арена идёт сразу за образом ядра. pmm_reserve помечает её занятой,
     * чтобы аллокаторы физпамяти не выдали её «второму владельцу» —
     * у кучи свои правила распределения. */
    heap_base_addr = align_up((uintptr_t)__kernel_end, ALIGNMENT);
    pmm_reserve(heap_base_addr, heap_base_addr + KHEAP_SIZE);

    /* Вся арена — один огромный свободный блок (lazy: split при первом
     * kmalloc, как в настоящих allocator'ах). */
    struct heap_block *first = (struct heap_block *)heap_base_addr;
    first->size = (uint32_t)(KHEAP_SIZE - HDR_SIZE);   /* свободный: USED=0 */
    first->next = NULL;

    heap_head = first;
    used_bytes = 0;
}

void *kmalloc(size_t n)
{
    if (n == 0)
        return NULL;

    /* Округление вверх до 8: и выравнивание payload'а, и минимальная
     * полезная единица — иначе соседние блоки рассинхронизируются. */
    uint32_t need = align_up((uint32_t)n, ALIGNMENT);

    for (struct heap_block *b = heap_head; b; b = b->next) {
        if (block_used(b))
            continue;
        uint32_t sz = block_size(b);
        if (sz < need)
            continue;

        if (sz >= need + MIN_BLOCK) {
            /* split: новый заголовок сразу за отданным payload'ом. */
            struct heap_block *nb =
                (struct heap_block *)((char *)payload_of(b) + need);
            nb->size = sz - need - HDR_SIZE;   /* остаток — свободный */
            nb->next = b->next;
            b->next = nb;
            b->size = need | USED_BIT;
        } else {
            b->size = sz | USED_BIT;           /* отдаём целиком (остаток < MIN) */
        }

        used_bytes += block_size(b);
        return payload_of(b);
    }

    return NULL;   /* арена исчерпана — TODO: расширение через pmm_alloc */
}

void kfree(void *p)
{
    if (!p)
        return;

    /* Фиксируем КАЖДЫЙ вызов до проверок: иначе в кольце не окажется
     * именно подозреваемого — а он-то нам и нужен (см. free_log). */
    free_log[free_log_i].ptr  = (uintptr_t)p;
    free_log[free_log_i].from = (uintptr_t)__builtin_return_address(0);
    free_log_i = (free_log_i + 1) % FREE_LOG_N;

    struct heap_block *b = block_of(p);
    if (!block_used(b)) {
        free_log_dump();                /* кто освобождал недавно — по адресам */
        panic("kfree: double free of %p", p);   /* уже свободен = баг вызывающего */
    }
    if ((uintptr_t)b < heap_base_addr ||
        (uintptr_t)b >= heap_base_addr + KHEAP_SIZE)
        panic("kfree: pointer %p outside heap arena", p);

    used_bytes -= block_size(b);
    b->size = block_size(b);              /* снимаем USED */

    /* Слияние вперёд: пока следующий свободен и адресно смежен
     * (проверка смежности обязана быть: «свободный сосед справа» может
     * лежать в другой части арены!). */
    while (b->next && !block_used(b->next) &&
           (char *)payload_of(b) + block_size(b) == (char *)b->next) {
        struct heap_block *nx = b->next;
        b->size = block_size(b) + HDR_SIZE + block_size(nx);
        b->next = nx->next;
    }

    /* Слияние назад: prev не хранится — ищем с головы, пока не найдём
     * чей next == b. O(n), зато структура проще на одно поле.
     * TODO: двусвязный список, если профилирование покажет важность. */
    for (struct heap_block *pr = heap_head; pr; pr = pr->next) {
        if (pr->next == b && !block_used(pr) &&
            (char *)payload_of(pr) + block_size(pr) == (char *)b) {
            pr->size = block_size(pr) + HDR_SIZE + block_size(b);
            pr->next = b->next;
            break;
        }
    }
}

uint32_t  kheap_used(void)   { return used_bytes; }
uint32_t  kheap_total(void)  { return (uint32_t)(KHEAP_SIZE - HDR_SIZE); }
uintptr_t kheap_base(void)   { return heap_base_addr; }
