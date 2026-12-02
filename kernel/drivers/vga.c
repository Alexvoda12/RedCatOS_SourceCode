/* vga.c — видеовыход RedCatOS: ОДНА консоль, ДВА бэкенда.
 *
 * До «уровня 2» всё умещалось в текстовом режиме: клетка 8×16, 80×25,
 * символ лежит в 0xB8000 в двух байтах [символ][атрибут] и рисует его
 * сама карта. С VBE пикселей стало больше, а букв меньше — их рисует
 * теперь ядро (см. fb.c и font.c).
 *
 * Чтобы об этом не узнали ни tty, ни kprintf, ни программы, состояние
 * консоли — курсор, атрибут, прокрутка, разбор UTF-8 — оставлено здесь,
 * а «куда рисовать» спрятано за три поклеточные операции:
 *
 *     backend_put()    — поставить символ в клетку (x, y)
 *     backend_fill()   — залить прямоугольник клеток
 *     backend_scroll() — сдвинуть экран вверх на строку
 *
 * в текстовом режиме они пишут в VRAM, в графическом — вызывают fb.
 * Курсор тоже общий по смыслу: в текстовом режиме его двигает CRTC
 * (аппаратный, мигает сам), в графическом он программный — подчёркивание,
 * которое fb рисует и стирает, восстанавливая клетку из теневого буфера.
 *
 * UTF-8 разбираем здесь же, а не в tty: серийный лог должен получить
 * ИСХОДНЫЕ байты (тесты гоняют по ним grep), а экран — символы.
 * Побочный продукт: арт в CP437 (байты 0xDB/0xDF/0xDC) и арт в UTF-8
 * обслуживает один и тот же поток — см. utf8_push().
 *
 * ПОВЕРХ клеток лежат два «оверлея»: курсор текста (подчёркивание) и
 * указатель мыши (стрелка, docs §14). Оба рисуются и убираются по заказу,
 * а публичные операции между собой держат прерывания выключенными
 * (irq_save): иначе IRQ12 мыши мог бы нарисовать стрелку посреди
 * перерисовки строки и оставить на экране мусор.
 *
 * История прокрутки: строки, уехавшие вверх, складываются в кольцевой
 * буфер, и PgUp/PgDn/колесо мыши показывают его вместо живого экрана
 * (vga_scroll_view). Любая новая строка вывода возвращает вид обратно —
 * как в обычном терминале.
 *
 * SIMPLIFIED: курсор не мигает в графическом режиме; разбор UTF-8 не
 * проверяет длины/перегрузки (мусор уйдёт в font_lookup → рамка).
 */
#include "vga.h"
#include "fb.h"
#include "font.h"
#include "port.h"
#include "string.h"
#include "irq.h"       /* irq_save/irq_restore: оверлеи не пересекаются с IRQ */
#include "kprintf.h"   /* klog о прокрутке (строка уходит и в COM1)          */
#include "syscall.h"   /* EBUSY — возврат vga_screen_freeze (Этап 27)        */

#define VGA_CRTC_INDEX 0x3D4
#define VGA_CRTC_DATA  0x3D5

static int      cursor_x;
static int      cursor_y;
static int      cols = VGA_WIDTH;    /* сетка клеток: 80×25 в текстовом */
static int      rows = VGA_HEIGHT;   /* и столько, сколько дал fb       */
static uint8_t  text_attr = 0x07;    /* серый на чёрном                 */
static int      gfx;                 /* 1 = рисуем в кадровый буфер     */
static int      cursor_shown;        /* курсор сейчас на экране         */

/* «Заморозка» экрана под GUI (Этап 27): пока screen_frozen, экран консоли
 * не показывает НИЧЕГО — стрелку, выделение, листание колесом, а пиксельный
 * слой заперт в fb_freeze. Состояние консоли при этом живёт (вывод идёт в
 * тень fb и serial), поэтому разморозка = view_redraw, а не откат.
 * frozen_pid — кто запер: смерть этой задачи размораживает экран сама
 * (task_exit → vga_screen_unfreeze_pid), иначе консоль осталась бы
 * чёрной навсегда. */
static int      screen_frozen;
static int      frozen_pid;

/* ===== История прокрутки (docs §14) =====================================
 * Кольцевой буфер строк, уехавших с экрана. Каждый scroll() перед сдвигом
 * кладёт сюда верхнюю строку (hist_push). view_back — отступ от живого
 * верха: 0 = на экране «настоящее время», N > 0 = показаны N строк истории
 * и живой экран ниже них. Кольцо полное (hist_count == SCROLLBACK_LINES) —
 * самая старая строка просто вытесняется; «прокрутить в прошлое дальше»
 * нельзя — и не нужно: это ровно то, что делают настоящие терминалы. */
#define SCROLLBACK_LINES 128

static uint32_t hist[SCROLLBACK_LINES][FB_MAX_COLS]; /* [атрибут][cp] */
static int hist_head;            /* слот, куда уйдёт следующая строка   */
static int hist_count;           /* сколько строк в кольце валидно       */
static int hist_total;           /* сколько строк УЕХАЛО в историю всего:
                                  * монотонный счётчик, не режется на 128.
                                  * От него считаются абсолютные строки
                                  * выделения (§14.9): пока строка в
                                  * кольце, её номер стабилен при любом
                                  * скролле и выводе. hist_count — только
                                  * «сколько валидно в кольце» (для view). */
static int view_back;            /* текущий отступ (0 = живой вывод)     */
static int view_busy;            /* время прокрутки: в экран не пишем    */

/* Живое содержимое текстового режима — зеркало VRAM, которого НЕ видит
 * view_redraw. В текстовом режиме VRAM — и дисплей, и хранилище сразу,
 * поэтому композиция «история поверх» перезаписывала бы живые клетки:
 * после «колесо вверх → колесо вниз» арт и приглашение оказывались бы
 * заменены мусором (обратная связь: живые строки читались из уже
 * переписанных клеток). Теперь магазин separate: пишут в него только
 * backend_put/fill/scroll, а view_redraw рисует мимо (backend_present).
 * В графическом режиме такая тень уже есть — её ведёт fb.c. */
static uint16_t tstore[FB_MAX_ROWS][FB_MAX_COLS];

/* ===== Указатель мыши (оверлей №2) =====================================
 * Положение — в пикселях (в текстовом режиме «виртуальных»: клетка
 * считается 8×16). Отрисовка живёт в бэкенде: fb_pointer_* в графическом,
 * сохранённая клетка 0xB8000 — в текстовом. */
static int ptr_shown;
static int ptr_x, ptr_y;
static int ptr_btn;
/* systemconf cursor: общий выключатель «стрелка + колесо». Держим его
 * тут же, потому что гасить стрелку умеет только этот файл (pointer_off,
 * да и все пути показа идут через pointer_on). */
static int cursor_feat = 1;
static int ptr_cell_x, ptr_cell_y;      /* текстовый режим: клетка под ним */
static uint16_t ptr_cell_saved;         /* и её исходное содержимое        */

/* Состояние разбора UTF-8: сколько байт собрали и что из них складываем */
static struct {
    uint8_t  have;                   /* байт последовательности уже взято */
    uint8_t  need;                   /* сколько их всего                  */
    uint8_t  lead;                   /* лид-байт (на случай CP437-фолбэка) */
    uint32_t cp;                     /* накопленная кодовая точка         */
} u8;

static void cursor_hide(void);
static void cursor_show(void);
static void sel_paint(void);            /* выделение рисуем после клеток */

/* ===== Бэкенды ========================================================== */

static void backend_put(int x, int y, uint32_t cp, uint8_t attr)
{
    if (gfx) {
        fb_put_cell(x, y, cp, attr);
        return;
    }

    /* Текстовый режим: байт в клетку. Символа нет в CP437 — рисуем «?»;
     * широкий символ занимает вторую клетку пробелом, чтобы колонки
     * не «съезжали» (в текстовом режиме глифа для него нет).
     * Каждая запись дублируется в tstore — живое содержимое, которое
     * view_redraw показывает мимо (см. backend_present). */
    uint16_t *vram = VGA_MEMORY;
    uint8_t b = font_cp437_rev(cp);
    uint16_t w = (uint16_t)((attr << 8) | (b ? b : (uint8_t)'?'));
    uint16_t w2 = (uint16_t)((attr << 8) | ' ');

    tstore[y][x] = w;
    vram[y * cols + x] = w;
    if (font_cells(cp) == 2 && x + 1 < cols) {
        tstore[y][x + 1] = w2;
        vram[y * cols + x + 1] = w2;
    }
}

static void backend_fill(int x, int y, int w, int h, uint8_t attr)
{
    if (gfx) {
        fb_fill_cells(x, y, w, h, attr);
        return;
    }

    uint16_t *vram = VGA_MEMORY;
    uint16_t blank = (uint16_t)((attr << 8) | ' ');

    for (int j = y; j < y + h; j++)
        for (int i = x; i < x + w; i++) {
            tstore[j][i] = blank;       /* живое содержимое + дисплей */
            vram[j * cols + i] = blank;
        }
}

static void backend_scroll(void)
{
    if (gfx) {
        fb_scroll_row(text_attr);
        return;
    }

    /* Сдвигаем всё на строку вверх: переносим (rows-1) строк — и в VRAM,
     * и в живое зеркало tstore (stride массива, а не cols). */
    uint16_t *vram = VGA_MEMORY;
    uint16_t blank = (uint16_t)((text_attr << 8) | ' ');

    memmove(vram, vram + cols, (size_t)(rows - 1) * cols * sizeof(uint16_t));
    for (int x = 0; x < cols; x++)
        vram[(rows - 1) * cols + x] = blank;

    memmove(tstore[0], tstore[1],
            (size_t)(rows - 1) * FB_MAX_COLS * sizeof(uint16_t));
    for (int x = 0; x < cols; x++)
        tstore[rows - 1][x] = blank;
}

/* Прочитать живую клетку экрана в том же формате, что CELL_PACK в fb.c:
 * [атрибут:24..31][кодовая точка: 0..23]. История прокрутки сохраняет
 * верхнюю строку через backend_get ПЕРЕД сдвигом — после backend_scroll
 * старых данных в живом магазине уже нет. Читаем всегда магазин
 * (тень fb / tstore), а не то, что сейчас нарисовано: во время
 * просмотра истории на дисплее лежит композиция. */
static uint32_t backend_get(int x, int y)
{
    if (gfx)
        return fb_get_cell(x, y);

    uint16_t w = tstore[y][x];
    uint32_t cp = font_cp437((uint8_t)(w & 0xFF));   /* байт CP437 → cp */

    return ((uint32_t)(w >> 8) << 24) | (cp & 0xFFFFFFu);
}

/* ===== Курсор =========================================================== */

static void update_hw_cursor(void)
{
    uint16_t pos = (uint16_t)(cursor_y * cols + cursor_x);

    outb(VGA_CRTC_INDEX, 0x0F);               /* регистр «cursor location low»  */
    outb(VGA_CRTC_DATA, (uint8_t)(pos & 0xFF));
    outb(VGA_CRTC_INDEX, 0x0E);               /* и «high»                       */
    outb(VGA_CRTC_DATA, (uint8_t)((pos >> 8) & 0xFF));
}

/* Убрать курсор: в текстовом режиме он и не портил клетку (аппаратный),
 * в графическом — восстанавливаем содержимое клетки из тени. */
static void cursor_hide(void)
{
    if (!cursor_shown)
        return;
    cursor_shown = 0;
    if (gfx)
        fb_cursor_hide(cursor_x, cursor_y);
}

static void cursor_show(void)
{
    if (cursor_shown)
        cursor_hide();

    cursor_shown = 1;
    if (gfx)
        fb_cursor_show(cursor_x, cursor_y);
    else
        update_hw_cursor();
}

/* ===== Прокрутка ======================================================== */

/* Уходящая вверх строка попадает в историю — но ТОЛЬКО когда живём при
 * полном view_back: экран в этот момент показывает живые клетки (см.
 * screen_sync: любой вывод сначала возвращает вид домой). Поэтому в
 * hist всегда лежат именно строки, а не куски «показанной» истории. */
static void hist_push(void)
{
    for (int x = 0; x < cols; x++)
        hist[hist_head][x] = backend_get(x, 0);
    /* Хвост ряда за cols не читаем — view_redraw ходит только по cols. */

    hist_head = (hist_head + 1) % SCROLLBACK_LINES;
    if (hist_count < SCROLLBACK_LINES)
        hist_count++;
    hist_total++;
}

static void scroll(void)
{
    hist_push();
    backend_scroll();
    if (cursor_y > 0)
        cursor_y--;
}

/* ===== Указатель мыши (оверлей) ========================================= */

/* Убрать стрелку: вернуть сохранённый фон. Вызывается перед ЛЮБОЙ
 * операцией, трогающей клетки/пиксели — иначе стрелка осталась бы
 * «запечённой» в перерисованной строке. */
static void pointer_off(void)
{
    if (!ptr_shown)
        return;
    ptr_shown = 0;

    if (gfx) {
        fb_pointer_hide();
    } else {
        VGA_MEMORY[ptr_cell_y * cols + ptr_cell_x] = ptr_cell_saved;
    }
}

/* Поставить стрелку обратно (на то же место). pointer_on после pointer_off
 * — это перерисовка; без пары она просто рисует в первый раз. Выключенный
 * systemconf cursor запрещает показ: сюда уходят и первый показ, и все
 * перерисовки после вывода/скролла — стрелка не всплывёт сама. */
static void pointer_on(void)
{
    if (!cursor_feat || ptr_shown)
        return;
    if (screen_frozen)              /* GUI ведёт свой курсор (Этап 27)    */
        return;
    ptr_shown = 1;

    if (gfx) {
        fb_pointer_show(ptr_x, ptr_y, ptr_btn);
        return;
    }

    /* Текстовый режим: пикселей нет — инвертируем клетку под указателем.
     * Показ содержимого под стрелкой — это save/restore одного слова VRAM. */
    int cx = ptr_x / FONT_NARROW;
    int cy = ptr_y / FONT_H;

    if (cx < 0) cx = 0;
    if (cy < 0) cy = 0;
    if (cx >= cols) cx = cols - 1;
    if (cy >= rows) cy = rows - 1;

    uint16_t cell = VGA_MEMORY[cy * cols + cx];
    uint8_t a = (uint8_t)(cell >> 8);

    ptr_cell_x = cx;
    ptr_cell_y = cy;
    ptr_cell_saved = cell;
    VGA_MEMORY[cy * cols + cx] =
        (uint16_t)(((uint8_t)((a << 4) | (a >> 4)) << 8) | 0xDB); /* █ */
}

/* ===== Вид: живой экран против истории ================================== */

/* Показать клетку на экране, НЕ меняя живое содержимое (тень fb /
 * tstore). Композиция «история сверху, живые клетки ниже» — это только
 * картинка: писать её в магазин нельзя, иначе live-строки, которые
 * читаем со сдвигом `r - view_back`, оказывались бы в следующей
 * перерисовке взяты из уже переписанных клеток — и мусор размножался
 * бы сам на себе (баг «после колеса вверх-вниз пропал арт»). */
static void backend_present(int x, int y, uint32_t cell)
{
    uint32_t cp = cell & 0xFFFFFFu;
    uint8_t attr = (uint8_t)(cell >> 24);

    if (gfx) {
        fb_present_cell(x, y, cp, attr);
        return;
    }

    uint8_t b = font_cp437_rev(cp);

    VGA_MEMORY[y * cols + x] =
        (uint16_t)((attr << 8) | (b ? b : (uint8_t)'?'));
}

/* Перерисовать весь экран из текущего состояния: view_back строк истории
 * сверху (самая новая — ближе к живому), ниже — живые клетки магазина.
 * Рисуем через backend_present — магазин не трогаем.
 * Широкие символы: правая половина хранится как cp == 0 и отдельно не
 * рисуется — её дорисует левая (fb_put_cell/fb_present_cell пишут обе
 * клетки пикселей сами). */
static void view_redraw(void)
{
    cursor_hide();

    for (int r = 0; r < rows; r++) {
        int back = view_back - r;       /* >0 — строка истории над живым */

        for (int x = 0; x < cols; x++) {
            uint32_t cell;

            if (back > 0) {
                int idx = (hist_head - back + SCROLLBACK_LINES * 2)
                          % SCROLLBACK_LINES;   /* back=1 → самая новая */
                cell = hist[idx][x];
            } else {
                cell = backend_get(x, r - view_back);
            }

            if ((cell & 0xFFFFFFu) == 0 && x > 0)
                continue;               /* правая половина широкого      */
            backend_present(x, r, cell);
        }
    }

    /* Выделение живёт поверх композиции — repaint после каждого
     * полного перерисования (колесо, вывод из-под истории, §14.9). */
    sel_paint();

    if (view_back == 0)
        cursor_show();                  /* в истории курсор прячем       */
}

/* Новый вывод из-под истории → вид возвращается к живому экрану. Именно
 * так устроены обычные терминалы: любая активность будит «настоящее
 * время», и читатель истории сам решает, что ему делать. Сам факт
 * возврата логируем (для headless-тестов это единственный след), но
 * под флагом view_busy: экран уже перерисован выше, а klog не должен
 * лезть в клетки посреди внешней операции — в COM1 строка при этом
 * уходит полностью. */
static void screen_sync(void)
{
    if (view_back) {
        view_back = 0;
        view_redraw();

        view_busy = 1;
        klog("console: scroll view back 0/%d lines (output resumed)",
             hist_count);
        view_busy = 0;
    }
}

/* ===== Выделение текста мышью (docs §14.9) ==============================
 *
 * Нажатие ЛКМ ставит якорь, движение с зажатой кнопкой тянет конец,
 * после отпускания выделение ОСТАЁТСЯ на экране. Координаты хранятся
 * абсолютными (строка в нумерации истории + колонка), а не экранными:
 *
 *     abs = hist_total - view_back + row
 *
 * Тогда выделение само переживает и прокрутку колесом (view_back
 * меняется — строка ездит по экрану, но остаётся СВОЕЙ), и новый
 * вывод строки в историю (hist_total растёт вместе с текстом). Живые
 * клетки при этом всегда читаются из магазина (cell_at), а рисуется
 * инверсия только «картинкой» через backend_present — как view_redraw,
 * магазин (tstore / тень fb) не трогаем. Ctrl+C забирает текст через
 * vga_sel_copy (kbd.c); любой новый вывод снимает выделение. */
static int sel_have;             /* диапазон задан (может быть пустым)   */
static int sel_drag;             /* ЛКМ зажата — тянем конец             */
static int sel_al, sel_ac;       /* якорь: абсолютная строка и колонка   */
static int sel_bl, sel_bc;       /* конец (нормализация — в sel_range)   */
static int sel_phave;            /* есть зона на экране с инверсией      */
static int sel_pl, sel_pc;       /* её отрисованный диапазон (для        */
static int sel_ql, sel_qc;       /* возврата атрибутов при перерисовке)  */

/* Клетка по АБСОЛЮТНОЙ строке — независимо от того, что сейчас показано:
 * история читается из кольца, живая часть — из магазина. Вытесненная из
 * кольца строка отдаёт пробел (копировать её уже нечего). */
static uint32_t cell_at(int abs, int x)
{
    if (abs < hist_total) {
        int back = hist_total - abs;       /* 1 = самая новая история */
        int idx;

        if (back > hist_count)
            return ((uint32_t)0x07u << 24) | 0x20u;   /* вытеснена */
        idx = (hist_head - back + SCROLLBACK_LINES * 2) % SCROLLBACK_LINES;
        return hist[idx][x];
    }
    return backend_get(x, abs - hist_total);
}

/* Диапазон в порядке «от меньшего к большему»: тянем вверх — якорь
 * окажется после конца, сравниваем строку, затем колонку. */
static void sel_range(int *al, int *ac, int *bl, int *bc)
{
    if (sel_al < sel_bl || (sel_al == sel_bl && sel_ac <= sel_bc)) {
        *al = sel_al; *ac = sel_ac; *bl = sel_bl; *bc = sel_bc;
    } else {
        *al = sel_bl; *ac = sel_bc; *bl = sel_al; *bc = sel_ac;
    }
}

static int sel_empty(void)
{
    return sel_al == sel_bl && sel_ac == sel_bc;
}

/* Вернуть клеткам ПОСЛЕДНЕЙ отрисовки их исходные атрибуты. Содержимое
 * читаем через cell_at заново: если строка за это время изменилась, на
 * экран уйдёт уже новый текст и как раз без инверсии — это и нужно. */
static void sel_repaint_plain(void)
{
    if (!sel_phave)
        return;
    sel_phave = 0;

    for (int abs = sel_pl; abs <= sel_ql; abs++) {
        int r = abs - (hist_total - view_back);   /* строка экрана */
        int x0, x1;

        if (r < 0 || r >= rows)
            continue;                     /* строки нет на экране — не рисуем */
        x0 = (abs == sel_pl) ? sel_pc : 0;
        x1 = (abs == sel_ql) ? sel_qc : cols - 1;
        for (int x = x0; x <= x1; x++) {
            uint32_t cell = cell_at(abs, x);
            if ((cell & 0xFFFFFFu) == 0 && x > 0)
                continue;                 /* правая половина широкого        */
            backend_present(x, r, cell);
        }
    }
}

/* Показать выделение: сначала убрать старую инверсию (диапазон мог
 * съесть/вырасти при перетаскивании), потом нарисовать текущий. */
static void sel_paint(void)
{
    int al, ac, bl, bc, r;

    sel_repaint_plain();
    if (!sel_have || sel_empty())
        return;

    sel_range(&al, &ac, &bl, &bc);
    for (r = 0; r < rows; r++) {
        int abs = hist_total - view_back + r;
        int x0, x1;

        if (abs < al || abs > bl)
            continue;
        x0 = (abs == al) ? ac : 0;
        x1 = (abs == bl) ? bc : cols - 1;
        for (int x = x0; x <= x1; x++) {
            uint32_t cell = cell_at(abs, x);
            uint8_t a;
            uint8_t inv;

            if ((cell & 0xFFFFFFu) == 0 && x > 0)
                continue;                 /* правая половина широкого        */
            a = (uint8_t)(cell >> 24);
            inv = (uint8_t)((a << 4) | (a >> 4));   /* инверсия тетрад — */
            backend_present(x, r, ((uint32_t)inv << 24) | (cell & 0xFFFFFFu));
        }
    }

    sel_phave = 1;                        /* помним, что именно инвертировали */
    sel_pl = al; sel_pc = ac;
    sel_ql = bl; sel_qc = bc;
}

/* Снять выделение: вернуть атрибуты и обнулить состояние. Внутренняя —
 * зовётся уже внутри irq_save-обёртки публичной операции. */
static void sel_reset(void)
{
    sel_repaint_plain();
    sel_have = 0;
    sel_drag = 0;
}

/* Пиксели → клетки экрана (то же делает pointer_on для стрелки). */
static void sel_pixel_to_cell(int x, int y, int *cx, int *cy)
{
    *cx = x / FONT_NARROW;
    *cy = y / FONT_H;
    if (*cx < 0) *cx = 0;
    if (*cy < 0) *cy = 0;
    if (*cx >= cols) *cx = cols - 1;
    if (*cy >= rows) *cy = rows - 1;
}

/* ===== Разбор UTF-8 ===================================================== */

/* Возвращает число кодовых точек для одного входного байта:
 *   0 — последовательность ещё не закончена (рисовать нечего);
 *   1 — обычный случай;
 *   2 — лид-байт оказался одиночным байтом CP437, и следующий байт
 *       нужно разобрать прямо сейчас (иначе он бы потерялся).
 *
 * Смешанная нагрузка здесь неспроста: логотип набран байтами CP437
 * (0xDB = █, 0xDF = ▀, 0xDC = ▄), а кот — UTF-8 (＞ = EF BC 9E).
 * Байт 0xDB — это валидный лид 2-байтовой последовательности, поэтому
 * до тех пор, пока не видно продолжения, мы ждём; продолжение так и не
 * пришло — значит, это CP437, и мы разваливаемся обратно в байт. */
static int utf8_start(uint8_t b)
{
    if (b < 0xC0 || b > 0xF7)
        return 0;

    u8.lead = b;
    u8.need = (b >= 0xF0) ? 4 : (b >= 0xE0) ? 3 : 2;
    u8.cp = (u8.need == 4) ? (b & 0x07u) : (u8.need == 3) ? (b & 0x0Fu)
                                                          : (b & 0x1Fu);
    u8.have = 1;
    return 1;
}

static int utf8_push(uint8_t b, uint32_t *out)
{
    if (u8.have == 0) {
        if (b < 0x80) {
            out[0] = b;
            return 1;
        }
        if (utf8_start(b))
            return 0;                      /* ждём продолжения */
        out[0] = font_cp437(b);            /* одиночный 0x80..0xBF */
        return 1;
    }

    if ((b & 0xC0) == 0x80) {              /* продолжение — накапливаем */
        u8.cp = (u8.cp << 6) | (b & 0x3Fu);
        if (++u8.have < u8.need)
            return 0;
        u8.have = 0;
        out[0] = u8.cp;
        return 1;
    }

    /* Продолжения нет: лид был байтом CP437 (логотип), а текущий байт
     * начинает новый символ — отдаём оба, ничего не теряя. */
    u8.have = 0;
    out[0] = font_cp437(u8.lead);
    if (utf8_start(b))
        return 1;
    out[1] = (b < 0x80) ? b : font_cp437(b);
    return 2;
}

/* ===== Вывод ============================================================ */

static void put_codepoint(uint32_t cp)
{
    int cells;

    cursor_hide();

    switch (cp) {
    case '\n':
        cursor_x = 0;
        cursor_y++;
        break;
    case '\r':
        cursor_x = 0;
        break;
    case '\b':
        if (cursor_x > 0)
            cursor_x--;
        break;
    case '\t':
        cursor_x = (cursor_x + 8) & ~7;     /* табуляция каждые 8 колонок */
        break;
    default:
        if (cp < 0x20 || cp == 0x7F)
            break;                          /* управляющие не рисуем      */

        cells = font_cells(cp);
        if (cursor_x + cells > cols) {      /* широкий впритык → перенос  */
            cursor_x = 0;
            cursor_y++;
        }
        backend_put(cursor_x, cursor_y, cp, text_attr);
        cursor_x += cells;
        break;
    }

    if (cursor_x >= cols) {                 /* перенос строки             */
        cursor_x = 0;
        cursor_y++;
    }
    if (cursor_y >= rows)
        scroll();

    cursor_show();
}

/* ===== Публичный интерфейс (его ждут tty.c и kprintf.c) ================ */

/* Общий каркас публичной операции: прерывания выключены (иначе IRQ12
 * мыши нарисует стрелку посреди работы с клетками), стрелка убрана (её
 * пиксели не должны попасть в «фон» перерисовки), вид синхронизирован
 * (вывод из-под истории вернул бы живой экран). После — всё обратно. */

void vga_clear(void)
{
    uint32_t flags = irq_save();

    pointer_off();
    screen_sync();
    cursor_hide();
    backend_fill(0, 0, cols, rows, text_attr);
    cursor_x = cursor_y = 0;
    sel_have = sel_drag = sel_phave = 0;  /* экран чист — и выделения нет */
    cursor_show();
    pointer_on();
    irq_restore(flags);
}

void vga_init(void)
{
    gfx = fb_active();
    cols = gfx ? fb_cols() : VGA_WIDTH;
    rows = gfx ? fb_rows() : VGA_HEIGHT;

    hist_head = hist_count = view_back = view_busy = 0;
    hist_total = 0;
    sel_have = sel_drag = sel_phave = 0;

    if (!gfx) {
        /* Включение мигания курсора:
         *   0x0A: bit5=0 → blink разрешён, скан-строки начала 0..5;
         *   0x0B: конец — 7 (курсор толщиной в 2 строки, как в консоли
         *   Linux). В графическом режиме CRTC трогать нельзя — режим
         *   уже переключён, и эти регистры значат уже другое. */
        outb(VGA_CRTC_INDEX, 0x0A);
        outb(VGA_CRTC_DATA, 0x06);
        outb(VGA_CRTC_INDEX, 0x0B);
        outb(VGA_CRTC_DATA, 0x07);
    }

    vga_clear();
    klog("console: %dx%d cells, scrollback %d lines",
         cols, rows, SCROLLBACK_LINES);
}

void vga_set_attr(uint8_t attr)
{
    text_attr = attr;
}

uint8_t vga_get_attr(void)
{
    return text_attr;
}

void vga_set_cursor(int x, int y)
{
    uint32_t flags = irq_save();

    pointer_off();
    screen_sync();

    /* Ограничиваем координаты: дальше идёт обращение к теневому буферу,
     * а вызывающий код (CSI-разбор) мог прислать что угодно. */
    if (x < 0) x = 0;
    if (y < 0) y = 0;
    if (x >= cols) x = cols - 1;
    if (y >= rows) y = rows - 1;

    cursor_x = x;
    cursor_y = y;
    cursor_show();
    pointer_on();
    irq_restore(flags);
}

/* Стереть от текущей позиции курсора до конца строки — «ESC[K» из ANSI
 * (Этап 10). Нужно редакторам строк: так приглашение шелла стирается
 * без вывода пробелов и обратных ходов. */
void vga_erase_eol(void)
{
    uint32_t flags = irq_save();

    pointer_off();
    screen_sync();
    cursor_hide();
    if (sel_have)                      /* содержимое меняется → выделяемое */
        sel_reset();                   /* снимаем (и возвращаем атрибуты)  */
    if (cursor_x < cols)
        backend_fill(cursor_x, cursor_y, cols - cursor_x, 1, text_attr);
    cursor_show();
    pointer_on();
    irq_restore(flags);
}

void vga_putc(char c)
{
    uint32_t out[2];
    uint32_t flags;
    int n;

    /* Время прокрутки: своё klog-сообщение о смене вида не должно снова
     * увести вид обратно (klog идёт в kputc → сюда же). На время этих
     * нескольких байтов экран молчит, серийный лог получает их полностью. */
    if (view_busy)
        return;

    flags = irq_save();
    pointer_off();
    screen_sync();

    /* Любой новый вывод снимает выделение (§14.9): строки меняются под
     * ним, а следить за каждой клеткой — лишняя сложность для учебной ОС.
     * В обычном порядке событий (вывод → выделение → Ctrl+C) это ничего
     * не трогает: вывод-то и породил весь экран. */
    if (sel_have) {
        cursor_hide();
        sel_reset();
        cursor_show();
    }

    n = utf8_push((uint8_t)c, out);
    for (int i = 0; i < n; i++)
        put_codepoint(out[i]);

    pointer_on();
    irq_restore(flags);
}

void vga_write(const char *s)
{
    while (*s)
        vga_putc(*s++);
}

/* ===== История и указатель: публичные вызовы (kbd.c, mouse.c) ========== */

int vga_rows(void)
{
    return rows;
}

void vga_screen_px(int *w, int *h)
{
    *w = gfx ? fb_width_px()  : cols * FONT_NARROW;
    *h = gfx ? fb_height_px() : rows * FONT_H;
}

/* Прокрутка вида: >0 — вверх в историю, <0 — вниз к живому выводу.
 * Во время прокрутки вывод на экран приостанавливается (view_busy):
 * иначе klog ниже увёл бы вид туда, откуда мы только что уехали.
 * Фактическое сообщение о смене вида — единственный «слепок» этой фичи
 * для headless-тестов: они грепают его в серийном логе. */
int vga_scroll_view(int lines)
{
    uint32_t flags = irq_save();
    int old = view_back;
    int target;

    if (screen_frozen) {           /* колесо принадлежит GUI (Этап 27)    */
        irq_restore(flags);
        return view_back;
    }
    target = old + lines;

    if (target < 0) target = 0;
    if (target > hist_count) target = hist_count;

    if (target != old) {
        view_busy = 1;
        klog("console: scroll view back %d/%d lines", target, hist_count);
        view_busy = 0;

        view_back = target;
        pointer_off();
        view_redraw();
        pointer_on();
    }
    irq_restore(flags);
    return view_back;
}

/* systemconf cursor: разрешить/запретить показ стрелки (docs §14.8).
 * Выключение гасит стрелку сразу, если она на экране; включение рисует
 * её обратно на сохранённых координатах — их ведёт mouse.c. */
void vga_cursor_enable(int on)
{
    uint32_t flags = irq_save();

    cursor_feat = !!on;
    if (cursor_feat)
        pointer_on();
    else
        pointer_off();
    irq_restore(flags);
}

int vga_cursor_enabled(void)
{
    return cursor_feat;
}

/* Указатель мыши: обрезаем по экрану здесь, а дальше бэкенду остаётся
 * только нарисовать форму (fb_pointer_show дорезает по краям LFB). */
void vga_pointer(int x, int y, int buttons)
{
    uint32_t flags = irq_save();
    int w, h;

    vga_screen_px(&w, &h);
    if (x < 0) x = 0;
    if (y < 0) y = 0;
    if (x >= w) x = w - 1;
    if (y >= h) y = h - 1;

    pointer_off();
    ptr_x = x;
    ptr_y = y;
    ptr_btn = buttons & 7;
    pointer_on();
    irq_restore(flags);
}

/* ===== Выделение: публичные вызовы (mouse.c, kbd.c) ===================== */

/* Начать выделение: якорь — клетка под нажатой ЛКМ. Старое выделение
 * снимается. Выключенный systemconf cursor (§14.8) гасит и мышь целиком —
 * без стрелки перетаскивать вслепую бессмысленно. */
void vga_sel_begin(int x, int y)
{
    uint32_t flags;
    int cx, cy;

    if (!cursor_feat || screen_frozen)   /* выделение — консоли, не GUI */
        return;

    flags = irq_save();
    pointer_off();
    cursor_hide();
    sel_pixel_to_cell(x, y, &cx, &cy);
    sel_al = sel_bl = hist_total - view_back + cy;
    sel_ac = sel_bc = cx;
    sel_have = 1;
    sel_drag = 1;
    sel_paint();
    cursor_show();
    pointer_on();
    irq_restore(flags);
}

/* Тянуть конец выделения (вызывается на каждый пакет мыши с зажатой ЛКМ). */
void vga_sel_drag(int x, int y)
{
    uint32_t flags;
    int cx, cy;

    if (!sel_drag || screen_frozen)  /* не начато — нечего тянуть       */
        return;

    flags = irq_save();
    pointer_off();
    cursor_hide();
    sel_pixel_to_cell(x, y, &cx, &cy);
    sel_bl = hist_total - view_back + cy;
    sel_bc = cx;
    sel_paint();
    cursor_show();
    pointer_on();
    irq_restore(flags);
}

/* Отпустили ЛКМ: кнопка кончилась, выделение остаётся до Ctrl+C,
 * нового нажатия или вывода на экран. */
void vga_sel_end(void)
{
    sel_drag = 0;
}

/* Снять выделение принудительно (зовёт kbd.c после копирования). */
void vga_sel_clear(void)
{
    uint32_t flags = irq_save();

    pointer_off();
    cursor_hide();
    sel_reset();
    cursor_show();
    pointer_on();
    irq_restore(flags);
}

/* 1 = есть непустое выделение (нажатие без движения = 0 → Ctrl+C
 * в этом случае прерывает процесс, а не копирует пустоту). */
int vga_sel_has(void)
{
    return sel_have && !sel_empty();
}

/* Скопировать выделенное текстом в buf (NUL-терминировано), возврат —
 * длина. Строки склеиваются '\n' (последняя — без), хвостовые пробелы
 * обрезаются. Непечатные и кириллица/арт → '?' (SIMPLIFIED: настоящие
 * терминалы копируют в CP437/UTF-8 — нам важен round-trip печати). */
int vga_sel_copy(char *buf, int max)
{
    int al, ac, bl, bc;
    int n = 0;

    if (max <= 0)
        return 0;
    buf[0] = '\0';
    if (!vga_sel_has())
        return 0;

    sel_range(&al, &ac, &bl, &bc);
    for (int abs = al; abs <= bl && n < max - 1; abs++) {
        int x0 = (abs == al) ? ac : 0;
        int x1 = (abs == bl) ? bc : cols - 1;
        int start = n;                      /* начало этой строки в buf  */

        for (int x = x0; x <= x1 && n < max - 1; x++) {
            uint32_t cell = cell_at(abs, x);
            uint32_t cp = cell & 0xFFFFFFu;

            if (cp == 0 && x > 0)
                continue;               /* правая половина широкого — молчим */
            buf[n++] = (cp >= 0x20u && cp < 0x7Fu) ? (char)cp : '?';
        }
        /* Хвостовые пробелы — это выравнивание, а не текст: обрезаем
         * только что дописанную строку (не трогая предыдущие). */
        while (n > start && buf[n - 1] == ' ')
            n--;
        if (abs < bl && n < max - 1)
            buf[n++] = '\n';            /* '\n' между строками, не после последней */
    }
    buf[n] = '\0';
    return n;
}

/* ===== Заморозка экрана (Этап 27, GUI) ===================================
 *
 * Контракт с /bin/gui: ioctl(KIOCGUI, GUI_ON) — консоль «замирает» под
 * этой задачей: пиксельный слой заперт (fb_freeze), стрелка убрана,
 * выделение и колесо сняты, view_back сброшен. Всё, что пишет ядро или
 * шелл, продолжает накапливаться в тени fb и уходить в COM1 — просто на
 * экране этого не видно, пока GUI сам не нарисует свои пиксели в LFB.
 *
 * GUI_OFF возвращает консоль: view_redraw перерисовывает вид из живого
 * состояния (GUI-картинка исчезает без следа), стрелка возвращается на
 * сохранённые mouse.c координаты.
 *
 * В текстовом режиме (gfx == 0) заморозка — честный no-op: некого LFB,
 * а 0xB8000 userland не отдаём; gui сам проверяет /proc/fb и не будет
 * звать GUI_ON без пикселей. */
int vga_screen_freeze(int on, int owner_pid)
{
    uint32_t flags = irq_save();

    if (!gfx) {
        irq_restore(flags);
        return 0;
    }

    if (on) {
        if (screen_frozen) {
            int mine = (frozen_pid == owner_pid);

            irq_restore(flags);
            return mine ? 0 : -EBUSY;   /* своё повторное — идемпотентно  */
        }
        /* Последние пиксельные операции консоли — убрать курсор, стрелку
         * и выделение, ПОКА экран жив; после fb_freeze(1) — молчит. */
        cursor_hide();
        pointer_off();
        vga_sel_clear();
        view_back = 0;
        screen_frozen = 1;
        frozen_pid = owner_pid;
        fb_freeze(1);
    } else {
        if (!screen_frozen || frozen_pid != owner_pid) {
            irq_restore(flags);
            return screen_frozen ? -EBUSY : 0;
        }
        fb_freeze(0);
        screen_frozen = 0;
        frozen_pid = 0;
        view_redraw();                 /* консоль возвращается на экран   */
        pointer_on();
    }
    irq_restore(flags);
    return 0;
}

int vga_screen_frozen_by(int pid)
{
    return screen_frozen && frozen_pid == pid;
}

/* «Экран под GUI?» — вообще, без привязки к pid. Нужен kbd.c (Этап 32):
 * пока консоль заморожена процессом /bin/gui, ctrl-сочетания ядра НЕ
 * перехватываются, а кладутся в кольцо как сырые байты — их потребитель
 * gui, у каждого терминального окна своё выделение (§14.9 про консоль).
 * Единственный читатель stdin при живом GUI — сам gui: консольный sh
 * стоит в waitpid и кольцо не трогает. */
int vga_screen_frozen(void)
{
    return screen_frozen;
}

/* Снять заморозку, если она принадлежит pid (task_exit: смерть GUI не
 * должна оставить консоль чёрной — см. шапку screen_frozen). */
void vga_screen_unfreeze_pid(int pid)
{
    if (vga_screen_frozen_by(pid))
        (void)vga_screen_freeze(0, pid);
}
