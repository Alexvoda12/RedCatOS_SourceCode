/* pit.h — системный таймер Intel 8253/8254 (Programmable Interval Timer).
 *
 * PIT — единственный источник «времени» в системе: его IRQ0 раз в интервал
 * будит ядро, обработчик инкрементирует jiffies, от них считаются все
 * uptime-метки в логах. Частота 100 Гц — как в Linux CONFIG_HZ=100:
 * квант 10 мс, что с запасом достаточно round-robin планировщику (Этап 7).
 */
#ifndef REDCATOS_PIT_H
#define REDCATOS_PIT_H

#include "types.h"
#include "irq.h"

#define PIT_HZ 100
#define PIT_INPUT_HZ 1193182u    /* фиксированная частота генератора PIT, Гц */

void pit_init(uint32_t hz);      /* запрограммировать канал 0 + свой IRQ    */
uint64_t jiffies_get(void);      /* атомарно прочитать счётчик тиков        */
uint32_t uptime_ms(void);        /* аптайм в миллисекундах                  */
void wait_ms(uint32_t ms);       /* уснуть до следующего тика (инструкция hlt) */

#endif /* REDCATOS_PIT_H */
