/* mouse.c — PS/2-мышь на контроллере 8042: IRQ12, пакеты движения.
 *
 * ГДЕ мы живём. Мышь — «второе устройство» того же 8042, что уже
 * обслуживает клавиатуру (kbd.c). Отличия от скан-кодов ровно два:
 *   · команда мыши идёт с префиксом 0xD4 («следующий байт — ей»);
 *   · её байты приходят с IRQ12 и несут бит 5 в статусе 0x64.
 * Поэтому бит 5 проверяют ОБА обработчика (см. kbd_irq и mouse_irq):
 * контроллер один, и «чужой» байт, попав не в тот IRQ, сломал бы
 * декодирование на обе стороны.
 *
 * ИНИЦИАЛИЗАЦИЯ (все шаги с выключенными прерываниями): включаем
 * вспомогательный порт контроллера (0xA8), сбрасываем мышь в известные
 * настройки (0xF6), пробуем включить колесо («магические» частоты
 * 200/100/80 + 0xF2 → ID) и, наконец, разрешаем отчёт о движении (0xF4).
 * Каждый шаг обязан получить ACK 0xFA — значит, и шаг 4 дошёл до живой
 * мыши, и IRQ12 можно поднимать. Не ответили — мышь выключена целиком,
 * и клавиатура не замечает её отсутствия.
 *
 * ПАКЕТ: [0] признак+кнопки+знаки, [1] dx, [2] dy, [4-й байт] колесо.
 * Из пакета сразу рождается два действия: сдвиг указателя (vga_pointer)
 * и щелчок колеса — прокрутка истории терминала (vga_scroll_view).
 *
 * SIMPLIFIED: sensitivity = 1:1 (без программного масштабирования,
 * как в `impsync` настоящих драйверов); мышь без колеса работает в
 * три байта. Кнопкам назначено одно действие: ЛКМ выделяет текст
 * (§14.9 — фронты кнопки уходят в vga_sel_begin/drag/end), ПКМ/СКМ
 * по-прежнему только дорисовывают стрелку «нажатой».
 */
#include "mouse.h"
#include "kbd.h"
#include "irq.h"
#include "pic.h"
#include "port.h"
#include "kprintf.h"
#include "vga.h"

#define P_DATA     0x60
#define P_STAT     0x64

#define IRQ_MOUSE  12
#define VEC_MOUSE  (PIC_SLAVE_OFFSET + (IRQ_MOUSE - 8))   /* 44 */

#define ST_OUT_FULL 0x01    /* байт ждёт чтения в 0x60                  */
#define ST_IN_FULL  0x02    /* входной буфер занят — ждать               */
#define ST_AUX      0x20    /* байт от мыши, а не от клавиатуры          */

#define SCROLL_STEP 3       /* строк истории на один щелчок колеса       */

static int      mouse_ok;    /* прошли инициализацию, IRQ12 поднят       */
static int      wheel;       /* четырёхбайтовый протокол (есть колесо)   */
static int      pkt_n;       /* байтов текущего пакета собрано           */
static uint8_t  pkt[4];
static int      px, py;      /* указатель в пикселях                     */
static int      buttons;     /* бит0 ЛКМ, бит1 ПКМ, бит2 СКМ            */
static int      scr_w, scr_h;

/* --- очередь событий для userland (Этап 27, /dev/mouse) -------------------
 * GUI живёт поверх «замороженной» консоли и должен видеть мышь: IRQ12
 * складывает каждое разобранное движение сюда, а devfs-узел /dev/mouse
 * отдаёт события читателю (модель «пулл», как у kbd-буфера).
 * Писатель — IRQ, читатель — задача; гонки безвредны: единственных
 * потребителей — один (SIMPLIFIED: без irq_save, как и kbd-кольцо). */
#define EVQ_SIZE 64                  /* степень двойки: маска индексов    */
static struct mouse_ev evq[EVQ_SIZE];
static int ev_head;                  /* сюда пишет IRQ (след. свободный)  */
static int ev_tail;                  /* отсюда берёт читатель             */

static void ev_push(int x, int y, int btns, int dz)
{
    struct mouse_ev *e = &evq[ev_head];

    e->x = (int16_t)x;
    e->y = (int16_t)y;
    e->buttons = (uint8_t)btns;
    e->wheel = (int8_t)dz;
    ev_head = (ev_head + 1) & (EVQ_SIZE - 1);
    if (ev_head == ev_tail)          /* переполнение: выбрасываем СТАРОЕ  */
        ev_tail = (ev_tail + 1) & (EVQ_SIZE - 1);
}

static void mouse_irq(struct irq_frame *f);

/* --- низкоуровневый обмен ------------------------------------------------ */

/* Ждать, пока бит mask статуса не станет равен want. Цикл ограничен:
 * «мышь молчит» не должно превратиться в вечное ожидание на загрузке. */
static int wait_status(uint8_t mask, uint8_t want, int loops)
{
    while (loops-- > 0)
        if ((inb(P_STAT) & mask) == want)
            return 1;
    return 0;
}

/* Следующий байт из 0x60, принадлежащий МЫШИ. Клавиатурные байты,
 * попавшие в это окно, отдаём декодеру — терять нажатия нельзя даже
 * во время init (вызов идёт с прерываниями выключенными, так что гонки
 * с kbd_irq тут нет). */
static int wait_aux(uint8_t *out, int loops)
{
    while (loops-- > 0) {
        uint8_t st = inb(P_STAT);

        if (!(st & ST_OUT_FULL))
            continue;
        uint8_t b = inb(P_DATA);
        if (st & ST_AUX) {
            *out = b;
            return 1;
        }
        kbd_handle_scancode(b, NULL);   /* чужой — значит клавиатурный */
    }
    return 0;
}

/* Command byte режима контроллера: бит 0 — IRQ1 от клавиатуры, бит 1 —
 * IRQ12 от мыши. Команда 0x20 — «прочитай режим» (ответ придёт в 0x60),
 * 0x60 — «следующий байт данных — новый режим». Ответы САМОГО
 * контроллера не помечены битом 5 (в отличие от мышиных) — ждём их
 * без признака AUX, а мышиные байты в это окно выбрасываем.
 * SIMPLIFIED: нет повторов при таймауте — на живом 8042 ответ мгновенный. */
static int ctrl_mode_rw(uint8_t cmd, uint8_t *val, int write)
{
    if (!wait_status(ST_IN_FULL, 0, 65536))
        return 0;
    outb(P_STAT, cmd);

    if (write) {
        if (!wait_status(ST_IN_FULL, 0, 65536))
            return 0;
        outb(P_DATA, *val);
        return 1;
    }

    for (int i = 0; i < 65536; i++) {
        uint8_t st = inb(P_STAT);

        if (!(st & ST_OUT_FULL))
            continue;
        uint8_t b = inb(P_DATA);

        if (st & ST_AUX)
            continue;               /* мышиный байт — не тот ответ */
        *val = b;
        return 1;
    }
    return 0;
}

/* Отправить мыши один байт и дождаться ACK (0xFA). */
static int mouse_write(uint8_t b)
{
    uint8_t r;

    if (!wait_status(ST_IN_FULL, 0, 65536))
        return 0;
    outb(P_STAT, 0xD4);                 /* префикс «это мышиный байт»   */
    if (!wait_status(ST_IN_FULL, 0, 65536))
        return 0;
    outb(P_DATA, b);
    if (!wait_aux(&r, 65536))
        return 0;
    return r == 0xFA;
}

/* --- инициализация ------------------------------------------------------- */

void mouse_init(void)
{
    uint32_t flags = irq_save();
    int ok = 0;
    int w = 0, h = 0;
    uint8_t mode = 0;

    /* Command byte: ставим IRQ1 (kbd) + IRQ12 (mouse) явно. Биос мог
     * оставить бит 1 выключенным — тогда байты движения накапливаются
     * в выходном буфере 8042, прерывание не приходит, и контроллер,
     * занятый чужим байтом, перестаёт поднимать IRQ1 для клавиатуры:
     * «мышь не двигается, и после первого движения мыши ввод умирает». */
    if (ctrl_mode_rw(0x20, &mode, 0)) {
        uint8_t want = (uint8_t)(mode | 0x03);

        if (want != mode)
            ctrl_mode_rw(0x60, &want, 1);
        klog("ps2: ctrl mode %02x -> %02x", mode, want);
    } else {
        klog("ps2: ctrl mode read timeout");
    }

    /* Команда самому 8042: включить вспомогательный (второй) порт.
     * Ответа у неё нет по спецификации, но некоторые контроллеры всё же
     * отвечают 0FA — выходной буфер надо слить, иначе его мусор мы
     * примем за первый ACK. */
    if (wait_status(ST_IN_FULL, 0, 65536)) {
        outb(P_STAT, 0xA8);
        for (int i = 0; i < 1024; i++) {
            uint8_t st = inb(P_STAT);

            if (!(st & ST_OUT_FULL))
                break;
            uint8_t b = inb(P_DATA);
            if (!(st & ST_AUX))
                kbd_handle_scancode(b, NULL);
            /* мышиный мусор на этом этапе просто выбрасываем */
        }

        /* 0xF6 — настройки по умолчанию. ACK доказывает, что мышь на
         * проводе: дальше без подтверждений не идём. */
        if (mouse_write(0xF6)) {
            /* Колесо: последовательность частот 200/100/80 переводит
             * IntelliMouse в четырёхбайтовый режим, 0xF2 возвращает ID
             * устройства. Важно: mouse_write(0xF2) ПОГЛОЩАЕТ сам ACK
             * (первый байт ответа) — следующий байт и есть ID, ловить
             * здесь второй 0xFA не надо. Ошибка любого шага — просто
             * остаёмся на трёх байтах: кнопки и движение есть у любой
             * мыши. QEMU отдаёт ID 0x03 (IMPS/2) — колесо работает. */
            if (mouse_write(0xF3) && mouse_write(200) &&
                mouse_write(0xF3) && mouse_write(100) &&
                mouse_write(0xF3) && mouse_write(80) &&
                mouse_write(0xF2)) {
                uint8_t id;

                if (wait_aux(&id, 65536))
                    wheel = (id == 0x03);
            }

            /* 0xF4 — начать слать пакеты движения. С этого момента
             * появятся IRQ12 — поэтому регистрируем обработчик только
             * после успешного ACK. */
            if (mouse_write(0xF4))
                ok = 1;
        }
    }

    if (ok) {
        vga_screen_px(&w, &h);
        scr_w = w;
        scr_h = h;
        px = w / 2;                     /* стартуем в центре экрана      */
        py = h / 2;

        mouse_ok = 1;
        irq_register(VEC_MOUSE, mouse_irq);
        pic_unmask(IRQ_MOUSE);          /* каскад IRQ2 открывает pic.c  */
        vga_pointer(px, py, 0);         /* стрелка видна сразу           */
    }
    irq_restore(flags);

    if (mouse_ok)
        klog("ps2: mouse ok, %s protocol", wheel ? "wheel (4-byte)"
                                                 : "standard (3-byte)");
    else
        klog("ps2: no mouse (8042 aux port silent)");
}

/* --- пакеты движения ----------------------------------------------------- */

/* Собранный пакет → сдвиг указателя / прокрутка колесом. */
static void packet_done(void)
{
    int dx = pkt[1];
    int dy = pkt[2];
    int z = 0;

    if (pkt[0] & 0x10) dx -= 256;       /* знак X — бит 4 первого байта */
    if (pkt[0] & 0x20) dy -= 256;       /* знак Y — бит 5               */
    if (wheel) z = (int8_t)pkt[3];      /* колесо: −1 / 0 / +1          */

    /* Одноразовый след «пакет дошёл и разобран»: IRQ12, синхронизация и
     * декод в headless-тесте иначе непроверяемы (стрелку никто не видит).
     * Только COM1 (klog_serial): движение мыши не должно печатать на
     * экране НИЧЕГО — любая строка там и испортила бы консоль, и увела
     * бы вид домой. Строка появляется ровно один раз — лог чист. */
    {
        static int traced;

        if (!traced) {
            traced = 1;
            klog_serial("ps2: pointer packet dx=%d dy=%d z=%d", dx, dy, z);
        }
    }

    int old_buttons = buttons;       /* фронты ищем от предыдущего пакета  */

    buttons = pkt[0] & 7;               /* ЛКМ/ПКМ/СКМ = биты 0/1/2    */

    px += dx;
    py -= dy;                           /* в PS/2 ось Y смотрит ВВЕРХ   */
    if (px < 0) px = 0;
    if (py < 0) py = 0;
    if (px >= scr_w)  px = scr_w - 1;
    if (py >= scr_h)  py = scr_h - 1;

    /* Выделение текста (§14.9): нажатие ставит якорь ровно там, где
     * стоит указатель, движение с зажатой ЛКМ тянет конец, отпускание
     * закрепляет результат. Порядок важен: координаты уже обновлены,
     * а стрелку перерисовываем ПОСЛЕ (иначе vga_sel_* вернёт её на
     * старое место). Флаг systemconf cursor гасит и выделение — внутри
     * vga_sel_begin. */
    if ((buttons & 1) && !(old_buttons & 1))
        vga_sel_begin(px, py);
    else if ((buttons & 1) && (dx || dy))
        vga_sel_drag(px, py);
    if (!(buttons & 1) && (old_buttons & 1))
        vga_sel_end();

    vga_pointer(px, py, buttons);

    if (z) {
        /* Колесо: знак z у настоящей мыши такой же, как в QEMU, —
         * wheel-up (вверх, «от себя») = отрицательный z: Linux psmouse
         * превращает его в свой «positive = up» через -(s8)packet[3].
         * У нас без посредника: z < 0 (wheel-up) → глубже в историю,
         * z > 0 (wheel-down) → к живому выводу. Проверено на QEMU
         * (QMP input-send-event: wheel-up → back +3, wheel-down → −3).
         * Флаг systemconf cursor (§14.8) гасит только КОЛЕСО: PgUp/PgDn
         * с клавиатуры листают историю всегда. */
        if (vga_cursor_enabled())
            vga_scroll_view(z < 0 ? SCROLL_STEP : -SCROLL_STEP);
    }

    /* Событие — в очередь GUI (Этап 27): координаты и кнопки уже свежие,
     * колесо — щелчками. Консоль при заморозке молчит, но событие уходит
     * всегда: GUI читает /dev/mouse и рисует свой курсор. */
    ev_push(px, py, buttons, z);
}

void mouse_handle_byte(uint8_t b)
{
    if (!mouse_ok)
        return;

    if (pkt_n == 0) {
        if (!(b & 0x08))                /* признак «начало пакета»       */
            return;
        pkt[pkt_n++] = b;
        return;
    }

    pkt[pkt_n++] = b;
    if (pkt_n == (wheel ? 4 : 3)) {
        pkt_n = 0;
        packet_done();
    }
}

/* --- IRQ12 ---------------------------------------------------------------- */

static void mouse_irq(struct irq_frame *f)
{
    uint8_t st = inb(P_STAT);

    (void)f;
    if (!(st & ST_OUT_FULL))
        return;                          /* спурик — как в kbd_irq       */

    uint8_t b = inb(P_DATA);

    if (st & ST_AUX)
        mouse_handle_byte(b);
    else
        kbd_handle_scancode(b, NULL);    /* клавиатурный байт в «нашей»
                                          * очереди — отдаём владельцу   */
}

/* --- публичная очередь (Этап 27) ----------------------------------------- */

int mouse_ok_flag(void)
{
    return mouse_ok;
}

int mouse_pending(void)
{
    return (ev_head - ev_tail) & (EVQ_SIZE - 1);
}

int mouse_read_ev(struct mouse_ev *out, int max)
{
    int n = 0;

    while (n < max && ev_tail != ev_head) {
        out[n++] = evq[ev_tail];
        ev_tail = (ev_tail + 1) & (EVQ_SIZE - 1);
    }
    return n;
}
