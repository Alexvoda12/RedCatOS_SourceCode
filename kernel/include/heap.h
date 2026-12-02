/* heap.h — «куча» ядра: линейные блоки для kmalloc/kfree.
 *
 * Это НЕ пользовательский malloc (он появится в libc на Этапе 8) —
 * это менеджер для внутренних нужд ядра: структуры задач, буферы,
 * строки, таблицы dentry/inode и т.д.
 *
 * Устройство (см. docs §6.2): один связный список блоков, покрывающий
 * арену по возрастанию адреса; заголовок 8 байт, выравнивание payload'а 8.
 * Блок «знает» только о соседе справа (next), слева ищем обходом — так
 * код читается проще, чем двусвязный список.
 */
#ifndef REDCATOS_HEAP_H
#define REDCATOS_HEAP_H

#include "types.h"

/* Арена фиксированного размера: pmm_reserve забирает её у PMM целиком
 * при kheap_init. SIMPLIFIED: расширение арены на лету (sbrk-стиль) — TODO,
 * когда появятся нагрузки, требующие больше 1 МиБ. */
#define KHEAP_SIZE (1u << 20)

void      kheap_init(void);
void     *kmalloc(size_t n);       /* NULL при нехватке или n==0 */
void      kfree(void *p);          /* NULL игнорируется; double free = panic */
uint32_t  kheap_used(void);        /* байт payload'а под аллокации  */
uint32_t  kheap_total(void);       /* размер арены под аллокации    */
uintptr_t kheap_base(void);        /* адрес арены (для логов)        */

#endif /* REDCATOS_HEAP_H */
