/* pic.c — программный контроллер прерываний Intel 8259 (мастер + слейв).
 *
 * Физика: два чипа, к мастеру подключены IRQ0..7 (таймер, клавиатура, ...),
 * к слейву IRQ8..15. После BIOS-инициализации их векторы (0x08..0x0F,
 * 0x70..0x77) конфликтуют с исключениями CPU — ядро обязательно делает
 * ремап через последовательность команд ICW1..ICW4.
 *
 * Маска (IMR): бит = 1 → линия ЗАБЛОКИРОВАНА. Мы стартуем со всеми
 * заблокированными и открываем линии по одной, когда драйвер готов —
 * так «лишние» прерывания (например, от NIC) не убивают нас в процессе
 * разработки.
 */
#include "pic.h"
#include "port.h"

/* Порты команд/данных мастер- и слейв-контроллера. */
#define PIC_MASTER_CMD  0x20
#define PIC_MASTER_DATA 0x21
#define PIC_SLAVE_CMD   0xA0
#define PIC_SLAVE_DATA  0xA1

#define ICW1_INIT 0x11   /* бит0: есть ICW4; бит1: каскад; прочее — мусор */
#define ICW4_8086 0x01   /* режим 8086 (а не 8080) */

static uint8_t master_mask = 0xFF;
static uint8_t slave_mask  = 0xFF;

void pic_init(void)
{
    /* --- команда инициализации (ICW1) обеим микросхемам --- */
    outb(PIC_MASTER_CMD, ICW1_INIT);
    io_wait();
    outb(PIC_SLAVE_CMD, ICW1_INIT);
    io_wait();

    /* --- ICW2: смещение векторов --- */
    outb(PIC_MASTER_DATA, PIC_MASTER_OFFSET);   /* IRQ0..7  → 0x20..0x27 */
    io_wait();
    outb(PIC_SLAVE_DATA, PIC_SLAVE_OFFSET);     /* IRQ8..15 → 0x28..0x2F */
    io_wait();

    /* --- ICW3: где висит слейв (мастер: бит 2 = IRQ2) --- */
    outb(PIC_MASTER_DATA, 0x04);   /* 00000100b — слейв на линии IRQ2 */
    io_wait();
    outb(PIC_SLAVE_DATA, 0x02);    /* каскадный вход = 2              */
    io_wait();

    /* --- ICW4 --- */
    outb(PIC_MASTER_DATA, ICW4_8086);
    io_wait();
    outb(PIC_SLAVE_DATA, ICW4_8086);
    io_wait();

    /* Маскируем всё: IRQ — дело шумное, поднимаем по мере готовности. */
    outb(PIC_MASTER_DATA, master_mask);
    outb(PIC_SLAVE_DATA, slave_mask);
}

void pic_eoi(int vec)
{
    /* Слейву нужно сказать EOI иначе он не поднимет IRQ7 у мастера —
     * классическая ошибка: «прерывания 8-15 раз работают, потом молчат». */
    if (vec >= PIC_SLAVE_OFFSET)
        outb(PIC_SLAVE_CMD, 0x20);
    outb(PIC_MASTER_CMD, 0x20);
}

void pic_unmask(int irq)
{
    if (irq < 8) {
        master_mask &= (uint8_t)~(1u << irq);
        outb(PIC_MASTER_DATA, master_mask);
    } else {
        /* IRQ8..15 физически приходят от СЛЕЙВА, а слейв подключён к
         * мастеру по линии IRQ2 (ICW3). Пока бит 2 маски мастера не
         * снят, ни одно прерывание слейва до CPU не доедет — классическая
         * ловушка «обработчик IRQ12 зарегистрирован, а прерывания молчат».
         * Открываем каскад автоматически: единственный пользователь
         * линии IRQ2 — это и есть слейв. */
        master_mask &= (uint8_t)~(1u << 2);
        outb(PIC_MASTER_DATA, master_mask);

        slave_mask &= (uint8_t)~(1u << (irq - 8));
        outb(PIC_SLAVE_DATA, slave_mask);
    }
}

void pic_mask(int irq)
{
    if (irq < 8) {
        master_mask |= (uint8_t)(1u << irq);
        outb(PIC_MASTER_DATA, master_mask);
    } else {
        slave_mask |= (uint8_t)(1u << (irq - 8));
        outb(PIC_SLAVE_DATA, slave_mask);
    }
}
