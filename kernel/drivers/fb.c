/* fb.c — кадровый буфер VBE: когда клеток памяти 0xB8000 больше нет.
 *
 * ЧТО ЗДЕСЬ СЛОЖНОГО И ПОЧЕМУ (три этапа маппинга):
 *
 *   1. Режим ставит stage2 в real mode — там ещё работает BIOS
 *      (INT 10h AX=4Fxx). Ядро получает готовые параметры через
 *      boot_info.fb_* и никакого BIOS больше не вызывает.
 *   2. fb_init() вызывается ДО vmm_init: активна «мостовая» карта stage2
 *      с 4-МиБ страницами (PSE), и LFB в неё просто дописывается — один
 *      PDE на 4 МиБ, флаги P|RW|PS.
 *   3. fb_remap() вызывается СРАЗУ ПОСЛЕ vmm_init: новый page directory
 *      собран из нулей, так что LFB кладём заново — уже настоящими
 *      4-КиБ страницами в kernel_pd (vmm_map).
 *
 * Почему LFB обязан жить в верхнем гигабайте (0xC0000000..4ГиБ):
 *   · ниже — identity-ядро (0..RAM);
 *   · 0x40000000..0xC0000000 — пользовательские пространства процессов;
 *   · PDE начиная с 768-го свободны, их vmm_create_pd копирует в задачи
 *     (консоли пишут из sys_write, то есть с CR3 процесса), а
 *     vmm_destroy_pd такие записи не трогает.
 * Иначе консоль была бы видна ядру и невидима из-под задачи.
 *
 * Рисование: клетки 8×16 и теневой буфер shadow[] (в текстовом режиме
 * эту роль играет сам 0xB8000) — без него нечем восстановить символ
 * из-под программного курсора.
 */
#include "fb.h"
#include "bootinfo.h"
#include "font.h"
#include "string.h"
#include "vga.h"        /* VGA_WIDTH/VGA_HEIGHT — минимальная геометрия */
#include "vmm.h"

#define PSE_SIZE 0x400000u          /* 4 МиБ — «плитка» карты stage2   */
#define PDE_P    0x001u             /* Present                          */
#define PDE_RW   0x002u             /* Writable                         */
#define PDE_PS   0x080u             /* PageSize: PDE описывает 4 МиБ   */

static int       ready;
static uint8_t  *lfb;               /* виртуальный адрес (равен физ.)  */
static uint32_t  phys;              /* физадрес LFB из boot_info        */
static uint32_t  pitch;             /* байт в строке                    */
static int       width_px, height_px;
static int       cols, rows;        /* экран в клетках 8×16             */
static uint8_t   bpp;
static uint8_t   red_pos, grn_pos, blu_pos;
static const char *why = "no VBE mode in boot_info";   /* причина отказа */

/* Экран «заморожен» (Этап 27): GUI забрал пиксели себе. Заморозка гасит
 * рисование, но НЕ состояние: тень shadow[], позиции курсора/стрелки в
 * vga.c и serial продолжают жить, поэтому после разморозки view_redraw
 * восстанавливает картинку из живого содержимого, а не из «последнего
 * кадра». Флаг читают все пиксельные примитивы ниже. */
static int       frozen;

/* Теневая сетка клеток: [атрибут][кодовая точка] — зеркало того, что
 * нарисовано на экране. 24 бита хватает на Unicode до U+10FFFF. */
#define CELL_PACK(cp, attr) (((uint32_t)(attr) << 24) | ((cp) & 0xFFFFFFu))
static uint32_t shadow[FB_MAX_COLS * FB_MAX_ROWS];

/* Палитра — та же, что в текстовом режиме VGA (значения по умолчанию
 * DAC): цвета на пиксельном экране должны совпасть с текстовыми. */
static const uint8_t palette[16][3] = {
    {   0,   0,   0 }, {   0,   0, 170 }, {   0, 170,   0 }, {   0, 170, 170 },
    { 170,   0,   0 }, { 170,   0, 170 }, { 170,  85,   0 }, { 170, 170, 170 },
    {  85,  85,  85 }, {  85,  85, 255 }, {  85, 255,  85 }, {  85, 255, 255 },
    { 255,  85,  85 }, { 255,  85, 255 }, { 255, 255,  85 }, { 255, 255, 255 },
};

/* Цвет VGA (0..15) → значение пикселя этого режима. Каналы бьём по
 * маскам из boot_info: порядок каналов решает BIOS, у кого-то RGB,
 * у кого-то BGR — и это не наш забота. SIMPLIFIED: в принимаемых
 * режимах (24/32 бита) канал занимает 8 бит, масштабирование не нужно. */
static uint32_t color(uint8_t vga)
{
    const uint8_t *c = palette[vga & 0x0F];
    return ((uint32_t)c[0] << red_pos) |
           ((uint32_t)c[1] << grn_pos) |
           ((uint32_t)c[2] << blu_pos);
}

/* ===== Пиксельные примитивы ============================================ */

static void put_px(int x, int y, uint32_t c)
{
    if (frozen)                       /* GUI держит экран (Этап 27)       */
        return;
    uint8_t *p = lfb + (size_t)y * pitch + (size_t)x * (bpp / 8);

    if (bpp == 32) {
        *(uint32_t *)p = c;            /* младший байт = первый по маске */
    } else {                           /* 24 бита: три байта, альфы нет */
        p[0] = (uint8_t)c;
        p[1] = (uint8_t)(c >> 8);
        p[2] = (uint8_t)(c >> 16);
    }
}

static void fill_px(int x, int y, int w, int h, uint32_t c)
{
    if (frozen)                       /* та же заморозка, что и у put_px  */
        return;
    if (x < 0) { w += x; x = 0; }      /* обрезка по краям экрана        */
    if (y < 0) { h += y; y = 0; }
    if (x + w > width_px)  w = width_px - x;
    if (y + h > height_px) h = height_px - y;
    if (w <= 0 || h <= 0)
        return;

    for (int row = y; row < y + h; row++) {
        uint8_t *p = lfb + (size_t)row * pitch + (size_t)x * (bpp / 8);
        if (bpp == 32) {
            uint32_t *q = (uint32_t *)p;
            for (int i = 0; i < w; i++)
                q[i] = c;
        } else {
            for (int i = 0; i < w; i++) {
                p[i * 3]     = (uint8_t)c;
                p[i * 3 + 1] = (uint8_t)(c >> 8);
                p[i * 3 + 2] = (uint8_t)(c >> 16);
            }
        }
    }
}

/* Нарисовать клетку (или две клетки широкого символа): заливка фона +
 * пиксели глифа. Пустой фон — как в текстовом режиме, символ поверх.
 * При заморозке (Этап 27) — no-op: тень клетки в fb_put_cell обновилась
 * уже ЗДЕСЬ (до вызова), так что содержимое консоли живёт дальше, а на
 * пиксели GUI смотрит сам. */
static void draw_cell(int x, int y, uint32_t cp, uint8_t attr)
{
    const struct font_glyph *g;
    int px = x * FONT_NARROW;
    int py = y * FONT_H;
    int w;

    if (frozen)
        return;
    g = font_lookup(cp);
    w = g->width;

    fill_px(px, py, w, FONT_H, color((attr >> 4) & 0x0F));

    uint32_t fg = color(attr & 0x0F);
    for (int row = 0; row < FONT_H; row++) {
        for (int col = 0; col < w; col++) {
            if (g->rows[row][col >> 3] & (0x80u >> (col & 7)))
                put_px(px + col, py + row, fg);
        }
    }
}

/* ===== Маппинг ========================================================== */

/* Этап 2: дописать LFB в действующую PSE-карту stage2 (4-МиБ плитки).
 * Мы в identity (физ = виртуал), CR3 указывает на карту загрузчика. */
static void map_early(void)
{
    uint32_t cr3;
    __asm__ volatile("mov %%cr3, %0" : "=r"(cr3));

    uint32_t *pd = (uint32_t *)cr3;
    uint32_t first = phys & ~(PSE_SIZE - 1);
    uint32_t last = (phys + pitch * (uint32_t)height_px + PSE_SIZE - 1)
                    & ~(PSE_SIZE - 1);

    for (uint32_t a = first; a < last; a += PSE_SIZE)
        pd[a >> 22] = a | PDE_P | PDE_RW | PDE_PS;

    __asm__ volatile("invlpg (%0)" : : "r"(phys) : "memory");
}

/* Этап 3: после vmm_init — настоящие 4-КиБ страницы в kernel_pd.
 * Флаг VMM_USER (Этап 27) — ЕДИНСТВЕННОЕ исключение из «из ring 3 к
 * пикселям доступа не будет»: /bin/gui рисует.desktop и терминал сам,
 * пишя в LFB напрямую (VA = identity физадреса, геометрия — в /proc/fb).
 * Стоит на PTE, и vmm_map продублирует его в PDE — а таблицы страниц
 * LFB общие для всех адресных пространств (PDE 768+ копируются в задачи
 * как есть, vmm_destroy_pd их не трогает), так что gui видит экран из
 * СВОЕГО адресного пространства, а у остальных задач права не изменились
 * бы... изменились: SIMPLIFIED — любой процесс теперь может писать в
 * экран. Проверки прав на LFB в ядре нет (нет DAC — нет и защиты),
 * записано честно в docs §27. */
static int map_late(void)
{
    uint32_t end = phys + pitch * (uint32_t)height_px;
    uint32_t a = phys & ~0xFFFu;

    for (; a < end; a += 4096)
        vmm_map(vmm_kernel_pd(), a, a,
                VMM_PRESENT | VMM_WRITABLE | VMM_USER);
    return 1;
}

/* ===== Публичный интерфейс ============================================== */

int fb_init(const struct boot_info *bi)
{
    phys     = bi->fb_addr;
    pitch    = bi->fb_pitch;
    width_px = bi->fb_width;
    height_px = bi->fb_height;
    bpp      = bi->fb_bpp;
    red_pos  = bi->fb_red_pos;
    grn_pos  = bi->fb_grn_pos;
    blu_pos  = bi->fb_blu_pos;

    if (phys == 0) {
        why = "VBE did not provide a mode";
        return 0;
    }
    if (phys < 0xC0000000u) {
        /* См. комментарий в шапке файла: в нижних 3 ГиБ консоли негде
         * жить — там ядро и адресные пространства задач. */
        why = "LFB below 0xC0000000 (no free PDE window)";
        return 0;
    }
    if (bpp != 32 && bpp != 24) {
        why = "unsupported bits-per-pixel";
        return 0;
    }
    if (pitch < (uint32_t)width_px * (bpp / 8)) {
        why = "scanline does not fit the width";
        return 0;
    }

    cols = width_px / FONT_NARROW;
    rows = height_px / FONT_H;
    if (cols < VGA_WIDTH || cols > FB_MAX_COLS ||
        rows < VGA_HEIGHT || rows > FB_MAX_ROWS) {
        /* Минимум — тот же экран, что был в текстовом режиме: макеты
         * строк, арты и prompt рассчитаны на 80 колонок. */
        why = "grid out of supported range";
        return 0;
    }

    lfb = (uint8_t *)(uintptr_t)phys;
    map_early();
    /* A VBE mode may not be an exact multiple of the 8x16 text cell.
     * Clear the whole framebuffer once so the unused edge is black. */
    memset(lfb, 0, (size_t)pitch * (size_t)height_px);
    ready = 1;
    return 1;
}

int fb_remap(void)
{
    if (!ready)
        return 0;
    return map_late();
}

int fb_active(void) { return ready; }
int fb_cols(void)   { return cols; }
int fb_rows(void)   { return rows; }
int fb_width_px(void)  { return width_px; }
int fb_height_px(void) { return height_px; }

/* --- заморозка и геометрия для /proc/fb (Этап 27) ------------------------- */

void fb_freeze(int on)
{
    if (on && !frozen) {
        /* Стрелку убираем ДО заморозки — это последняя пиксельная
         * операция, после неё put_px/Fill молчат. */
        fb_pointer_hide();
        frozen = 1;
    } else if (!on && frozen) {
        frozen = 0;                    /* пиксели оживают — рисует vga.c   */
    }
}

int fb_frozen(void) { return frozen; }

uint32_t fb_lfb_phys(void) { return phys; }
uint32_t fb_pitch(void)    { return pitch; }
int      fb_bpp(void)      { return (int)bpp; }

/* Форматирование строки состояния — без printf: на момент первого
 * вывода консоль ещё не готова, а лог нужен и при отказе VBE. */
static char *put_dec(char *p, uint32_t v)
{
    char tmp[10];
    int n = 0;

    do {
        tmp[n++] = (char)('0' + v % 10);
        v /= 10;
    } while (v);
    while (n)
        *p++ = tmp[--n];
    return p;
}

static char *put_hex8(char *p, uint32_t v)
{
    static const char hex[] = "0123456789abcdef";

    for (int s = 28; s >= 0; s -= 4)
        *p++ = hex[(v >> s) & 0xF];
    return p;
}

const char *fb_status(void)
{
    static char buf[72];
    char *p = buf;

    if (!ready) {                       /* причина отказа — в лог */
        for (const char *s = why; *s && p < buf + sizeof(buf) - 1; s++)
            *p++ = *s;
        *p = 0;
        return buf;
    }

    for (const char *s = "VBE "; *s; s++)
        *p++ = *s;
    p = put_dec(p, (uint32_t)width_px);
    *p++ = 'x';
    p = put_dec(p, (uint32_t)height_px);
    *p++ = 'x';
    p = put_dec(p, bpp);
    for (const char *s = " LFB=0x"; *s; s++)
        *p++ = *s;
    p = put_hex8(p, phys);
    for (const char *s = " cells="; *s; s++)
        *p++ = *s;
    p = put_dec(p, (uint32_t)cols);
    *p++ = 'x';
    p = put_dec(p, (uint32_t)rows);
    *p = 0;
    return buf;
}

/* ===== Поклеточные операции (их вызывает vga.c) ======================== */

void fb_put_cell(int x, int y, uint32_t cp, uint8_t attr)
{
    const struct font_glyph *g = font_lookup(cp);
    int cells = (g->width == FONT_WIDE) ? 2 : 1;

    if (x < 0 || y < 0 || x >= cols || y >= rows)
        return;
    if (x + cells > cols)               /* за правым краем — одна клетка */
        cells = 1;

    shadow[y * cols + x] = CELL_PACK(cp, attr);
    if (cells == 2)
        shadow[y * cols + x + 1] = CELL_PACK(0, attr);  /* правая половина */

    draw_cell(x, y, cp, attr);
}

/* Показать клетку на экране, НЕ меняя тень. Тень — живое содержимое
 * экрана, а view_redraw (vga.c) рисует поверх композицию «история +
 * живое»: писать её в магазин нельзя — возврат к живому экрану прочитал
 * бы уже переписанные клетки (именно так арт и приглашение «пропадали»
 * после прокрутки «вверх→вниз»). */
void fb_present_cell(int x, int y, uint32_t cp, uint8_t attr)
{
    if (x < 0 || y < 0 || x >= cols || y >= rows)
        return;
    draw_cell(x, y, cp, attr);
}

/* Прочитать клетку из тени — зеркало того, что на экране. История
 * прокрутки (vga.c) сохраняет верхнюю строку через эту функцию ДО
 * сдвига: после memmove в fb_scroll_row старых данных в тени уже нет. */
uint32_t fb_get_cell(int x, int y)
{
    if (x < 0 || y < 0 || x >= cols || y >= rows)
        return CELL_PACK(' ', 0x07);      /* за границей — пустая клетка */
    return shadow[y * cols + x];
}

void fb_fill_cells(int x, int y, int w, int h, uint8_t attr)
{
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > cols) w = cols - x;
    if (y + h > rows) h = rows - y;
    if (w <= 0 || h <= 0)
        return;

    for (int j = y; j < y + h; j++)
        for (int i = x; i < x + w; i++)
            shadow[j * cols + i] = CELL_PACK(' ', attr);

    fill_px(x * FONT_NARROW, y * FONT_H, w * FONT_NARROW, h * FONT_H,
            color((attr >> 4) & 0x0F));
}

/* Прокрутка вверх на одну клетку: содержимое сдвигается и в пикселях,
 * и в тени — иначе глифы и их отражение разъедутся. */
void fb_scroll_row(uint8_t attr)
{
    int row_px = FONT_H;
    int last = rows - 1;

    /* Сдвиг пикселей — только на живом экране; тень сдвигается всегда —
     * она и есть «настоящее» состояние (Этап 27, заморозка). */
    if (!frozen) {
        memmove(lfb, lfb + (size_t)row_px * pitch,
                (size_t)last * row_px * pitch);
        fill_px(0, last * row_px, width_px, row_px,
                color((attr >> 4) & 0x0F));
    }

    memmove(shadow, shadow + cols, (size_t)last * cols * sizeof(uint32_t));
    for (int i = 0; i < cols; i++)
        shadow[last * cols + i] = CELL_PACK(' ', attr);
}

/* Курсор: подчёркивание в две нижние строки клетки. Аппаратного курсора
 * в графическом режиме нет, поэтому прячем и показываем его сами. */
void fb_cursor_show(int x, int y)
{
    uint8_t attr;
    uint32_t fg;

    if (frozen)                       /* GUI рисует свой курсор сам        */
        return;
    if (x < 0 || y < 0 || x >= cols || y >= rows)
        return;

    attr = (uint8_t)(shadow[y * cols + x] >> 24);
    fg = color(attr & 0x0F);
    if (fg == color((attr >> 4) & 0x0F))
        fg = color(attr & 0x0F ? 0 : 15);   /* fg == bg — берём контрастный */

    fill_px(x * FONT_NARROW, y * FONT_H + FONT_H - 2, FONT_NARROW, 2, fg);
}

void fb_cursor_hide(int x, int y)
{
    uint32_t cell;
    uint32_t cp;
    uint8_t attr;

    if (x < 0 || y < 0 || x >= cols || y >= rows)
        return;

    cell = shadow[y * cols + x];
    cp = cell & 0xFFFFFFu;
    if (cp == 0 && x > 0) {              /* правая половина широкого —
                                          * восстанавливаем обе клетки */
        x--;
        cell = shadow[y * cols + x];
        cp = cell & 0xFFFFFFu;
    }
    attr = (uint8_t)(cell >> 24);
    draw_cell(x, y, cp, attr);
}

/* ===== Указатель мыши ====================================================
 *
 * Стрелка — второй оверлей поверх клеток (первый — курсор). Идея ровно
 * та же: показ сохраняет пиксели под формой, скрытие возвращает их, а
 * теневой буфер клеток не трогаем — иначе «фон» под стрелкой и то, что
 * написано в shadow, разъехалось бы, и после уборки стрелки остались бы
 * чужие пиксели.
 *
 * Форма — классическая стрелка вверх-влево: чёрная обводка читается на
 * светлом фоне, белая заливка — на тёмном. Нажатая кнопка меняет цвета
 * местами: это вся «логика кнопок» на стороне экрана (что кнопки ДЕЛАЮТ,
 * решает mouse.c, здесь только видимая реакция).
 *
 * '.' в таблице — пустая клетка (прозрачная), 'B' — обводка, 'F' — заливка. */
#define PTR_W 12
#define PTR_H 17

static const char ptr_arrow[PTR_H][PTR_W + 1] = {
    "B...........",     /* r0:  голова — треугольник вверх-влево      */
    "BB..........",     /* r1:  B = обводка, F = заливка, . = пусто   */
    "BFB.........",     /* r2:                                         */
    "BFFB........",     /* r3:                                         */
    "BFFFB.......",     /* r4:                                         */
    "BFFFFB......",     /* r5:                                         */
    "BFFFFFB.....",     /* r6:                                         */
    "BFFFFFFB....",     /* r7:                                         */
    "BFFFFFFFB...",     /* r8:                                         */
    "BFFFFFFFFB..",     /* r9:                                         */
    "BFFFFFFFFFB.",     /* r10:                                        */
    "BFFFFFFFFFFB",     /* r11: голова замкнута справа                 */
    "BFFFFBBBBBB.",     /* r12: хвост вниз-вправо, шире прежнего      */
    "BFFFB.......",     /* r13:                                        */
    "BFFB........",     /* r14:                                        */
    "BFB.........",     /* r15:                                        */
    "BB..........",     /* r16:                                        */
};

static struct {
    int shown;                /* стрелка сейчас на экране              */
    int x, y;                 /* левый верхний угол сохранённого фона   */
    int w, h;                 /* размер фона после обрезки по краям     */
    uint32_t bg[PTR_H][PTR_W];
} ptr;

static uint32_t get_px(int x, int y)
{
    const uint8_t *p = lfb + (size_t)y * pitch + (size_t)x * (bpp / 8);

    if (bpp == 32)
        return *(const uint32_t *)p;
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16);
}

void fb_pointer_hide(void)
{
    if (!ptr.shown)
        return;
    for (int j = 0; j < ptr.h; j++)
        for (int i = 0; i < ptr.w; i++)
            put_px(ptr.x + i, ptr.y + j, ptr.bg[j][i]);
    ptr.shown = 0;
}

void fb_pointer_show(int x, int y, int pressed)
{
    fb_pointer_hide();        /* показ поверх показа — это перерисовка */

    /* Заморозка (Этап 27): стрелку консоли не показываем — GUI ведёт
     * СВОЙ курсор по событиям /dev/mouse. Сознательно return ДО записи
     * ptr.*: ptr.shown остаётся 0, и fb_pointer_hide на разморозке
     * ничего не «возвращает» из чужого фона. */
    if (frozen)
        return;

    /* Стрелка не должна свисать за край: обрезаем прямоугольник фона,
     * а саму форму рисуем только внутри него (см. цикл ниже). */
    if (x < 0) x = 0;
    if (y < 0) y = 0;
    if (x >= width_px)  x = width_px - 1;
    if (y >= height_px) y = height_px - 1;

    ptr.x = x;
    ptr.y = y;
    ptr.w = (x + PTR_W <= width_px)  ? PTR_W : width_px - x;
    ptr.h = (y + PTR_H <= height_px) ? PTR_H : height_px - y;

    for (int j = 0; j < ptr.h; j++)
        for (int i = 0; i < ptr.w; i++)
            ptr.bg[j][i] = get_px(x + i, y + j);

    for (int j = 0; j < ptr.h; j++) {
        for (int i = 0; i < ptr.w; i++) {
            char c = ptr_arrow[j][i];

            if (c == 'B')
                put_px(x + i, y + j, color(pressed ? 15 : 0));
            else if (c == 'F')
                put_px(x + i, y + j, color(pressed ? 0 : 15));
        }
    }
    ptr.shown = 1;
}
