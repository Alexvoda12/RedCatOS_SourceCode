/* pit.c — системный таймер: единственное «часы» этой машины.
 *
 * PIT — программируемый интервал-таймер (чип 8253/8254). Его канал 0
 * раз в настроенный интервал подаёт IRQ0. Мы считаем тики (jiffies) —
 * и получаем и аптайм для логов, и квант для будущего планировщика.
 *
 * Формула делителя: input / hz, где input = 1193182 Гц — частота
 * фиксированного кварцевого генератора PIT (1.193182 МГц — исторически
 * 1/12 цветной частоты NTSC).
 */
#include "pit.h"
#include "port.h"
#include "irq.h"
#include "pic.h"

#define PIT_CH0  0x40              /* порт данных канала 0 */
#define PIT_CMD  0x43              /* порт команд          */

/* Команда 0x36: 00 11 011 0 → канал 0, ло/байт, mode 3 (square wave).
 * Mode 3 выбираем потому, что это классический «системный тик»:
 * выход — прямоугольная волна, а не одиночный импульс. */
static volatile uint64_t jiffies = 0;

static void pit_tick(struct irq_frame *f)
{
    (void)f;                       /* кадр не нужен: инкремент — всё действие */
    jiffies++;
}

void pit_init(uint32_t hz)
{
    uint32_t divisor = PIT_INPUT_HZ / hz;

    outb(PIT_CMD, 0x36);
    outb(PIT_CH0, (uint8_t)(divisor & 0xFF));        /* младший байт        */
    outb(PIT_CH0, (uint8_t)((divisor >> 8) & 0xFF)); /* старший байт (второй
                                                        out — потому D/L=11) */

    irq_register(32, pit_tick);   /* IRQ0 → вектор 32 (0x20 после ремапа) */
    pic_unmask(0);                /* и разрешаем линию таймера             */
}

/* Атомарное чтение 64-битного счётчика: на i386 64-битное значение
 * читается двумя 32-битными операциями, и без запрета прерываний
 * обработчик IRQ0 мог бы increment'нуть середину (гонка чтения). */
uint64_t jiffies_get(void)
{
    uint32_t flags = irq_save();
    uint64_t v = jiffies;
    irq_restore(flags);
    return v;
}

uint32_t uptime_ms(void)
{
    return (uint32_t)(jiffies_get() * (1000u / PIT_HZ));
}

void wait_ms(uint32_t ms)
{
    /* «Спим» инструкцией hlt: CPU останавливается до СЛЕДУЮЩЕГО прерывания —
     * это и есть базовый idle-цикл любой ОС (на Этапе 7 на нём будет
     * висеть планировщик). */
    uint64_t target = jiffies_get() + (ms + (1000u / PIT_HZ) - 1) / (1000u / PIT_HZ);
    while (jiffies_get() < target)
        __asm__ volatile("hlt");
}
