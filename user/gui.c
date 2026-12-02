/* gui.c — графическая оболочка RedCatOS (Этап 27).
 *
 * ЗАЧЕМ. Ядро доросло до пиксельного экрана (VBE/LFB, Этап 25), мыши
 * (/dev/mouse, Этап 27) и опроса fd (SYS_POLL, Этап 27). Всё вместе даёт
 * возможность написать НАСТОЯЩИЙ интерфейс: экран логина → рабочий стол →
 * меню «Пуск» → терминал поверх /bin/sh. Это первый «пользовательский мир»
 * выше текстовой консоли.
 *
 * КАК УСТРОЕНО (честный SIMPLIFIED, соответствующий уровню проекта):
 *
 *   · ЭКРАН. gui читает /proc/fb (одна строка «VBE w h bpp pitch phys»),
 *     находит LFB по физадресу и пишет пиксели напрямую. VA = identity:
 *     ядро пометило страницы LFB VMM_USER (fb.c map_late) — ЕДИНСТВЕННОЕ
 *     место, где ring 3 допущен к пикселям. Формат — XRGB8888 (R=16,G=8,
 *     B=0): /proc/fb не отдаёт маски каналов, а для VBE-режимов QEMU это
 *     каноничный порядок; ядро (fb.c color) красит тем же способом.
 *     SIMPLIFIED: при 24 битах канал пишем тремя байтами, альфы нет.
 *
 *   · ЗАМОРОЗКА. Перед рисованием gui берёт экран через ioctl(0, KIOCGUI,
 *     GUI_ON): консоль (fb/vga слои) замолкает, а gui рисует сам. При выходе
 *     (или смерти — task.c) экран размораживается и view_redraw возвращает
 *     живое текстовое состояние. Поэтому headless-тесты (grep serial) ничего
 *     не замечают: sys_write продолжает идти в shadow[] и COM1.
 *
 *   · ВВОД. События — через SYS_POLL (упрощённый poll): опрашиваем сразу
 *     stdin (клавиатура), /dev/mouse (мышь) и пайп терминала (вывод sh).
 *     Клавиатура идёт сырыми байтами (termios raw), мышь — struct mouse_ev
 *     с абсолютными координатами. Курсор рисует сам gui (сохранением-и-
 *     восстановлением фона), потому что стрелка ядра погашена заморозкой.
 *
 *   · ТЕРМИНАЛ. «Пуск» → «Терминал» поднимает дочерний /bin/sh через
 *     pipe+fork+dup2+execve. Его stdout дублируется в НАШ stdout (→ serial,
 *     для grep-тестов) и рисуется в окне. Ctrl+D (байт 4) перехватываем
 *     сами и закрываем окно — шелл на EOF выходит (см. user/sh.c).
 *
 *   · ОКНА. Приложение — запись struct app (свой процесс, свои пайпы и
 *     свой scrollback). До MAX_APPS окон; фокус по клику; кнопки заголовка
 *     [–][□][X]; ресайз за правый нижний угол и ПЕРЕНОС за титулбар (drag,
 *     клампы к экрану); клик по «Пуск» лишь открывает меню поверх — окна
 *     живут своей жизнью. Док на панели задач держит плитку на каждое
 *     живое окно: клик сворачивает/поднимает. Меню «Пуск» ещё и питанием:
 *     reboot/poweroff — execve соответствующего бинарника; решение о правах
 *     принимает ядро по uid (uid понижается после входа, do_login_check),
 *     отказ виден НА ЭКРАНЕ (полоса-заметка), а не только в serial.
 *     Строка 0 меню — имя вошедшего; «Сменить пользователя» закрывает все
 *     окна и возвращает карточку логина (сеанс начинается заново).
 *
 *   · ЦВЕТА/ШРИФТ. Текст рисуем битмапным шрифтом (font_user.o — тот же
 *     kernel/font.c, собраный user-флагами; глифы с кириллицей, Этап 27).
 *     Цвета — XRGB8888-константы ниже.
 *
 * SIMPLIFIED (честно, это ещё НЕ полный оконный менеджер):
 *   · перенос окна — за титулбар целиком; у РАЗВЁРНУТОГО окна drag
 *     отключён (оно «прибито» к столу, отжать — кнопкой □);
 *   · ANSI-последовательности в выводе терминала ПРОПУСКАЮТСЯ, а не
 *     интерпретируются — цвета sh не раскрашивают окно; TODO — полный
 *     эмулятор терминала;
 *   · приложения — терминалы, нативный «Блокнот» (APP_EDIT) и «Проводник»
 *     (APP_EXPLORER), до MAX_APPS штук; структура struct app по-прежнему
 *     готова к будущим типам;
 *   · ширина scrollback фиксирована T_COLS — окно шире просто оставляет
 *     фон справа, задний строк буфер не расширяется.
 */
#include "stdio.h"
#include "string.h"
#include "stdlib.h"     /* exit                                   */
#include "syscall.h"    /* read/write/open/ioctl/poll/fork/...    */
#include "termios.h"    /* TCGETS/TCSETS + KIOCGUI/GUI_*          */
#include "mouse.h"      /* struct mouse_ev (/dev/mouse)           */
#include "kbd.h"        /* KBD_KEY_* (стрелки в raw-вводе)        */
#include "pwd.h"        /* pw_getpwnam/pw_shadow/pw_check (логин) */
#include "font.h"       /* font_lookup — рисование глифов         */
#include "redcat_logo.h" /* generated RedCat logo (320x320, 256 colors) */
#include "dirent.h"     /* getdents — список файлов в диалогах    */

/* --- геометрия и палитра -------------------------------------------------- */

#define CELL_W   8        /* клетка шрифта, пиксели (FONT_NARROW)  */
#define CELL_H  16        /* высота клетки (FONT_H)                */

/* XRGB8888: 0x00RRGGBB (младший байт = первый по маске, как в fb.c). */
#define RGB(r, g, b) (((uint32_t)(r) << 16) | ((uint32_t)(g) << 8) | (uint32_t)(b))

static const uint32_t COL_TASKBAR = RGB(26, 6, 9);    /* панель внизу     */
static const uint32_t COL_BTN = RGB(72, 18, 24);    /* кнопка «Пуск»    */
static const uint32_t COL_ACCENT = RGB(214, 38, 44);   /* RedCatOS: красный*/
static const uint32_t COL_TEXT = RGB(255, 232, 232); /* обычный текст    */
static const uint32_t COL_DIM = RGB(206, 150, 150); /* приглушённый     */
static const uint32_t COL_WIN_BG = RGB(22, 8, 11);    /* фон терминала    */
static const uint32_t COL_WIN_TTL = RGB(158, 26, 32);   /* заголовок окна   */
static const uint32_t COL_FIELD = RGB(40, 10, 14); /* поле ввода логина*/
static const uint32_t COL_FIELD_Tx = RGB(255, 238, 238);    /* текст в поле     */

/* Этап 36: «Блокнот» выглядит как окно Windows, а не как терминал:
 * белый лист, чёрные буквы, синее выделение, серая строка меню/статуса. */
static const uint32_t COL_EDIT_BG = RGB(32, 12, 16);
static const uint32_t COL_EDIT_FG = RGB(255, 230, 230);
static const uint32_t COL_EDIT_SEL = RGB(150, 30, 40);
static const uint32_t COL_EDIT_SELT = RGB(255, 255, 255);
static const uint32_t COL_EDIT_BAR = RGB(48, 16, 22);
static const uint32_t COL_EDIT_EDGE = RGB(128, 48, 58);
static const uint32_t COL_EDIT_DIM = RGB(176, 118, 128);
static const uint32_t COL_EDIT_TH = RGB(92, 28, 38);

/* Этап 38: «Проводник» — светлый список файлов, как у блокнота, но с
 * папками-акцентами. Цвета отдельные: окно не должно путаться с листом
 * блокнота при беглом взгляде. */
static const uint32_t COL_EX_BG = RGB(30, 10, 14);
static const uint32_t COL_EX_BAR = RGB(46, 14, 20);
static const uint32_t COL_EX_EDGE = RGB(118, 44, 54);
static const uint32_t COL_EX_SEL = RGB(150, 30, 40);
static const uint32_t COL_EX_DIR = RGB(236, 92, 96);
static const uint32_t COL_EX_FILE = RGB(246, 206, 206);
static const uint32_t COL_EX_DIM = RGB(176, 118, 128);

/* Палитра «конфетки» (Этап 27а): рабочий стол получает вертикальный
 * градиент (верх — «небо», низ — «пол»), плюс отдельные тона для
 * панелей, подсветки и маскота-кота. Flat-стол был честным, но глаз
 * просит глубины, а RedCat — фирменного красного. */
static const uint32_t COL_DESK_TOP = RGB(30, 4, 9);   /* стол, небо      */
static const uint32_t COL_DESK_BOT = RGB(8, 0, 3);   /* стол, пол       */
static const uint32_t COL_PANEL = RGB(52, 14, 20);   /* панели/логин    */
static const uint32_t COL_PANEL_HOT = RGB(126, 32, 42);  /* item под мышью  */
static const uint32_t COL_LINE_HI = RGB(255, 92, 92);  /* яркая полоска   */
static const uint32_t COL_CAT       = RGB(178, 42, 46);  /* маскот-кот      */
static const uint32_t COL_CAT_IN    = RGB(238, 96, 96);  /* внутренние уши  */
static const uint32_t COL_CAT_EYE   = RGB(250, 200, 70); /* глаза-янтарь    */
static const uint32_t COL_CAT_NOSE  = RGB(238, 120, 130);/* носик           */
static const uint32_t COL_MAGIC = RGB(255, 190, 190);/* усы/детали      */

/* --- состояние кадрового буфера ------------------------------------------ */

static volatile uint8_t *lfb;      /* LFB по identity-адресу (= физ.)       */
static int    fbw, fbh;            /* размер экрана, пиксели                */
static int    fbpitch;             /* байт в строке                          */
static int    fbbpp;

#define WALL_MAX_W 1024   /* совпадает с максимумом stage2: 1024x768 */
#define WALL_MAX_H 768
static uint32_t wall_buf[WALL_MAX_W * WALL_MAX_H];
static int wall_ready, wall_w, wall_h;
static uint32_t drag_snap_buf[WALL_MAX_W * WALL_MAX_H];
static int drag_snap_w, drag_snap_h, drag_snap_ready, drag_snap_live;               /* бит на пиксель (24 или 32)            */

/* Пиксель в LFB. Обрезка по краям — чтобы gui не падал за пределами экрана. */
static void px(int x, int y, uint32_t c)
{
    volatile uint8_t *p;

    if (x < 0 || y < 0 || x >= fbw || y >= fbh)
        return;
    p = lfb + (size_t)y * fbpitch + (size_t)x * (fbbpp / 8);
    if (fbbpp == 32) {
        *(volatile uint32_t *)p = c;
    } else {                            /* 24 бита: три байта, альфы нет    */
        p[0] = (uint8_t)c;
        p[1] = (uint8_t)(c >> 8);
        p[2] = (uint8_t)(c >> 16);
    }
}

/* Прочитать пиксель (для курсора: сохранить фон под стрелкой и вернуть его
 * на месте). Симметрично px: те же границы, тот же 24/32-байтовый формат. */
static uint32_t px_get(int x, int y)
{
    volatile const uint8_t *p;

    if (x < 0 || y < 0 || x >= fbw || y >= fbh)
        return 0;
    p = lfb + (size_t)y * fbpitch + (size_t)x * (fbbpp / 8);
    if (fbbpp == 32)
        return *(volatile const uint32_t *)p;
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16);
}

/* Залить прямоугольник цветом (границы включительно по правому/нижнему). */
static void rect(int x, int y, int w, int h, uint32_t c)
{
    for (int j = 0; j < h; j++)
        for (int i = 0; i < w; i++)
            px(x + i, y + j, c);
}

/* Нарисовать один глиф (шрифт — font_user.o). Возвращает ширину в пикселях. */
static int glyph(int x, int y, uint32_t cp, uint32_t fg, uint32_t bg)
{
    const struct font_glyph *g = font_lookup(cp);
    int w = g->width;

    for (int row = 0; row < CELL_H; row++)
        for (int col = 0; col < w; col++)
            if (g->rows[row][col >> 3] & (0x80u >> (col & 7)))
                px(x + col, y + row, fg);
            else if (bg != 0xFFFFFFFFu)  /* 0xFFFFFFFF = «фон прозрачный»   */
                px(x + col, y + row, bg);
    return w;
}

/* Декодировать ОДИН символ UTF-8 (двигая строковый курсор наружу).
 * Кириллица 0x410..0x44F кодируется двумя байтами (0xD0xx/0xD1xx), кана и
 * прочее — тремя. ASCII (0x00..0x7F) — как есть. end — жёсткая граница
 * буфера (NULL — конец строки по '\0'); без неё обрыв посреди многобайтной
 * последовательности можно было бы прочесть за краем буфера. */
static uint32_t utf8_next(const char **pp, const char *end)
{
    const unsigned char *p = (const unsigned char *)*pp;
    uint32_t cp = *p;

    if (end && (const char *)p >= end)
        return 0;                        /* за границей — больше нечего читать*/
    /* Граница второго/третьего байта: с явным end — до границы, без неё
     * (line по '\0', вызовы text/центрирования) — «байт существует» = не 0. */
#define HAVE(n) (end ? p + (n) < (const unsigned char *)end : p[n] != 0)
    if (cp < 0x80) {                     /* ASCII — 1 байт                    */
        (*pp)++;
        return cp;
    }
    if ((cp & 0xE0) == 0xC0 && HAVE(1)) {        /* 2 байта U+0080..U+07FF    */
        cp = ((cp & 0x1F) << 6) | (p[1] & 0x3F);
        *pp = (const char *)p + 2;
        return cp;
    }
    if ((cp & 0xF0) == 0xE0 && HAVE(2)) {        /* 3 байта U+0800..U+FFFF    */
        cp = ((cp & 0x0F) << 12) |
             ((p[1] & 0x3F) << 6) | (p[2] & 0x3F);
        *pp = (const char *)p + 3;
        return cp;
    }
#undef HAVE
    /* Обрыв посреди последовательности: сдвигаем на один новый байт, чтобы
     * головка продвинулась и не залипла на мусоре. */
    (*pp) = (const char *)p + 1;
    return 0xFFFF;                        /* «движок глифов не знает символ» */
}

/* Нарисовать строку. Возврат — конец x (last x + ширина последнего глифа). */
static int text(int x, int y, const char *s, uint32_t fg, uint32_t bg)
{
    while (*s) {
        uint32_t cp = utf8_next(&s, NULL);
        x += glyph(x, y, cp, fg, bg);
    }
    return x;
}

/* Сколько КОДОВЫХ ТОЧЕК в строке (для центрирования: байтов UTF-8 вдвое-втрое
 * больше, и счет «по байтам» уводил бы центр влево). Ширина глифов — одна
 * клетка, кроме широких (кана, иероглифы), которые GUI снаружи не печатает. */
static int utf8_codepoints(const char *s)
{
    int n = 0;

    while (*s) {
        utf8_next(&s, NULL);
        n++;
    }
    return n;
}

/* Центрированная строка по ширине w, начинающаяся с x. */
static void text_center(int x, int y, int w, const char *s,
                        uint32_t fg, uint32_t bg)
{
    int len = utf8_codepoints(s) * CELL_W;
    text(x + (w - len) / 2, y, s, fg, bg);
}

/* Same as glyph/text, but every font pixel becomes a scale x scale block.
 * Used by the login screen so it stays readable at high VBE resolutions. */
static int glyph_scaled(int x, int y, uint32_t cp, uint32_t fg, uint32_t bg, int sc)
{
    const struct font_glyph *g = font_lookup(cp);
    int w = g->width;

    if (sc < 1)
        sc = 1;
    for (int row = 0; row < CELL_H; row++)
        for (int col = 0; col < w; col++) {
            int on = (g->rows[row][col >> 3] & (0x80u >> (col & 7))) != 0;

            if (!on && bg == 0xFFFFFFFFu)
                continue;
            for (int yy = 0; yy < sc; yy++)
                for (int xx = 0; xx < sc; xx++)
                    px(x + col * sc + xx, y + row * sc + yy, on ? fg : bg);
        }
    return w * sc;
}

static int text_scaled(int x, int y, const char *s, uint32_t fg, uint32_t bg, int sc)
{
    while (*s) {
        uint32_t cp = utf8_next(&s, NULL);

        x += glyph_scaled(x, y, cp, fg, bg, sc);
    }
    return x;
}

static void text_center_scaled(int x, int y, int w, const char *s,
                               uint32_t fg, uint32_t bg, int sc)
{
    int len = utf8_codepoints(s) * CELL_W * sc;

    text_scaled(x + (w - len) / 2, y, s, fg, bg, sc);
}

/* --- конфетка (Этап 27а): лерп, градиент, скругления, тени ---------------- */

/* Лерп двух цветов, t = 0..255 (0 → c1, 255 → c2). Целочисленно: юзер
 * живёт с -msoft-float, и даже для картинки лишняя эмуляция FPU ни к чему.
 * Правые каналы складываем с 127 — округление к ближайшему, а не вниз. */
static uint32_t blend(uint32_t c1, uint32_t c2, int t)
{
    int r = (int)((c1 >> 16) & 255) * (255 - t) + (int)((c2 >> 16) & 255) * t + 127;
    int g = (int)((c1 >> 8) & 255) * (255 - t) + (int)((c2 >> 8) & 255) * t + 127;
    int b = (int)(c1 & 255) * (255 - t) + (int)(c2 & 255) * t + 127;

    return RGB(r / 255, g / 255, b / 255);
}

/* Цвет стола на высоте y: один и тот же вопрос отвечают и заливка, и все,
 * кто поверх стола «честит» фон (тени, скругления). Формула обязана быть
 * арифметически идентична заливке, иначе скруглённый угол не сольётся
 * с фоном и на экране останется ступенька в 1 шаг градиента. */
static uint32_t desk_col(int y)
{
    int t;

    if (y < 0)
        y = 0;
    if (y > fbh - 1)
        y = fbh - 1;
    t = y * 255 / (fbh - 1);             /* 0 наверху (небо), 255 внизу (пол)*/
    return blend(COL_DESK_TOP, COL_DESK_BOT, t);
}

/* Залить прямоугольник вертикальным градиентом стола. */
static void vgrad(int x, int y, int w, int h)
{
    for (int j = 0; j < h; j++) {
        uint32_t c = desk_col(y + j);

        for (int i = 0; i < w; i++)
            px(x + i, y + j, c);
    }
}

/* Сколько левых столбиков срезано у скруглённого угла радиуса r в строке,
 * отстоящей на d (0..r-1) от края угла. По целой окружности: пиксель
 * (dx, d) ещё внутри, пока (dx-r)² + (d-r)² ≤ r² (центр квадрата в (r,r));
 * внешние крайние столбики срезаются подряд — так и бывает: угловая дуга
 * против выпуклости — столбики либо все, либо ничего. */
static int corner_inset(int r, int d)
{
    int cut = 0;

    for (int dx = 0; dx < r; dx++) {
        int ax = dx - r, ay = d - r;

        if (ax * ax + ay * ay <= r * r)
            break;                       /* дошли до внутренних столбиков    */
        cut++;
    }
    return cut;
}

/* Прямоугольник со скруглёнными углами (заливка). r = 0 — обычный rect. */
static void rrect(int x, int y, int w, int h, int r, uint32_t c)
{
    for (int j = 0; j < h; j++) {
        int li = 0, ri = 0;

        if (j < r)
            li = corner_inset(r, j);
        if (j >= h - r)
            ri = corner_inset(r, h - 1 - j);
        for (int i = li; i < w - ri; i++)
            px(x + i, y + j, c);
    }
}

/* Мягкая тень-плашка: цвет — градиент стола в той же строке, затемнённый
 * на t (0..255). Смещение (обычно вправо-вниз от объекта) делает вызывающий
 * код, передав уже смещённые координаты. До настоящей полупрозрачности мы
 * честно не дотягиваемся: LFB только пишем, себе под яркость не читаем,
 * поэтому тень — один лерп шаг от локального градиента к чёрному. */
static void shadow_rect(int x, int y, int w, int h, int t)
{
    /* Only the right and bottom strips are visible: the window covers the
     * rest. Filling the whole rectangle wasted time on every repaint. */
    for (int j = 0; j < h; j++) {
        uint32_t c = blend(desk_col(y + j), RGB(0, 0, 0), t);

        for (int i = 0; i < 5; i++)
            px(x + w + i, y + j, c);
    }
    for (int j = 0; j < 5; j++) {
        uint32_t c = blend(desk_col(y + h + j), RGB(0, 0, 0), t);

        for (int i = 0; i < w + 5; i++)
            px(x + i, y + h + j, c);
    }
}

/* --- курсор мыши (сохранение-и-восстановление фона) ----------------------- */

/* Этап 34: набор форм курсора. Стрелка — как всегда (кончик = позиция
 * мыши), а при наведении на край/угол окна и во время растягивания —
 * такие же двусторонние стрелки, как у Windows: SIZENS(↕), SIZEWE(↔),
 * SIZENWSE(⤡), SIZENESW(⤢) с хотспотом в ЦЕНТРЕ — тянутся обе стороны
 * сразу, курсор не «уезжает» с точки захвата. '#' — контур (чёрный),
 * 'w' — заливка (белая), '.' — фон (не рисуется; фон под всем боксом
 * сохраняется и возвращается целиком). Все спрайты ≤14×14 — в размер
 * cur_save; ↕/↔ зеркально симметричны, диагонали — на 180° (сводка
 * спрайтов выверена генератором этапа). */
enum { CS_ARROW = 0, CS_NS, CS_WE, CS_NWSE, CS_NESW };

struct cursors {
    const char *row[14];                 /* строки спрайта, хвост — нули C   */
    int w, h, hx, hy;                    /* размер и хотспот (у ресайза центр)*/
};

static const struct cursors CURSORS[5] = {
    /* CS_ARROW — стрелка 8×14, хотспот — кончик (0,0). */
    { { "#.......",
        "##......",
        "#w#.....",
        "#ww#....",
        "#www#...",
        "#wwww#..",
        "#wwwww#.",
        "#wwwwww#",
        "#wwwwwww",
        "#wwww#..",
        "#ww#ww#.",
        "#w#..ww#",
        "##...ww#",
        ".....##." }, 8, 14, 0, 0 },
    /* CS_NS — ↕ (края N/S): два треугольника + тонкая перемычка. */
    { { "....#....",
        "...#w#...",
        "..#www#..",
        ".#wwwww#.",
        "#wwwwwww#",
        "....w....",
        "#wwwwwww#",
        ".#wwwww#.",
        "..#www#..",
        "...#w#...",
        "....#...." }, 9, 11, 4, 5 },
    /* CS_WE — ↔ (края W/E): транспонированный ↕. */
    { { "....#.#....",
        "...#w.w#...",
        "..#ww.ww#..",
        ".#www.www#.",
        "#wwwwwwwww#",
        ".#www.www#.",
        "..#ww.ww#..",
        "...#w.w#...",
        "....#.#...." }, 11, 9, 5, 4 },
    /* CS_NWSE — ⤡ (угол NW/SE и грип): диагональ с головами NW и SE. */
    { { "##.........",
        "#w#........",
        "#ww#.......",
        "..#w#......",
        "...#w#.....",
        "....#w#....",
        ".....#w#...",
        "......#w#..",
        ".......#ww#",
        "........#w#",
        ".........##" }, 11, 11, 5, 5 },
    /* CS_NESW — ⤢ (углы NE/SW): тот же, отражённый по горизонтали. */
    { { ".........##",
        "........#w#",
        ".......#ww#",
        "......#w#..",
        ".....#w#...",
        "....#w#....",
        "...#w#.....",
        "..#w#......",
        "#ww#.......",
        "#w#........",
        "##........." }, 11, 11, 5, 5 },
};

static int   cur_x, cur_y;                 /* левый верх спрайта на экране   */
static int   cur_shown;                    /* нарисован ли он                */
static uint32_t cur_save[14 * 14];         /* пиксели под курсором (max 14)  */
static int   cur_w, cur_h;                 /* фактический размер спрайта     */
static int   cur_shape = CS_ARROW;         /* какая форма нарисована сейчас  */

static int pointer_shape(int x, int y);    /* ниже, после drag-состояния     */

/* Сохранить фон под (x,y) — точка ХОТСПОТА выбранной формы — и нарисовать
 * спрайт (смещение: хотспот садится ровно в (x,y)). */
static void cursor_put(int x, int y)
{
    const struct cursors *s = &CURSORS[cur_shape];
    int ox = x - s->hx;
    int oy = y - s->hy;                    /* левый верх спрайта              */
    int i = 0;

    cur_w = s->w;
    cur_h = s->h;
    for (int row = 0; row < cur_h; row++)
        for (int col = 0; col < cur_w; col++)
            cur_save[i++] = px_get(ox + col, oy + row);
    for (int row = 0; row < cur_h; row++)
        for (int col = 0; col < cur_w; col++) {
            char ch = s->row[row][col];
            if (ch == '#')
                px(ox + col, oy + row, RGB(0, 0, 0));
            else if (ch == 'w')
                px(ox + col, oy + row, RGB(255, 255, 255));
        }
    cur_x = ox;
    cur_y = oy;
    cur_shown = 1;
}

/* Убрать курсор, вернув сохранённый фон. Оба режима (24/32 bpp) — px
 * сама разберётся форматом и обрежет края. */
static void cursor_erase(void)
{
    if (!cur_shown)
        return;
    for (int row = 0; row < cur_h; row++)
        for (int col = 0; col < cur_w; col++)
            px(cur_x + col, cur_y + row, cur_save[row * cur_w + col]);
    cur_shown = 0;
}

/* Переставить курсор в (x,y): стереть старый (по старым размерам),
 * выбрать форму по состоянию (драг/ховер — Этап 34), нарисовать новую.
 * Форма может смениться на каждом шаге, поэтому размер/хотспот читаются
 * ПОСЛЕ pointer_shape. Клампы держат на экране ЦЕЛИКОМ текущий спрайт:
 * у стрелки это ровно прежнее поведение (хотспот (0,0)), у ресайз-форм
 * хотспот может не доехать до края экрана на полспрайта — как у Windows. */
static void cursor_move(int x, int y)
{
    const struct cursors *s;

    cursor_erase();
    cur_shape = pointer_shape(x, y);
    s = &CURSORS[cur_shape];
    if (x < s->hx) x = s->hx;
    if (y < s->hy) y = s->hy;
    if (x > fbw - s->w + s->hx) x = fbw - s->w + s->hx;
    if (y > fbh - s->h + s->hy) y = fbh - s->h + s->hy;
    cursor_put(x, y);
}

/* --- разбор /proc/fb ------------------------------------------------------- */

/* Считать десятичное число из строки (курсор *pp сдвигается наружу).
 * Возвращает -1, если цифры не идут. Нужен ровно он: в libc нет atoi/sscanf,
 * а строка «VBE 640 480 32 2560 4278190080» машиночитаема и статична. */
static int parse_dec(const char **pp)
{
    const char *p = *pp;
    int v = 0, got = 0;

    while (*p == ' ')
        p++;
    while (*p >= '0' && *p <= '9') {
        v = v * 10 + (*p - '0');
        p++;
        got = 1;
    }
    *pp = p;
    return got ? v : -1;
}

/* Монотонное время в сотых долях секунды из /proc/uptime.
 *
 * В libc нет time()/gettimeofday(), а RTC в ядре не заведён — поэтому
 * часы в панели задач честно показывают АПТАЙМ (UP), а не выдуманное
 * «время суток». Та же шкала меряет двойной клик. Читаем файл на каждое
 * событие: десятки байт, зато никакого нового syscall и никакой
 * глобальной переменной, которую пришлось бы синхронизировать. */
static uint32_t uptime_cs(void)
{
    char buf[32];
    const char *p = buf;
    int fd, n, sec, cs = 0, digits = 0;

    fd = open("\\proc\\uptime", O_RDONLY, 0);
    if (fd < 0)
        return 0;
    n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0)
        return 0;
    buf[n] = 0;

    sec = parse_dec(&p);
    if (sec < 0)
        return 0;
    if (*p == '.') {
        p++;
        while (*p >= '0' && *p <= '9' && digits < 2) {
            cs = cs * 10 + (*p - '0');
            digits++;
            p++;
        }
    }
    if (digits == 1)
        cs *= 10;                        /* «0.5» — это 50 сотых, не 5      */
    return (uint32_t)sec * 100u + (uint32_t)cs;
}

/* Прочитать /proc/fb и заполнить fbw/fbh/fbpitch/fbbpp/lfb.
 * Возвращает 1 — графика есть (VBE), 0 — текстовый режим (gui не нужен). */
static int fb_setup(void)
{
    char buf[128];
    int fd, n = 0, r;
    const char *p;
    uint32_t phys;

    fd = open("\\proc\\fb", O_RDONLY, 0);
    if (fd < 0)
        return 0;
    while ((r = read(fd, buf + n, sizeof(buf) - 1 - n)) > 0)
        n += r;
    close(fd);
    buf[n] = 0;

    p = buf;
    if (strncmp(p, "VBE ", 4) != 0)
        return 0;                        /* "TEXT" — пикселей нет            */
    p += 4;
    fbw     = parse_dec(&p);
    fbh     = parse_dec(&p);
    fbbpp   = parse_dec(&p);
    fbpitch = parse_dec(&p);
    phys    = (uint32_t)parse_dec(&p);

    if (fbw <= 0 || fbh <= 0 || (fbbpp != 32 && fbbpp != 24) || phys == 0)
        return 0;                        /* кривая строка — не рискуем       */

    /* VA = identity: страницы LFB отмечены VMM_USER (fb.c map_late), так что
     * пишем по физическому адресу напрямую. Это ЕДИНСТВЕННЫЙ доступ ring 3
     * к пикселям. */
    lfb = (volatile uint8_t *)phys;
    return 1;
}

/* --- размеры терминального буфера ------------------------------------------ */

#define T_COLS    72                    /* клеток по горизонтали в окне      */
#define T_ROWS    22                    /* видимых строк окна по умолчанию   */
#define T_SCROLL  200                   /* строк scrollback                  */

/* Сам кольцевой буфер теперь ЖИВЁТ В struct app (см. ниже): каждое окно
 * ведёт своё поле cell, чтобы открытые терминалы не делили одну историю. */

/* --- геометрия рабочего стола, приложений и меню -------------------------- */

static int taskbar_y;                    /* верх панели задач                 */
static int btn_x, btn_y, btn_w, btn_h;   /* кнопка «Пуск»                     */
static int dock_x0;                      /* левый край дока открытых окон     */

#define MIN_W    (24 * CELL_W + 4)       /* минимальный размер окна           */
#define MIN_H    (4 * CELL_H + 24)
#define TBH      20                      /* высота заголовка окна             */
#define TBB      16                      /* кнопка заголовка [–|□|X]          */

/* Плитка дока: рядом с «Пуск», по одной на живое окно. */
#define TILE_W   44
#define TILE_GAP 4

/* Как много окон: struct app ~185 КБ (scrollback + 64 КиБ Блокнота +
 * 64 КиБ отмены) → 4 = <750 КБ bss, для юзерленда это дёшево. Четыре
 * слота нужны Этапу 38: Проводник, Блокнот и Терминал должны жить вместе,
 * остаётся ещё один запасной. Больше — ок, просто стоит помнить о памяти:
 * каждая будущая парадигма окна добавит свой буфер. */
#define MAX_APPS 4

/* Этап 36: буфер «Блокнота». 64 КиБ — примерно в 16 раз больше прежних
 * 4 КиБ; файлы SFS и так ограничены 268 КиБ, а bss в юзерленде дешёвый.
 * Рядом лежит один снимок для Ctrl+Z (отмена последней группы правок). */
#define ED_MAX 65536

/* Этап 38: «Проводник» — каталог, история переходов и список файлов.
 * 64 имени по 64 байта — это 4 КБ на окно; имена SFS короче, но запас
 * не жалко. */
#define EX_ENT      64
#define EX_NAME_MAX 64
#define EX_HIST      8
#define EX_PATH_MAX 256

enum { APP_TERM, APP_EDIT, APP_EXPLORER }; /* терминал, блокнот, проводник   */

struct app {
    int  alive;                          /* окно существует, процесс запущен  */
    int  minimized;
    int  maximized;
    int  snap;                           /* 0/1/2 = нет/левая/правая половина */
    int  type;                           /* APP_TERM / APP_EDIT               */
    int  x, y, w, h;                     /* геометрия окна целиком            */
    int  rx, ry, rw, rh;                 /* restore-прямоугольник             */
    int  pid, in_fd, out_fd;             /* ребёнок и пайпы (только терминал) */
    char title[64];                     /* заголовок окна (UTF-8)            */
    int  curline, curcol, esc, scroll;   /* терминальный буфер и состояние    */
    int  new_output;                     /* вывод пришёл, пока смотрели вверх */
    int  sel_l0, sel_c0, sel_l1, sel_c1; /* выделение: якорь и конец в
                                          * АБСОЛЮТНЫХ номерах строк буфера
                                          * (переживает прокрутку); нет = -1 */
    uint32_t cell[T_SCROLL][T_COLS];     /* свой scrollback                   */

    /* Блокнот: отдельный буфер (терминальный cell не трогаем — типы окон
     * разные, а память struct app и так лежит в bss). Текст храним в
     * UTF-8, каретка — СМЕЩЕНИЕ В БАЙТАХ; стрелки ходят по символам. */
    char ed_text[ED_MAX];
    int  ed_len;
    int  ed_cur;                         /* каретка, байтовое смещение         */
    int  ed_anchor;                      /* якорь выделения или -1             */
    int  ed_top;                         /* первая видимая ЭКРАННАЯ строка     */
    int  ed_left;                        /* гориз. прокрутка (перенос выключен)*/
    int  ed_wrap;                        /* 1 = перенос по словам              */
    int  ed_dirty;                       /* были правки после сохранения       */
    int  ed_menu;                        /* -1 нет, 0 Файл, 1 Правка, 2 Формат */
    int  ed_menuhot;                     /* горячий пункт открытого меню       */
    char ed_file[72];                    /* путь файла ("" = Безымянный)       */
    char ed_undo[ED_MAX];                /* один снимок для Ctrl+Z             */
    int  ed_undo_len, ed_undo_cur, ed_undo_ok;
    int  ed_typing;                      /* серия набора = одна группа отмены  */
    int  ed_caret_on;                    /* фаза мигающей каретки              */

    /* Проводник: отдельное состояние каталога (терминальные клетки и
     * лист Блокнота не трогаем — окна разных типов живут в одном bss). */
    char ex_dir[EX_PATH_MAX];            /* текущий каталог (абсолютный)      */
    char ex_name[EX_ENT][EX_NAME_MAX];   /* имена: «..», каталоги, файлы      */
    unsigned char ex_type[EX_ENT];       /* DT_DIR / DT_REG                   */
    int  ex_count;
    int  ex_sel;                         /* выбранная строка                  */
    int  ex_scroll;                      /* первая видимая строка             */
    int  ex_hot_btn;                     /* кнопка панели под мышью или -1    */
    int  ex_hot_row;                     /* строка списка под мышью или -1    */
    char ex_hist[EX_HIST][EX_PATH_MAX];  /* история «Назад»                   */
    int  ex_hist_n;
    int  ex_choose;                      /* показан вопрос «Чем открыть?»     */
    char ex_choose_path[EX_PATH_MAX];    /* файл, который собирались открыть  */
};

static struct app apps[MAX_APPS];
static int app_focus = -1;               /* активное окно или −1              */
static int menu_open;
static int btn_hot;                      /* ховер «Пуск»                      */
static int menu_hot  = -1;               /* горячая строка меню или −1        */
static int dock_hot  = -1;               /* плитка дока под мышью или −1      */

static int drag_cmd;                     /* 0 = нет, иначе тянем мышью        */
static int drag_kind;                    /* 0 = ресайз (угол), 1 = перенос    */
static int drag_app;                     /* чьё окно тянем                    */
static int drag_mx, drag_my;             /* где нажали                        */
static int drag_w, drag_h;               /* базовый размер (ресайз)           */
static int drag_x, drag_y;               /* базовая позиция (перенос)         */
static int drag_snap;
static int mouse_gain = 100;
static int settings_open = 0;

static void settings_save(void)
{
    char buf[16];
    int pl = 0, v = mouse_gain, t = 0;
    char tmp[16];

    if (v == 0)
        tmp[t++] = '0';
    else {
        int x = v < 0 ? -v : v;
        while (x > 0) {
            tmp[t++] = (char)('0' + x % 10);
            x /= 10;
        }
        if (v < 0)
            buf[pl++] = '-';
    }
    while (t > 0)
        buf[pl++] = tmp[--t];
    buf[pl++] = '\n';
    buf[pl] = 0;
    int fd = open("/root/.gui-settings", O_WRONLY | O_CREAT | O_TRUNC, 0644);

    if (fd >= 0) {
        write(fd, buf, pl);
        close(fd);
    }
}

static void settings_load(void)
{
    char buf[16];
    int fd = open("/root/.gui-settings", O_RDONLY, 0);

    if (fd >= 0) {
        int n = read(fd, buf, sizeof(buf) - 1);
        int v = 0;

        if (n > 0) {
            buf[n] = 0;
            int i;
            for (i = 0; buf[i] >= '0' && buf[i] <= '9'; i++)
                v = v * 10 + (buf[i] - '0');
            if (v >= 10 && v <= 500)
                mouse_gain = v;
        }
        close(fd);
    }
}

                    /* зона Aero Snap под курсором       */

static int clock_sec = -1;               /* последняя нарисованная секунда    */
static uint32_t switcher_until;          /* Alt+Tab-оверлей жив до (сотые)    */

/* Двойной клик по титулбару: та же шкала /proc/uptime, окно 400 мс и
 * допуск 4 px (дрожание руки). Сбрасывается любым другим кликом. */
static int      last_tb_app = -1;
static int      last_tb_x, last_tb_y;
static uint32_t last_tb_cs;

static int notice_live;                  /* заметка об отказе — живёт до клика*/
static const char *notice_name;          /* какой пункт не выполнился         */

/* Тост — короткое уведомление об успехе (копирование/сохранение), в отличие
 * от notice_live (отказ живёт до клика). Гаснет по таймеру; toast_pending
 * просит цикл событий перерисовать кадр сразу после установки. */
static char     toast_msg[64];
static uint32_t toast_until;
static int      toast_err;
static int      toast_pending;

/* Заголовок контента: 2 px рамка + TBH заголовок сверху, 2 px снизу. */
static int win_cols(const struct app *a) { return (a->w - 4) / CELL_W; }
static int win_rows(const struct app *a) { return (a->h - 24) / CELL_H; }
static int win_cx(const struct app *a)   { return a->x + 2; }
static int win_cy(const struct app *a)   { return a->y + 2 + TBH; }

/* Кнопки заголовка справа: k=0 X (закрыть), k=1 □ (разворот), k=2 – (свернуть). */
static void tb_btn_rect(const struct app *a, int k, int *x, int *y, int *w, int *h)
{
    *w = TBB; *h = TBB;
    *x = a->x + a->w - 2 - TBB - k * (TBB + 2);
    *y = a->y + 2 + 2;
}

/* Угол ресайза: правый нижний, 12×12 внутри окна. */
static int grip_hit(const struct app *a, int x, int y)
{
    return x >= a->x + a->w - 12 && x < a->x + a->w &&
           y >= a->y + a->h - 12 && y < a->y + a->h;
}

/* Этап 33: ресайз за ЛЮБОЙ край и три остальных угла (правый нижний
 * ловит grip_hit). Стороны тяги: N/S/W/E и диагонали; полоса края —
 * 6 px изнутри рамки, угол — 12×12 (в углу срабатывает угол, не полоса:
 * углы проверяются первыми). Верхняя полоса — 4 px над титулбаром:
 * остальной титулбар остаётся переносом, а кнопки [–|□|X] проверяются
 * раньше всех зон и потому не резаются. */
enum { EZ_N = 3, EZ_S, EZ_W, EZ_E, EZ_NW, EZ_NE, EZ_SW };

static int edge_hit(const struct app *a, int x, int y)
{
    int cl = x < a->x + 12;                  /* углы — 12×12                  */
    int cr = x >= a->x + a->w - 12;
    int ct = y < a->y + 12;
    int cb = y >= a->y + a->h - 12;

    if (ct && cl)  return EZ_NW;
    if (ct && cr)  return EZ_NE;
    if (cb && cl)  return EZ_SW;
    /* Полосы уже углов: слева/справа/снизу 6 px, сверху 4 px (титулбар
     * живёт до переноса). Переменные углов здесь не годятся — полоса,
     * совпадающая с углом, съела бы драг выделения у левого края. */
    if (y < a->y + 4)              return EZ_N;
    if (y >= a->y + a->h - 6)      return EZ_S;
    if (x < a->x + 6)              return EZ_W;
    if (x >= a->x + a->w - 6)      return EZ_E;
    return 0;
}

/* Этап 34: край/угол → форма курсора, как у Windows: N/S — ↕, W/E — ↔,
 * угол NW и правый-нижний грип — ⤡ (SIZENWSE), углы NE/SW — ⤢. */
static int ez_shape(int ez)
{
    switch (ez) {
    case EZ_N: case EZ_S:   return CS_NS;
    case EZ_W: case EZ_E:   return CS_WE;
    case EZ_NW:             return CS_NWSE;
    case EZ_NE: case EZ_SW: return CS_NESW;
    }
    return CS_ARROW;
}

/* --- Aero Snap (Этап 35) --------------------------------------------------- */

/* Зоны примагничивания: верх — развернуть, левый/правый край — половина.
 * Углы намеренно отдаём половинам (как «край важнее верха»): так окно
 * никогда не прыгает в максимум, когда тянут к боковой границе. */
enum { SNAP_NONE, SNAP_LEFT, SNAP_RIGHT, SNAP_TOP };

static int snap_zone_at(int x, int y)
{
    if (x <= 2)
        return SNAP_LEFT;
    if (x >= fbw - 3)
        return SNAP_RIGHT;
    if (y <= 2 && x > 40 && x < fbw - 40)
        return SNAP_TOP;
    return SNAP_NONE;
}

/* Подсветка будущей геометрии: лёгкая заливка + рамка 2 px. Рисуется
 * ПОВЕРХ кадра после repaint_all; следующий repaint её полностью снимает
 * (поэтому отдельного «стереть превью» не нужно). */
static void snap_preview_rect(int zone, int *x, int *y, int *w, int *h)
{
    if (zone == SNAP_TOP) {
        *x = 1; *y = 1; *w = fbw - 2; *h = taskbar_y - 1;
    } else if (zone == SNAP_LEFT) {
        *x = 0; *y = 1; *w = fbw / 2; *h = taskbar_y - 1;
    } else {
        *x = fbw / 2; *y = 1; *w = fbw - fbw / 2; *h = taskbar_y - 1;
    }
}

static void draw_snap_preview(int zone)
{
    int x, y, w, h;

    snap_preview_rect(zone, &x, &y, &w, &h);
    rect(x, y, w, h, blend(COL_ACCENT, COL_WIN_BG, 34));
    rect(x, y, w, 2, COL_LINE_HI);
    rect(x, y + h - 2, w, 2, COL_LINE_HI);
    rect(x, y, 2, h, COL_LINE_HI);
    rect(x + w - 2, y, 2, h, COL_LINE_HI);
}

/* Меню «Пуск»: имя юзера, секции-подписи + пункты с действиями (ROW_USER
 * и ROW_LABEL не ховерятся и не кликаются). Пункты выбираются мышью или
 * стрелками ↑/↓ + Enter; Esc закрывает. Питание — те же бинари, что
 * из шелла: решение о правах принимает ядро по uid, gui лишь честно
 * показывает отказ на экране. «Останов» удалён по решению оператора: в
 * QEMU halt выглядит как замерший экран (питание-то остаётся), и его
 * путают с несработавшим выключением. */
enum { ROW_USER, ROW_LABEL, ROW_ITEM };
enum { MI_TERM, MI_EDIT, MI_EXPLORER, MI_REBOOT, MI_POWEROFF, MI_SWITCH, MI_LOGOFF, MI_SETTINGS };

struct menu_row {
    int         kind;
    const char *label;
    int         act;
};

static char g_user[16];                  /* имя вошедшего — строка 0 меню     */

static struct menu_row MENU[] = {
    { ROW_USER,  g_user,         0 },
    { ROW_LABEL, "Приложения",   0 },
    { ROW_ITEM,  "Терминал",     MI_TERM },
    { ROW_ITEM,  "Блокнот",      MI_EDIT },
    { ROW_ITEM,  "Проводник",    MI_EXPLORER },
    { ROW_LABEL, "Система",     0 },
    { ROW_ITEM,  "Настройки",   MI_SETTINGS },
    { ROW_LABEL, "Питание",      0 },
    { ROW_ITEM,  "Перезагрузка", MI_REBOOT },
    { ROW_ITEM,  "Выключить",    MI_POWEROFF },
    { ROW_LABEL, "Сеанс",        0 },
    { ROW_ITEM,  "Выйти из GUI", MI_LOGOFF },
};
#define MENU_N  ((int)(sizeof(MENU) / sizeof(MENU[0])))
#define MENU_W   200
#define MENU_ROW 20

static void menu_item_rect(int i, int *x, int *y, int *w, int *h)
{
    *x = btn_x;
    *w = MENU_W;
    *h = MENU_ROW;
    *y = taskbar_y - (MENU_N - i) * MENU_ROW;
}

/* Плитка дока с индексом k (нумерация подряд по живым приложениям). */
static void app_dock_rect(int k, int *x, int *y, int *w, int *h)
{
    *x = dock_x0 + k * (TILE_W + TILE_GAP);
    *y = btn_y;
    *w = TILE_W;
    *h = btn_h;
}

/* --- контекстные меню по ПКМ (Этап 35) ------------------------------------ */

enum { CTX_NONE, CTX_WIN, CTX_DESK };
enum { CX_MIN, CX_MAX, CX_CLOSE, CX_TERM, CX_EDIT, CX_EXPLORER };

#define CTX_W   164
#define CTX_ROW 20

static int ctx_kind = CTX_NONE;
static int ctx_app = -1;
static int ctx_x, ctx_y;
static int ctx_hot = -1;

static int ctx_count(void)
{
    return 3;                            /* у окна и стола по три пункта      */
}

static void ctx_item_rect(int i, int *x, int *y, int *w, int *h)
{
    *x = ctx_x;
    *y = ctx_y + i * CTX_ROW;
    *w = CTX_W;
    *h = CTX_ROW;
}

/* Открыть меню у точки (x,y), не выпуская его за стол и панель задач. */
static void ctx_open(int kind, int app, int x, int y)
{
    int h = (kind == CTX_WIN ? 3 : 2) * CTX_ROW;

    if (x + CTX_W > fbw - 2) x = fbw - CTX_W - 2;
    if (y + h > taskbar_y - 2) y = taskbar_y - h - 2;
    if (x < 2) x = 2;
    if (y < 2) y = 2;
    ctx_kind = kind;
    ctx_app  = app;
    ctx_x = x;
    ctx_y = y;
    ctx_hot = -1;
}

static const char *ctx_label(int i)
{
    if (ctx_kind == CTX_DESK) {
        if (i == 0) return "Терминал";
        if (i == 1) return "Блокнот";
        return "Проводник";
    }
    if (i == 0)
        return "Свернуть";
    if (i == 1)
        return apps[ctx_app].maximized ? "Восстановить" : "Развернуть";
    return "Закрыть";
}

/* --- терминальный буфер ВНУТРИ struct app ---------------------------------- */

/* Кольцевые индексы строки loopback: абсолютный номер → слот кольца. */
static void app_line_clear(struct app *a, int ln)
{
    int i = ln % T_SCROLL;

    if (i < 0)
        i += T_SCROLL;
    memset(a->cell[i], 0, T_COLS * sizeof(a->cell[0]));
}

/* Содержимое строки `ln` (абсолютный номер) — кольцевой индекс. */
static const uint32_t *app_line(const struct app *a, int ln)
{
    int i = ln % T_SCROLL;

    if (i < 0)
        i += T_SCROLL;
    return a->cell[i];
}

static uint32_t *app_line_mut(struct app *a, int ln)
{
    int i = ln % T_SCROLL;

    if (i < 0)
        i += T_SCROLL;
    return a->cell[i];
}

/* Сброс буфера приложения (при запуске нового sh). */
static void app_reset(struct app *a)
{
    memset(a->cell, 0, sizeof(a->cell));
    a->curline = a->curcol = 0;
    a->esc = 0;
    a->scroll = 0;
    a->new_output = 0;
    a->sel_l0 = -1;                      /* выделение тоже с чистого листа    */
}

/* Один символ вывода sh → буфер приложения. \n — новая строка, \r — в
 * начало, \b — назад, ESC[... — пропуск (цвета не интерпретируем, TODO). */
static void app_putc(struct app *a, uint32_t cp)
{
    if (a->esc) {                        /* внутри escape — глотаем до буквы  */
        if ((cp >= 'A' && cp <= 'Z') || (cp >= 'a' && cp <= 'z'))
            a->esc = 0;                  /* буква закрыла CSI                 */
        return;
    }
    if (cp == 0x1B) {                    /* ESC — вход в escape               */
        a->esc = 1;
        return;
    }
    if (cp == '\n') {
        a->curline++;
        a->curcol = 0;
        app_line_clear(a, a->curline);   /* новая строка, старая — мимо       */
        return;
    }
    if (cp == '\r') { a->curcol = 0; return; }
    if (cp == '\b') { if (a->curcol > 0) a->curcol--; return; }
    if (cp == '\t') {                    /* таб → ближайшая кратная 8         */
        a->curcol = (a->curcol + 8) & ~7;
        if (a->curcol >= T_COLS) {
            a->curcol = 0;
            a->curline++;
            app_line_clear(a, a->curline);
        }
        return;
    }
    if (cp < 32)
        return;                          /* прочие управляющие — мимо         */

    if (a->curcol >= T_COLS) {           /* строка переполнена — перенос      */
        a->curcol = 0;
        a->curline++;
        app_line_clear(a, a->curline);
    }
    app_line_mut(a, a->curline)[a->curcol] = cp;
    a->curcol++;
}

/* Кусок вывода sh → кодовые точки → буфер. Читает строго в границе buf+n,
 * чтобы оборванный посреди UTF-8 не скатился за конец буфера. */
static void app_feed(struct app *a, const char *chunk, int n)
{
    const char *p = chunk;
    const char *end = chunk + n;

    while (p < end) {
        uint32_t cp = utf8_next(&p, end);
        app_putc(a, cp);
    }
}

/* --- блокнот (APP_EDIT, Этап 36) ------------------------------------------ */

/* Полноценный «Блокнот» в духе Windows: белый лист, строка меню,
 * строка состояния, вертикальная/горизонтальная прокрутка, выделение
 * мышью и Shift+стрелками, Ctrl+C/X/V/A/Z, открытие и сохранение через
 * диалог с списком файлов, перенос по словам, подтверждение закрытия
 * несохранённого документа.
 *
 * Текст — UTF-8. Каретка хранится как БАЙТОВОЕ смещение, но стрелки и
 * Backspace ходят по КОДОВЫМ ТОЧКАМ (кириллица не рвётся пополам).
 * Экранная раскладка пересчитывается на лету: при включённом переносе
 * одна логическая строка может занимать несколько экранных.
 *
 * SIMPLIFIED (честно):
 *   · буфер 64 КиБ, один уровень отмены (Ctrl+Z отменяет последнюю
 *     группу набора/операцию, не всю историю);
 *   · кодировка только UTF-8; файл в CP866/UTF-16 покажет «?»;
 *   · Tab при наборе вставляет 4 пробела, чужие '\t' разворачиваются
 *     в 4-клеточные позиции;
 *   · в диалоге нет сортировки и подтверждения перезаписи — как в
 *     минимальном Проводнике, зато видно все файлы каталога.
 */

#define ED_MENU_H    20
#define ED_STATUS_H  16
#define ED_SBAR_W    12
#define ED_SBAR_H    12
#define ED_TAB       4
#define ED_NAME_MAX  64
#define EDLG_W       440
#define EDLG_H       300
#define EDLG_ENT     64

enum { EDA_NONE, EDA_CLOSE, EDA_NEW, EDA_OPEN };
enum { EDLG_NONE, EDLG_OPEN, EDLG_SAVE, EDLG_ASK };

/* Пункты меню: порядок совпадает с обработчиком ed_menu_action(). */
static const char *ED_F_ITEMS[5] = {
    "Новый", "Открыть...", "Сохранить", "Сохранить как...", "Выход"
};
static const char *ED_F_KEYS[5] = {
    "Ctrl+N", "Ctrl+O", "Ctrl+S", "", "Ctrl+W"
};
static const char *ED_E_ITEMS[5] = {
    "Отменить", "Вырезать", "Копировать", "Вставить", "Выделить всё"
};
static const char *ED_E_KEYS[5] = {
    "Ctrl+Z", "Ctrl+X", "Ctrl+C", "Ctrl+V", "Ctrl+A"
};
static const char *ED_M_NAMES[3] = { "Файл", "Правка", "Формат" };
static const int   ED_M_X[3]     = { 8, 56, 118 };

static void toast_show(const char *msg, int err);
static void app_close(int i);
static void repaint_all(void);
static int  app_spawn_editor(const char *path);
static int  app_spawn_script(const char *path);
static void gui_check_editor_request(void);
static void draw_app_window(struct app *a, int active);
static void draw_explorer_content(struct app *a);
static int  ex_dlg_active(void);
static void exdlg_draw(void);
static void exdlg_hover(int mx, int my);
static void exdlg_click(int x, int y);
static int  exdlg_key(uint8_t c);

/* Общий клипборд gui (Этап 32) — блокнот пользуется им же. */
#define CLIP_MAX 256
static char clip_buf[CLIP_MAX];
static int  clip_len;

/* --- маленькие строковые помощники ---------------------------------------- */

static char *ed_stpcpy(char *d, const char *s)
{
    while (*s)
        *d++ = *s++;
    *d = 0;
    return d;
}

static char *ed_putint(char *p, int v)
{
    char t[12];
    int n = 0;

    if (v < 0) {
        *p++ = '-';
        v = -v;
    }
    do {
        t[n++] = (char)('0' + v % 10);
        v /= 10;
    } while (v > 0);
    while (n > 0)
        *p++ = t[--n];
    *p = 0;
    return p;
}

/* Нарисовать строку с жёстким правым пределом (для длинных имён файлов
 * и заголовка окна). Возврат — x после последнего нарисованного глифа. */
static int text_clip(int x, int y, int maxx, const char *s,
                     uint32_t fg, uint32_t bg)
{
    while (*s) {
        uint32_t cp = utf8_next(&s, NULL);
        const struct font_glyph *g = font_lookup(cp);

        if (x + g->width > maxx)
            break;
        x += glyph(x, y, cp, fg, bg);
    }
    return x;
}

/* --- UTF-8 и буфер --------------------------------------------------------- */

static int ed_min(int a, int b) { return a < b ? a : b; }

static int ed_cp_len(const char *p, const char *end)
{
    const char *q = p;

    utf8_next(&q, end);
    if (q <= p)
        q = p + 1;
    return (int)(q - p);
}

static int ed_prev_pos(const struct app *a, int pos)
{
    if (pos <= 0)
        return 0;
    pos--;
    while (pos > 0 && ((unsigned char)a->ed_text[pos] & 0xC0) == 0x80)
        pos--;
    return pos;
}

static int ed_next_pos(const struct app *a, int pos)
{
    if (pos >= a->ed_len)
        return a->ed_len;
    return ed_min(a->ed_len, pos + ed_cp_len(a->ed_text + pos,
                                             a->ed_text + a->ed_len));
}

/* Сколько байт можно скопировать, не разрезав UTF-8: CLIP_MAX мал,
 * а кириллица двухбайтная. Если предел попал внутрь кодовой точки,
 * отступаем к её началу (лучше скопировать меньше, чем сломать знак). */
static int ed_clip_fit(const char *p, int n)
{
    while (n > 0 && ((unsigned char)p[n] & 0xC0) == 0x80)
        n--;
    return n;
}

static int ed_is_word(uint32_t cp)
{
    if (cp >= 0x80)
        return 1;                        /* кириллица и прочее — «буква»      */
    if (cp >= '0' && cp <= '9')
        return 1;
    if (cp >= 'A' && cp <= 'Z')
        return 1;
    if (cp >= 'a' && cp <= 'z')
        return 1;
    return cp == '_';
}

static int ed_word_left(const struct app *a, int pos)
{
    int p = pos;

    while (p > 0) {
        int q = ed_prev_pos(a, p);
        const char *s = a->ed_text + q;
        uint32_t cp = utf8_next(&s, a->ed_text + a->ed_len);

        if (ed_is_word(cp))
            break;
        p = q;
    }
    while (p > 0) {
        int q = ed_prev_pos(a, p);
        const char *s = a->ed_text + q;
        uint32_t cp = utf8_next(&s, a->ed_text + a->ed_len);

        if (!ed_is_word(cp))
            break;
        p = q;
    }
    return p;
}

static int ed_word_right(const struct app *a, int pos)
{
    int p = pos;

    while (p < a->ed_len) {
        const char *s = a->ed_text + p;
        uint32_t cp = utf8_next(&s, a->ed_text + a->ed_len);

        if (ed_is_word(cp))
            break;
        p = ed_next_pos(a, p);
    }
    while (p < a->ed_len) {
        const char *s = a->ed_text + p;
        uint32_t cp = utf8_next(&s, a->ed_text + a->ed_len);

        if (!ed_is_word(cp))
            break;
        p = ed_next_pos(a, p);
    }
    return p;
}

static void ed_sel_range(const struct app *a, int *s, int *e)
{
    *s = a->ed_cur;
    *e = a->ed_cur;
    if (a->ed_anchor < 0 || a->ed_anchor == a->ed_cur)
        return;
    if (a->ed_anchor < a->ed_cur) {
        *s = a->ed_anchor;
        *e = a->ed_cur;
    } else {
        *s = a->ed_cur;
        *e = a->ed_anchor;
    }
}

static int ed_sel_nonempty(const struct app *a)
{
    return a->ed_anchor >= 0 && a->ed_anchor != a->ed_cur;
}

static void ed_dirty(struct app *a)
{
    a->ed_dirty = 1;
}

/* Один снимок для Ctrl+Z. ed_typing склеивает серию набранных символов
 * в одну отменяемую операцию; всё остальное отменяется по одной штуке. */
static void ed_snapshot(struct app *a, int group)
{
    if (group && a->ed_typing && a->ed_undo_ok)
        return;
    memcpy(a->ed_undo, a->ed_text, (size_t)a->ed_len);
    a->ed_undo_len = a->ed_len;
    a->ed_undo_cur = a->ed_cur;
    a->ed_undo_ok = 1;
    a->ed_typing = group;
}

static void ed_del_raw(struct app *a, int s, int e)
{
    if (s < 0) s = 0;
    if (e > a->ed_len) e = a->ed_len;
    if (e <= s)
        return;
    memmove(a->ed_text + s, a->ed_text + e,
            (size_t)(a->ed_len - e));
    a->ed_len -= e - s;
    if (a->ed_cur > e)
        a->ed_cur -= e - s;
    else if (a->ed_cur > s)
        a->ed_cur = s;
    if (a->ed_anchor >= 0) {
        if (a->ed_anchor > e)
            a->ed_anchor -= e - s;
        else if (a->ed_anchor > s)
            a->ed_anchor = s;
    }
}

static void ed_del_sel_raw(struct app *a)
{
    int s, e;

    ed_sel_range(a, &s, &e);
    if (e > s)
        ed_del_raw(a, s, e);
    a->ed_anchor = -1;
}

static void ed_ins_raw(struct app *a, const char *buf, int n)
{
    if (n <= 0 || a->ed_len + n >= ED_MAX)
        return;
    if (a->ed_cur < 0) a->ed_cur = 0;
    if (a->ed_cur > a->ed_len) a->ed_cur = a->ed_len;
    memmove(a->ed_text + a->ed_cur + n, a->ed_text + a->ed_cur,
            (size_t)(a->ed_len - a->ed_cur));
    memcpy(a->ed_text + a->ed_cur, buf, (size_t)n);
    a->ed_len += n;
    a->ed_cur += n;
    ed_dirty(a);
}

static void ed_insert_char(struct app *a, char ch)
{
    ed_snapshot(a, 1);
    if (ed_sel_nonempty(a))
        ed_del_sel_raw(a);
    ed_ins_raw(a, &ch, 1);
    a->ed_typing = 1;
}

static void ed_insert_text(struct app *a, const char *buf, int n)
{
    ed_snapshot(a, 0);
    ed_del_sel_raw(a);
    ed_ins_raw(a, buf, n);
    a->ed_typing = 0;
}

static void ed_backspace(struct app *a)
{
    if (ed_sel_nonempty(a)) {
        ed_snapshot(a, 0);
        ed_del_sel_raw(a);
        a->ed_typing = 0;
        ed_dirty(a);
        return;
    }
    if (a->ed_cur <= 0)
        return;
    ed_snapshot(a, 1);
    ed_del_raw(a, ed_prev_pos(a, a->ed_cur), a->ed_cur);
    a->ed_typing = 1;
    ed_dirty(a);
}

static void ed_delete(struct app *a)
{
    if (ed_sel_nonempty(a)) {
        ed_snapshot(a, 0);
        ed_del_sel_raw(a);
        a->ed_typing = 0;
        ed_dirty(a);
        return;
    }
    if (a->ed_cur >= a->ed_len)
        return;
    ed_snapshot(a, 0);
    ed_del_raw(a, a->ed_cur, ed_next_pos(a, a->ed_cur));
    a->ed_typing = 0;
    ed_dirty(a);
}

static void ed_undo(struct app *a)
{
    if (!a->ed_undo_ok) {
        toast_show("Нечего отменять", 1);
        return;
    }
    memcpy(a->ed_text, a->ed_undo, (size_t)a->ed_undo_len);
    a->ed_len = a->ed_undo_len;
    a->ed_cur = a->ed_undo_cur;
    a->ed_anchor = -1;
    a->ed_undo_ok = 0;
    a->ed_typing = 0;
    ed_dirty(a);
}

/* --- экранная раскладка ---------------------------------------------------- */

static int ed_cols(const struct app *a)
{
    int w = a->w - 4 - ED_SBAR_W;

    if (w < CELL_W)
        w = CELL_W;
    return w / CELL_W;
}

static int ed_rows(const struct app *a)
{
    int h = a->h - 24 - ED_MENU_H - ED_STATUS_H;

    if (!a->ed_wrap)
        h -= ED_SBAR_H;
    if (h < CELL_H)
        h = CELL_H;
    return h / CELL_H;
}

static int ed_cx(const struct app *a) { return a->x + 2; }
static int ed_cy(const struct app *a) { return a->y + 2 + TBH + ED_MENU_H; }

/* Геометрия одной экранной строки, начинающейся с байта start.
 * next < 0 — это последняя строка документа. При переносе по словам
 * пробел остаётся в конце строки (как в Блокноте Windows). */
static void ed_visual(const struct app *a, int start, int *ve, int *next)
{
    int len = a->ed_len;
    int le = start;
    int cols = ed_cols(a);
    int p, col, last_space;

    while (le < len && a->ed_text[le] != '\n')
        le++;
    if (!a->ed_wrap) {
        *ve = le;
        *next = le < len ? le + 1 : -1;
        return;
    }
    p = start;
    col = 0;
    last_space = -1;
    while (p < le) {
        const char *q = a->ed_text + p;
        const char *end = a->ed_text + le;
        uint32_t cp = utf8_next(&q, end);
        int adv = cp == '\t' ? ED_TAB - (col % ED_TAB) : 1;

        if (col + adv > cols)
            break;
        p += (int)(q - (a->ed_text + p));
        col += adv;
        if (cp == ' ')
            last_space = p;
    }
    if (p >= le) {
        *ve = le;
        *next = le < len ? le + 1 : -1;
        return;
    }
    if (last_space > start)
        p = last_space;
    if (p <= start) {                    /* одно слово длиннее окна          */
        const char *q = a->ed_text + start;
        const char *end = a->ed_text + le;

        utf8_next(&q, end);
        p = (int)(q - a->ed_text);
        if (p <= start)
            p = ed_next_pos(a, start);
    }
    *ve = p;
    *next = p;
}

static int ed_visual_count(const struct app *a)
{
    int n = 0, p = 0;

    for (;;) {
        int ve, nx;

        ed_visual(a, p, &ve, &nx);
        n++;
        if (nx < 0 || nx <= p)
            break;
        p = nx;
        if (n > ED_MAX)
            break;
    }
    return n;
}

static int ed_col_to(const struct app *a, int start, int pos)
{
    int p = start, col = 0;

    while (p < pos && p < a->ed_len) {
        const char *q = a->ed_text + p;
        uint32_t cp = utf8_next(&q, a->ed_text + a->ed_len);
        int adv = cp == '\t' ? ED_TAB - (col % ED_TAB) : 1;

        p = (int)(q - a->ed_text);
        col += adv;
    }
    return col;
}

static void ed_caret_vis(const struct app *a, int pos, int *vline, int *vcol)
{
    int v = 0, p = 0;

    if (pos < 0) pos = 0;
    if (pos > a->ed_len) pos = a->ed_len;
    for (;;) {
        int ve, nx;

        ed_visual(a, p, &ve, &nx);
        if (pos < nx || nx < 0) {
            *vline = v;
            *vcol = ed_col_to(a, p, pos);
            return;
        }
        v++;
        p = nx;
        if (p > a->ed_len)
            break;
    }
    *vline = v;
    *vcol = 0;
}

static int ed_pos_visual(const struct app *a, int line, int col)
{
    int v = 0, p = 0;

    if (line < 0)
        line = 0;
    if (col < 0)
        col = 0;
    for (;;) {
        int ve, nx, q, c = 0;

        ed_visual(a, p, &ve, &nx);
        if (v == line) {
            q = p;
            while (q < ve) {
                const char *s = a->ed_text + q;
                uint32_t cp = utf8_next(&s, a->ed_text + ve);
                int adv = cp == '\t' ? ED_TAB - (c % ED_TAB) : 1;

                if (c + adv > col)
                    break;
                c += adv;
                q = (int)(s - a->ed_text);
            }
            return q;
        }
        if (nx < 0)
            break;
        v++;
        p = nx;
    }
    return a->ed_len;
}

static void ed_follow(struct app *a)
{
    int vl, vc, rows = ed_rows(a);

    if (rows < 1)
        rows = 1;
    ed_caret_vis(a, a->ed_cur, &vl, &vc);
    if (vl < a->ed_top)
        a->ed_top = vl;
    if (vl >= a->ed_top + rows)
        a->ed_top = vl - rows + 1;
    if (a->ed_top < 0)
        a->ed_top = 0;
    if (a->ed_wrap)
        a->ed_left = 0;
    else {
        int cols = ed_cols(a);

        if (vc < a->ed_left)
            a->ed_left = vc;
        if (vc >= a->ed_left + cols)
            a->ed_left = vc - cols + 1;
        if (a->ed_left < 0)
            a->ed_left = 0;
    }
}

static void ed_scroll_lines(struct app *a, int delta)
{
    int total = ed_visual_count(a);
    int rows = ed_rows(a);

    a->ed_top += delta;
    if (a->ed_top > total - rows)
        a->ed_top = total - rows;
    if (a->ed_top < 0)
        a->ed_top = 0;
}

/* --- файлы ----------------------------------------------------------------- */

static void ed_set_title(struct app *a)
{
    const char *name = a->ed_file[0] ? a->ed_file : "Безымянный";
    const char *base = name;
    const char *p;
    char *d;

    for (p = name; *p; p++)
        if (*p == '/' || *p == '\\')
            base = p + 1;
    d = ed_stpcpy(a->title, "Блокнот - ");
    {
        int n = 0;

        while (base[n] && n < 44 && d - a->title < (int)sizeof(a->title) - 2) {
            *d++ = base[n++];
        }
        *d = 0;
    }
}

static int ed_load(struct app *a, const char *path)
{
    int fd, n, got = 0;

    fd = open(path, O_RDONLY, 0);
    if (fd < 0) {
        printf("gui: editor: cannot open %s (%d)\n", path, fd);
        flush();
        toast_show("Не удалось открыть файл", 1);
        return 0;
    }
    while (got < ED_MAX - 1) {
        n = read(fd, a->ed_text + got, ED_MAX - 1 - got);
        if (n <= 0)
            break;
        got += n;
    }
    /* CRLF → LF: в RedCatOS тексты родные LF, а блокнот не должен
     * показывать невидимый '\r' как «?». */
    {
        int w = 0;

        for (int i = 0; i < got; i++)
            if (a->ed_text[i] != '\r')
                a->ed_text[w++] = a->ed_text[i];
        got = w;
    }
    close(fd);
    a->ed_len = got;
    a->ed_cur = 0;
    a->ed_anchor = -1;
    a->ed_top = 0;
    a->ed_left = 0;
    a->ed_dirty = 0;
    a->ed_undo_ok = 0;
    a->ed_typing = 0;
    a->ed_caret_on = 1;
    if (strlen(path) >= sizeof(a->ed_file))
        path = "notes.txt";
    strcpy(a->ed_file, path);
    ed_set_title(a);
    printf("gui: editor: opened %d bytes from %s\n", got, a->ed_file);
    flush();
    if (n > 0 || got >= ED_MAX - 1)
        toast_show("Файл обрезан: 64 КиБ", 1);
    return 1;
}

static int ed_write_file(struct app *a, const char *path)
{
    int fd, off = 0, rc = 0;

    if (!path || !*path) {
        toast_show("Сначала выберите имя", 1);
        return 0;
    }
    fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        printf("gui: editor: cannot save %s (%d)\n", path, fd);
        flush();
        toast_show("Файл не сохранён", 1);
        return 0;
    }
    while (off < a->ed_len) {
        int n = write(fd, a->ed_text + off, a->ed_len - off);

        if (n <= 0) {
            rc = n < 0 ? n : -1;
            break;
        }
        off += n;
    }
    close(fd);
    if (rc < 0) {
        printf("gui: editor: write failed (%d)\n", rc);
        flush();
        toast_show("Файл не сохранён", 1);
        return 0;
    }
    if (strlen(path) < sizeof(a->ed_file))
        strcpy(a->ed_file, path);
    a->ed_dirty = 0;
    a->ed_caret_on = 1;
    ed_set_title(a);
    printf("gui: editor: saved %d bytes to %s\n", a->ed_len, a->ed_file);
    flush();
    toast_show("Сохранено", 0);
    return 1;
}

/* --- диалоги открытия/сохранения/подтверждения ----------------------------- */

static int  edlg_kind = EDLG_NONE;
static int  edlg_app = -1;
static int  edlg_ask_act = EDA_NONE;
static int  ed_pending_act = EDA_NONE;
static int  ed_pending_app = -1;

static char edlg_dir[160];
static char edlg_name[ED_NAME_MAX];
static int  edlg_namelen;
static char edlg_ent[EDLG_ENT][40];
static int  edlg_typ[EDLG_ENT];
static int  edlg_n, edlg_sel, edlg_scroll;
static int  edlg_hot;
static int  edlg_last_cs, edlg_last_row;

static int ed_dlg_active(void) { return edlg_kind != EDLG_NONE; }

static void edlg_draw(void);
static void edlg_refresh(void);

static void edlg_path(const char *name, char *out, int cap)
{
    char *d = out;

    if (!name || !*name) {
        out[0] = 0;
        return;
    }
    if (name[0] == '/') {
        int i = 0;

        while (name[i] && i < cap - 1) {
            out[i] = name[i];
            i++;
        }
        out[i] = 0;
        return;
    }
    for (int i = 0; edlg_dir[i] && d - out < cap - 1; i++)
        *d++ = edlg_dir[i];
    if (d > out && d[-1] != '/' && d - out < cap - 1)
        *d++ = '/';
    while (*name && d - out < cap - 1)
        *d++ = *name++;
    *d = 0;
}

static void edlg_parent(void)
{
    char *p = strrchr(edlg_dir, '/');

    if (!p)
        return;
    if (p == edlg_dir)
        edlg_dir[1] = 0;
    else
        *p = 0;
}

static void edlg_add(const char *name, int type)
{
    if (edlg_n >= EDLG_ENT)
        return;
    strcpy(edlg_ent[edlg_n], name);
    edlg_typ[edlg_n] = type;
    edlg_n++;
}

static void edlg_refresh(void)
{
    char buf[1024];
    int fd, n, off = 0;

    edlg_n = 0;
    edlg_sel = 0;
    edlg_scroll = 0;
    if (strcmp(edlg_dir, "/") != 0)
        edlg_add("..", DT_DIR);
    fd = open(edlg_dir[0] ? edlg_dir : ".", O_RDONLY, 0);
    if (fd < 0)
        return;
    while ((n = getdents(fd, buf, sizeof(buf))) > 0) {
        off = 0;
        while (off < n) {
            struct linux_dirent *d = (struct linux_dirent *)(buf + off);

            if (d->d_reclen < 12 || off + d->d_reclen > n)
                break;
            if (strcmp(d->d_name, ".") != 0 &&
                strcmp(d->d_name, "..") != 0 && d->d_name[0])
                edlg_add(d->d_name, D_TYPE(d) == DT_DIR ? DT_DIR : DT_REG);
            off += d->d_reclen;
        }
    }
    close(fd);
}


static void edlg_open(int i, int kind, const char *init)
{
    struct app *a = &apps[i];

    if (!a->alive || a->type != APP_EDIT)
        return;
    if (getcwd(edlg_dir, sizeof(edlg_dir)) < 0)
        strcpy(edlg_dir, "/");
    edlg_kind = kind;
    edlg_app = i;
    edlg_hot = -1;
    edlg_last_cs = -1;
    edlg_last_row = -1;
    if (init && *init) {
        const char *base = init;
        const char *p;

        for (p = init; *p; p++)
            if (*p == '/' || *p == '\\')
                base = p + 1;
        /* «Сохранить как» для /etc/motd должен открыться в /etc, а не в
         * текущем каталоге шелла. Для относительного имени — cwd. */
        if (base > init) {
            int n = (int)(base - init);

            if (n > 1 && init[n - 1] == '/')
                n--;
            if (n >= (int)sizeof(edlg_dir))
                n = (int)sizeof(edlg_dir) - 1;
            for (int k = 0; k < n; k++)
                edlg_dir[k] = init[k];
            edlg_dir[n] = 0;
            if (n == 0)
                strcpy(edlg_dir, "/");
        }
        {
            int k = 0;

            while (base[k] && k < (int)sizeof(edlg_name) - 1) {
                edlg_name[k] = base[k];
                k++;
            }
            edlg_name[k] = 0;
        }
    } else {
        edlg_name[0] = 0;
    }
    edlg_namelen = (int)strlen(edlg_name);
    edlg_refresh();
    repaint_all();
    printf("gui: editor: dialog %s in %s\n",
           kind == EDLG_SAVE ? "save" : "open", edlg_dir);
    flush();
}

static void edlg_close(void)
{
    edlg_kind = EDLG_NONE;
    edlg_app = -1;
    edlg_ask_act = EDA_NONE;
    ed_pending_act = EDA_NONE;
    ed_pending_app = -1;
    repaint_all();
}

static void edlg_ask(int i, int act)
{
    edlg_kind = EDLG_ASK;
    edlg_app = i;
    edlg_ask_act = act;
    printf("gui: editor: prompt save changes\n");
    flush();
    repaint_all();
}

/* После успешного «Сохранить как» из подтверждения нужно продолжить
 * действие, из-за которого диалог и появился (закрыть/создать/открыть). */
static void ed_do_pending(void)
{
    int act = ed_pending_act;
    int i = ed_pending_app;

    ed_pending_act = EDA_NONE;
    ed_pending_app = -1;
    if (i < 0 || !apps[i].alive)
        return;
    if (act == EDA_CLOSE)
        app_close(i);
    else if (act == EDA_NEW) {
        struct app *a = &apps[i];

        a->ed_len = 0;
        a->ed_cur = 0;
        a->ed_anchor = -1;
        a->ed_top = 0;
        a->ed_left = 0;
        a->ed_dirty = 0;
        a->ed_undo_ok = 0;
        a->ed_typing = 0;
        a->ed_file[0] = 0;
        ed_set_title(a);
        printf("gui: editor: new\n");
        flush();
    } else if (act == EDA_OPEN) {
        edlg_open(i, EDLG_OPEN, "");
    }
}

static void ed_new(int i)
{
    struct app *a = &apps[i];

    a->ed_len = 0;
    a->ed_cur = 0;
    a->ed_anchor = -1;
    a->ed_top = 0;
    a->ed_left = 0;
    a->ed_dirty = 0;
    a->ed_undo_ok = 0;
    a->ed_typing = 0;
    a->ed_file[0] = 0;
    ed_set_title(a);
    printf("gui: editor: new\n");
    flush();
    repaint_all();
}

static void ed_save_action(int i)
{
    struct app *a = &apps[i];

    if (a->ed_file[0])
        ed_write_file(a, a->ed_file);
    else
        edlg_open(i, EDLG_SAVE, "notes.txt");
    repaint_all();
}

static void ed_perform(int i, int act)
{
    if (act == EDA_CLOSE)
        app_close(i);
    else if (act == EDA_NEW)
        ed_new(i);
    else if (act == EDA_OPEN)
        edlg_open(i, EDLG_OPEN, "");
}

static void ed_request(int i, int act)
{
    struct app *a = &apps[i];

    if (!a->ed_dirty) {
        ed_perform(i, act);
        return;
    }
    edlg_ask(i, act);
}

static void ed_close_request(int i)
{
    if (i >= 0 && apps[i].alive && apps[i].type == APP_EDIT)
        ed_request(i, EDA_CLOSE);
}

static void edlg_activate(void)
{
    struct app *a = &apps[edlg_app];
    char path[220];
    int idx = -1;

    if (!a->alive || a->type != APP_EDIT) {
        edlg_close();
        return;
    }
    if (edlg_name[0]) {
        edlg_path(edlg_name, path, sizeof(path));
        /* Если набрано имя каталога из списка (в т.ч. «..»), это переход,
         * а не попытка открыть каталог как файл. */
        for (int k = 0; k < edlg_n; k++) {
            int n = (int)strlen(edlg_name);

            if (n > 0 && edlg_name[n - 1] == '/')
                n--;
            if ((int)strlen(edlg_ent[k]) == n &&
                strncmp(edlg_ent[k], edlg_name, (size_t)n) == 0) {
                idx = k;
                break;
            }
        }
    } else {
        /* Поле пустое. В «Открыть» это выбор строки списка, а в
         * «Сохранить как» — ошибка: иначе Enter молча перезаписал бы
         * случайно подсвеченный файл (а «..» увели бы в каталог). */
        int row = edlg_sel;

        if (edlg_kind == EDLG_SAVE) {
            toast_show("Введите имя файла", 1);
            return;
        }
        if (row < 0 || row >= edlg_n) {
            toast_show("Выберите файл", 1);
            return;
        }
        edlg_path(edlg_ent[row], path, sizeof(path));
        idx = row;
    }
    if (idx >= 0 && edlg_typ[idx] == DT_DIR) {
        if (strcmp(edlg_ent[idx], "..") == 0)
            edlg_parent();
        else {
            if (strlen(edlg_dir) + strlen(edlg_ent[idx]) + 2 >= sizeof(edlg_dir))
                return;
            {
                char *d = edlg_dir + strlen(edlg_dir);

                if (strcmp(edlg_dir, "/") != 0)
                    *d++ = '/';
                ed_stpcpy(d, edlg_ent[idx]);
            }
        }
        edlg_name[0] = 0;
        edlg_namelen = 0;
        edlg_refresh();
        repaint_all();
        return;
    }
    if (edlg_kind == EDLG_OPEN) {
        if (ed_load(a, path)) {
            edlg_kind = EDLG_NONE;
            edlg_app = -1;
            if (ed_pending_act != EDA_NONE)
                ed_do_pending();
            else
                repaint_all();
        }
    } else if (edlg_kind == EDLG_SAVE) {
        if (ed_write_file(a, path)) {
            edlg_kind = EDLG_NONE;
            edlg_app = -1;
            if (ed_pending_act != EDA_NONE)
                ed_do_pending();
            else
                repaint_all();
        }
    }
}

static void edlg_ask_answer(int yes)
{
    struct app *a = &apps[edlg_app];
    int act = edlg_ask_act;

    edlg_kind = EDLG_NONE;
    edlg_app = -1;
    edlg_ask_act = EDA_NONE;
    if (!a->alive || a->type != APP_EDIT)
        return;
    if (!yes) {
        ed_perform((int)(a - apps), act);
        repaint_all();
        return;
    }
    if (a->ed_file[0]) {
        if (ed_write_file(a, a->ed_file)) {
            ed_perform((int)(a - apps), act);
        }
        repaint_all();
    } else {
        ed_pending_act = act;
        ed_pending_app = (int)(a - apps);
        edlg_open((int)(a - apps), EDLG_SAVE, "notes.txt");
    }
}

/* --- отрисовка ------------------------------------------------------------- */

static void ed_menu_rect(const struct app *a, int m, int item,
                         int *x, int *y, int *w, int *h)
{
    *x = a->x + 6 + ED_M_X[m] - 4;
    *y = ed_cy(a) + item * 20;
    *w = 224;
    *h = 20;
}


static int ed_menu_count(int m)
{
    return m == 0 ? 5 : (m == 1 ? 5 : 1);
}

static int ed_menu_enabled(const struct app *a, int m, int item)
{
    if (m == 1) {
        if (item == 0) return a->ed_undo_ok;
        if (item == 1 || item == 2) return ed_sel_nonempty(a);
        if (item == 3) return clip_len > 0;
        if (item == 4) return a->ed_len > 0;
    }
    return 1;
}

static void ed_action(int i, int m, int item)
{
    struct app *a = &apps[i];

    a->ed_menu = -1;
    a->ed_menuhot = -1;
    if (m == 0) {
        if (item == 0) ed_request(i, EDA_NEW);
        else if (item == 1) ed_request(i, EDA_OPEN);
        else if (item == 2) ed_save_action(i);
        else if (item == 3) edlg_open(i, EDLG_SAVE, a->ed_file);
        else if (item == 4) ed_request(i, EDA_CLOSE);
    } else if (m == 1) {
        if (item == 0) ed_undo(a);
        else if (item == 1) {              /* Вырезать                       */
            int s, e;

            ed_sel_range(a, &s, &e);
            if (e > s) {
                int n = ed_clip_fit(a->ed_text + s,
                                    ed_min(e - s, CLIP_MAX - 1));

                memcpy(clip_buf, a->ed_text + s, (size_t)n);
                clip_len = n;
                ed_snapshot(a, 0);
                ed_del_sel_raw(a);
                a->ed_typing = 0;
                ed_dirty(a);
            }
        } else if (item == 2) {            /* Копировать                     */
            int s, e;

            ed_sel_range(a, &s, &e);
            if (e > s) {
                clip_len = ed_min(e - s, CLIP_MAX - 1);
                memcpy(clip_buf, a->ed_text + s, (size_t)clip_len);
                toast_show("Скопировано", 0);
            }
        } else if (item == 3) {            /* Вставить                       */
            if (clip_len > 0)
                ed_insert_text(a, clip_buf, clip_len);
        } else if (item == 4) {            /* Выделить всё                   */
            a->ed_anchor = 0;
            a->ed_cur = a->ed_len;
            ed_follow(a);
        }
    } else if (m == 2 && item == 0) {      /* Перенос по словам              */
        a->ed_wrap = !a->ed_wrap;
        a->ed_left = 0;
        a->ed_top = 0;
        ed_follow(a);
    }
    repaint_all();
}

static void ed_draw_menu(struct app *a)
{
    int by = a->y + 2 + TBH;

    rect(a->x + 2, by, a->w - 4, ED_MENU_H, COL_EDIT_BAR);
    rect(a->x + 2, by + ED_MENU_H - 1, a->w - 4, 1, COL_EDIT_EDGE);
    for (int m = 0; m < 3; m++) {
        int x = a->x + ED_M_X[m];
        int hot = a->ed_menu == m;

        if (hot)
            rect(x - 4, by + 2,
                 utf8_codepoints(ED_M_NAMES[m]) * CELL_W + 8,
                 ED_MENU_H - 4, COL_EDIT_SEL);
        text(x, by + 2, ED_M_NAMES[m],
             hot ? COL_EDIT_SELT : COL_EDIT_FG, 0xFFFFFFFFu);
    }
    if (a->ed_menu >= 0) {
        int m = a->ed_menu;
        int n = ed_menu_count(m);

        shadow_rect(a->x + 6 + ED_M_X[m] - 4, ed_cy(a), 224, n * 20 + 2, 90);
        rect(a->x + 6 + ED_M_X[m] - 4, ed_cy(a), 224, n * 20 + 2,
             COL_EDIT_EDGE);
        rect(a->x + 6 + ED_M_X[m] - 3, ed_cy(a) + 1, 222, n * 20,
             COL_EDIT_BAR);
        for (int i = 0; i < n; i++) {
            int x = a->x + 6 + ED_M_X[m] + 2;
            int y = ed_cy(a) + i * 20 + 2;
            int en = ed_menu_enabled(a, m, i);
            const char *label;
            const char *key;

            if (m == 0) { label = ED_F_ITEMS[i]; key = ED_F_KEYS[i]; }
            else if (m == 1) { label = ED_E_ITEMS[i]; key = ED_E_KEYS[i]; }
            else { label = "Перенос по словам"; key = a->ed_wrap ? "вкл" : "выкл"; }

            if (i == a->ed_menuhot && en)
                rect(x - 2, y - 2, 220, 20, COL_EDIT_SEL);
            text(x + (m == 1 ? 0 : 0), y,
                 label, !en ? COL_EDIT_DIM :
                 (i == a->ed_menuhot ? COL_EDIT_SELT : COL_EDIT_FG),
                 0xFFFFFFFFu);
            if (key && *key)
                text(x + 200 - (int)strlen(key) * CELL_W, y, key,
                     !en ? COL_EDIT_DIM :
                     (i == a->ed_menuhot ? COL_EDIT_SELT : COL_EDIT_DIM),
                     0xFFFFFFFFu);
        }
    }
}

static void ed_draw_status(struct app *a)
{
    int line = 1, col = 1, total = 0;
    int y = a->y + a->h - 2 - ED_STATUS_H;
    char buf[96];
    char *p;

    for (int i = 0; i < a->ed_cur && i < a->ed_len; ) {
        const char *q = a->ed_text + i;
        uint32_t cp = utf8_next(&q, a->ed_text + a->ed_len);

        i = (int)(q - a->ed_text);
        if (cp == '\n') { line++; col = 1; }
        else col++;
    }
    for (int i = 0; i < a->ed_len; ) {
        const char *q = a->ed_text + i;

        utf8_next(&q, a->ed_text + a->ed_len);
        i = (int)(q - a->ed_text);
        total++;
    }
    p = ed_stpcpy(buf, "Стр ");
    p = ed_putint(p, line);
    p = ed_stpcpy(p, ", стлб ");
    p = ed_putint(p, col);
    p = ed_stpcpy(p, "   |   ");
    p = ed_putint(p, total);
    ed_stpcpy(p, " симв.");
    rect(a->x + 2, y, a->w - 4, ED_STATUS_H, COL_EDIT_BAR);
    rect(a->x + 2, y, a->w - 4, 1, COL_EDIT_EDGE);
    text(a->x + 8, y + 1, buf, COL_EDIT_FG, 0xFFFFFFFFu);
    text(a->x + a->w - 50, y + 1, "UTF-8", COL_EDIT_DIM, 0xFFFFFFFFu);
}

static int ed_max_cols(const struct app *a)
{
    int max = 0, p = 0;

    for (;;) {
        int ve, nx;

        ed_visual(a, p, &ve, &nx);
        {
            int c = ed_col_to(a, p, ve);

            if (c > max)
                max = c;
        }
        if (nx < 0)
            break;
        p = nx;
    }
    return max;
}

static void ed_draw_bars(struct app *a)
{
    int cols = ed_cols(a), rows = ed_rows(a);
    int total = ed_visual_count(a);
    int tx = a->x + a->w - 2 - ED_SBAR_W;
    int ty = ed_cy(a);
    int th = a->y + a->h - 2 - ED_STATUS_H - ty;
    int thumb = th;

    rect(tx, ty, ED_SBAR_W, th, COL_EDIT_BAR);
    rect(tx, ty, 1, th, COL_EDIT_EDGE);
    if (total > rows)
        thumb = th * rows / total;
    if (thumb < 14)
        thumb = 14;
    {
        int py = ty;

        if (total > rows && total > 0)
            py = ty + (th - thumb) * a->ed_top / (total - rows);
        rect(tx + 2, py, ED_SBAR_W - 3, thumb, COL_EDIT_TH);
    }
    if (!a->ed_wrap) {
        int hx = ed_cx(a);
        int hy = a->y + a->h - 2 - ED_STATUS_H - ED_SBAR_H;
        int hw = a->w - 4 - ED_SBAR_W;
        int maxc = ed_max_cols(a);
        int tw = hw;

        if (maxc > cols)
            tw = hw * cols / maxc;
        if (tw < 14)
            tw = 14;
        rect(hx, hy, hw, ED_SBAR_H, COL_EDIT_BAR);
        rect(hx, hy, hw, 1, COL_EDIT_EDGE);
        {
            int px = hx;

            if (maxc > cols && maxc > 0)
                px = hx + (hw - tw) * a->ed_left / (maxc - cols);
            rect(px, hy + 2, tw, ED_SBAR_H - 3, COL_EDIT_TH);
        }
    }
}

static void ed_draw_text(struct app *a)
{
    int cols = ed_cols(a), rows = ed_rows(a);
    int cx = ed_cx(a), cy = ed_cy(a);
    int s, e, v = 0, p = 0, left;

    cursor_erase();
    rect(cx, cy, a->w - 4 - ED_SBAR_W,
         a->y + a->h - 2 - ED_STATUS_H - cy, COL_EDIT_BG);
    ed_follow(a);
    left = a->ed_wrap ? 0 : a->ed_left;
    ed_sel_range(a, &s, &e);
    for (;;) {
        int ve, nx;

        ed_visual(a, p, &ve, &nx);
        if (v >= a->ed_top && v < a->ed_top + rows) {
            int y = cy + (v - a->ed_top) * CELL_H;
            int col = 0, q = p;

            while (q < ve) {
                const char *qq = a->ed_text + q;
                uint32_t cp = utf8_next(&qq, a->ed_text + ve);
                int adv = cp == '\t' ? ED_TAB - (col % ED_TAB) : 1;
                int on = e > s && q >= s && q < e;

                if (col + adv > left && col - left < cols) {
                    int x = cx + (col - left) * CELL_W;
                    int w = adv * CELL_W;

                    if (on)
                        rect(x, y, w, CELL_H, COL_EDIT_SEL);
                    if (cp == '\t' || cp == ' ') {
                        if (on)
                            rect(x, y, w, CELL_H, COL_EDIT_SEL);
                    } else {
                        glyph(x, y, cp, on ? COL_EDIT_SELT : COL_EDIT_FG,
                              on ? COL_EDIT_SEL : COL_EDIT_BG);
                    }
                }
                col += adv;
                q = (int)(qq - a->ed_text);
            }
            /* Выделение «через конец строки»: подсветить и невидимый
             * перевод строки до правого края — как в Блокноте. */
            if (s < e && e > ve && s <= ve && ve < a->ed_len &&
                a->ed_text[ve] == '\n') {
                int x = cx + (col - left) * CELL_W;

                if (x < cx + cols * CELL_W)
                    rect(x, y, cx + cols * CELL_W - x, CELL_H, COL_EDIT_SEL);
            }
        }
        if (nx < 0)
            break;
        v++;
        p = nx;
    }
    {
        int vl, vc;

        ed_caret_vis(a, a->ed_cur, &vl, &vc);
        if (a->ed_caret_on && vl >= a->ed_top && vl < a->ed_top + rows) {
            int x = cx + (vc - left) * CELL_W;

            if (vc >= left && vc - left <= cols)
                rect(x, cy + (vl - a->ed_top) * CELL_H, 1, CELL_H,
                     COL_EDIT_FG);
        }
    }
}

static void draw_edit_window(struct app *a)
{
    ed_draw_text(a);
    ed_draw_bars(a);
    ed_draw_menu(a);
    ed_draw_status(a);
}

/* --- диалог ---------------------------------------------------------------- */

static void edlg_geom(int *x, int *y, int *w, int *h)
{
    *w = EDLG_W;
    *h = EDLG_H;
    *x = (fbw - *w) / 2;
    *y = (fbh - *h) / 2;
}

static void edlg_list_rect(int *x, int *y, int *w, int *h)
{
    int bx, by, bw, bh;

    edlg_geom(&bx, &by, &bw, &bh);
    *x = bx + 12;
    *y = by + 52;
    *w = bw - 24;
    *h = 150;
}

static void edlg_field_rect(int *x, int *y, int *w, int *h)
{
    int bx, by, bw, bh;

    edlg_geom(&bx, &by, &bw, &bh);
    *x = bx + 96;
    *y = by + 214;
    *w = bw - 108;
    *h = 22;
}

static void edlg_btn_rect(int which, int *x, int *y, int *w, int *h)
{
    int bx, by, bw, bh;

    edlg_geom(&bx, &by, &bw, &bh);
    *w = 96;
    *h = 24;
    *y = by + bh - 34;
    if (which == 0)
        *x = bx + bw - 12 - 96;
    else
        *x = bx + bw - 12 - 96 - 8 - 96;
}

static void edlg_draw(void)
{
    int x, y, w, h;
    int lx, ly, lw, lh;

    if (!ed_dlg_active())
        return;
    edlg_geom(&x, &y, &w, &h);
    if (edlg_kind == EDLG_ASK) {
        w = 400;
        h = 150;
        x = (fbw - w) / 2;
        y = (fbh - h) / 2;
    }
    shadow_rect(x + 5, y + 5, w, h, 110);
    rect(x, y, w, h, COL_EDIT_EDGE);
    rect(x + 1, y + 1, w - 2, h - 2, COL_EDIT_BAR);
    rect(x + 1, y + 1, w - 2, 20, COL_WIN_TTL);
    text(x + 8, y + 3,
         edlg_kind == EDLG_OPEN ? "Открыть" :
         (edlg_kind == EDLG_SAVE ? "Сохранить как" : "Блокнот"),
         COL_TEXT, 0xFFFFFFFFu);

    if (edlg_kind == EDLG_ASK) {
        struct app *a = edlg_app >= 0 ? &apps[edlg_app] : NULL;
        char line[220];
        char *p = ed_stpcpy(line, "Сохранить изменения");

        if (a && a->ed_file[0]) {
            p = ed_stpcpy(p, " в файле ");
            ed_stpcpy(p, a->ed_file);
        } else {
            ed_stpcpy(p, "?");
        }
        text_clip(x + 16, y + 38, x + w - 16, line,
                  COL_EDIT_FG, 0xFFFFFFFFu);
        text_clip(x + 16, y + 62, x + w - 16,
                  "Несохранённые правки будут потеряны.",
                  COL_EDIT_DIM, 0xFFFFFFFFu);
        {
            int by = y + h - 34;

            for (int k = 0; k < 3; k++) {
                int bx = x + w - 12 - 96 - (2 - k) * (96 + 8);
                const char *label = k == 0 ? "Да" :
                                    (k == 1 ? "Нет" : "Отмена");

                rect(bx, by, 96, 24, k == 0 ? COL_EDIT_SEL : COL_EDIT_BG);
                rect(bx, by, 96, 1, COL_EDIT_EDGE);
                rect(bx, by + 23, 96, 1, COL_EDIT_EDGE);
                text_center(bx, by + 4, 96, label,
                            k == 0 ? COL_EDIT_SELT : COL_EDIT_FG,
                            0xFFFFFFFFu);
            }
        }
        return;
    }

    edlg_list_rect(&lx, &ly, &lw, &lh);
    text(x + 12, y + 30, "Папка:", COL_EDIT_FG, 0xFFFFFFFFu);
    text_clip(x + 64, y + 30, x + w - 12, edlg_dir,
              COL_EDIT_FG, 0xFFFFFFFFu);
    rect(lx, ly, lw, lh, COL_EDIT_BG);
    rect(lx, ly, lw, 1, COL_EDIT_EDGE);
    rect(lx, ly + lh - 1, lw, 1, COL_EDIT_EDGE);
    rect(lx, ly, 1, lh, COL_EDIT_EDGE);
    rect(lx + lw - 1, ly, 1, lh, COL_EDIT_EDGE);
    if (edlg_n == 0)
        text(lx + 8, ly + 6, "Нет файлов", COL_EDIT_DIM, 0xFFFFFFFFu);
    for (int i = 0; i < 9; i++) {
        int k = edlg_scroll + i;
        char name[52];

        if (k >= edlg_n)
            break;
        if (k == edlg_sel)
            rect(lx + 1, ly + 1 + i * 16, lw - 2, 16, COL_EDIT_SEL);
        strcpy(name, edlg_ent[k]);
        if (edlg_typ[k] == DT_DIR) {
            int n = (int)strlen(name);

            if (n < (int)sizeof(name) - 1) {
                name[n] = '/';
                name[n + 1] = 0;
            }
        }
        text(lx + 6, ly + 1 + i * 16, name,
             k == edlg_sel ? COL_EDIT_SELT :
             (edlg_typ[k] == DT_DIR ? COL_EDIT_SEL : COL_EDIT_FG),
             0xFFFFFFFFu);
    }
    text(x + 12, y + 218, "Имя файла:", COL_EDIT_FG, 0xFFFFFFFFu);
    {
        int fx, fy, fw, fh;

        edlg_field_rect(&fx, &fy, &fw, &fh);
        rect(fx, fy, fw, fh, COL_EDIT_BG);
        rect(fx, fy, fw, 1, COL_EDIT_EDGE);
        rect(fx, fy + fh - 1, fw, 1, COL_EDIT_EDGE);
        rect(fx, fy, 1, fh, COL_EDIT_EDGE);
        rect(fx + fw - 1, fy, 1, fh, COL_EDIT_EDGE);
        text_clip(fx + 5, fy + 3, fx + fw - 8, edlg_name,
                  COL_EDIT_FG, 0xFFFFFFFFu);
        {
            int cx = fx + 5 + (int)strlen(edlg_name) * CELL_W;

            if (cx < fx + fw - 4)
                rect(cx, fy + 3, 1, 16, COL_EDIT_FG);
        }
    }
    for (int k = 0; k < 2; k++) {
        int bx, by, bw, bh;

        edlg_btn_rect(k, &bx, &by, &bw, &bh);
        rect(bx, by, bw, bh, k == 0 ? COL_EDIT_SEL : COL_EDIT_BG);
        rect(bx, by, bw, 1, COL_EDIT_EDGE);
        rect(bx, by + bh - 1, bw, 1, COL_EDIT_EDGE);
        text_center(bx, by + 4, bw,
                    k == 0 ? (edlg_kind == EDLG_OPEN ? "Открыть" :
                              "Сохранить") : "Отмена",
                    k == 0 ? COL_EDIT_SELT : COL_EDIT_FG, 0xFFFFFFFFu);
    }
}

/* --- ввод ------------------------------------------------------------------ */

static int ed_hit_menu_bar(const struct app *a, int x, int y)
{
    int by = a->y + 2 + TBH;

    if (x < a->x + 2 || x >= a->x + a->w - 2 ||
        y < by || y >= by + ED_MENU_H)
        return 0;
    for (int m = 0; m < 3; m++) {
        int mx = a->x + ED_M_X[m];

        if (x >= mx - 4 &&
            x < mx + utf8_codepoints(ED_M_NAMES[m]) * CELL_W + 4)
            return m + 1;
    }
    return 0;
}

static int ed_hit_dropdown(const struct app *a, int x, int y)
{
    int m, n, dx, dy, dw, dh;

    if (a->ed_menu < 0)
        return -1;
    m = a->ed_menu;
    n = ed_menu_count(m);
    ed_menu_rect(a, m, 0, &dx, &dy, &dw, &dh);
    if (x < dx || x >= dx + dw || y < dy || y >= dy + n * 20)
        return -1;
    return (y - dy) / 20;
}


static void ed_menu_close_all(void)
{
    for (int i = 0; i < MAX_APPS; i++) {
        if (apps[i].alive && apps[i].type == APP_EDIT) {
            apps[i].ed_menu = -1;
            apps[i].ed_menuhot = -1;
        }
    }
}

static int ed_menu_open_any(void)
{
    for (int i = 0; i < MAX_APPS; i++)
        if (apps[i].alive && apps[i].type == APP_EDIT && apps[i].ed_menu >= 0)
            return 1;
    return 0;
}

static int ed_menu_click(int i, int x, int y)
{
    struct app *a = &apps[i];
    int bar = ed_hit_menu_bar(a, x, y);
    int item = ed_hit_dropdown(a, x, y);

    if (item >= 0 && a->ed_menu >= 0) {
        int m = a->ed_menu;

        if (item < ed_menu_count(m) && ed_menu_enabled(a, m, item))
            ed_action(i, m, item);
        else
            repaint_all();
        return 1;
    }
    if (bar) {
        int m = bar - 1;

        if (a->ed_menu == m)
            a->ed_menu = -1;
        else {
            a->ed_menu = m;
            a->ed_menuhot = -1;
            a->ed_top = a->ed_top;
        }
        repaint_all();
        return 1;
    }
    return 0;
}

static int ed_bar_rect(const struct app *a, int *x, int *y, int *w, int *h)
{
    *x = a->x + a->w - 2 - ED_SBAR_W;
    *y = ed_cy(a);
    *w = ED_SBAR_W;
    *h = a->y + a->h - 2 - ED_STATUS_H - *y;
    return 0;
}

static int ed_hbar_rect(const struct app *a, int *x, int *y, int *w, int *h)
{
    if (a->ed_wrap)
        return 0;
    *x = ed_cx(a);
    *y = a->y + a->h - 2 - ED_STATUS_H - ED_SBAR_H;
    *w = a->w - 4 - ED_SBAR_W;
    *h = ED_SBAR_H;
    return 1;
}

static void ed_scroll_to(struct app *a, int y)
{
    int x, ty, w, h;
    int total = ed_visual_count(a);
    int rows = ed_rows(a);
    int thumb;

    ed_bar_rect(a, &x, &ty, &w, &h);
    thumb = h * rows / (total > 0 ? total : 1);
    if (total <= rows || h <= thumb)
        return;
    if (y < ty)
        y = ty;
    if (y > ty + h - 1)
        y = ty + h - 1;
    a->ed_top = (y - ty) * (total - rows) / (h - 1);
    if (a->ed_top < 0)
        a->ed_top = 0;
    if (a->ed_top > total - rows)
        a->ed_top = total - rows;
}

static void ed_hscroll_to(struct app *a, int x)
{
    int hx, hy, hw, hh;
    int cols = ed_cols(a);
    int maxc = ed_max_cols(a);

    if (!ed_hbar_rect(a, &hx, &hy, &hw, &hh))
        return;
    if (maxc <= cols)
        return;
    if (x < hx)
        x = hx;
    if (x > hx + hw - 1)
        x = hx + hw - 1;
    a->ed_left = (x - hx) * (maxc - cols) / (hw - 1);
    if (a->ed_left < 0)
        a->ed_left = 0;
    if (a->ed_left > maxc - cols)
        a->ed_left = maxc - cols;
}

static int ed_pos_at_mouse(const struct app *a, int x, int y)
{
    int rows = ed_rows(a);
    int vx = (x - ed_cx(a)) / CELL_W + (a->ed_wrap ? 0 : a->ed_left);
    int vy = (y - ed_cy(a)) / CELL_H + a->ed_top;

    if (vx < 0)
        vx = 0;
    if (vy < 0)
        vy = 0;
    if (vy >= a->ed_top + rows)
        vy = a->ed_top + rows - 1;
    if (vy < 0)
        vy = 0;
    return ed_pos_visual(a, vy, vx);
}

static void ed_select_word(struct app *a, int pos)
{
    int s = pos, e = pos;

    while (s > 0) {
        int q = ed_prev_pos(a, s);
        const char *p = a->ed_text + q;
        uint32_t cp = utf8_next(&p, a->ed_text + a->ed_len);

        if (!ed_is_word(cp))
            break;
        s = q;
    }
    while (e < a->ed_len) {
        const char *p = a->ed_text + e;
        uint32_t cp = utf8_next(&p, a->ed_text + a->ed_len);

        if (!ed_is_word(cp))
            break;
        e = ed_next_pos(a, e);
    }
    a->ed_anchor = s;
    a->ed_cur = e;
}

static int ed_last_click_app = -1;
static int ed_last_click_cs = -1;

static int ed_click(int i, int x, int y)
{
    struct app *a = &apps[i];
    int bx, by, bw, bh;
    int bar = ed_hit_menu_bar(a, x, y);
    int item = ed_hit_dropdown(a, x, y);

    if (bar || item >= 0) {
        ed_menu_click(i, x, y);
        return 1;
    }
    if (a->ed_menu >= 0) {
        a->ed_menu = -1;
        a->ed_menuhot = -1;
    }
    if (x >= a->x && x < a->x + a->w &&
        y >= a->y && y < a->y + a->h) {
        if (ed_bar_rect(a, &bx, &by, &bw, &bh) &&
            x >= bx && x < bx + bw && y >= by && y < by + bh) {
            drag_cmd = 1;
            drag_kind = 12;
            drag_app = i;
            ed_scroll_to(a, y);
            draw_edit_window(a);
            return 1;
        }
        if (ed_hbar_rect(a, &bx, &by, &bw, &bh) &&
            x >= bx && x < bx + bw && y >= by && y < by + bh) {
            drag_cmd = 1;
            drag_kind = 13;
            drag_app = i;
            ed_hscroll_to(a, x);
            draw_edit_window(a);
            return 1;
        }
        if (y >= ed_cy(a) && y < ed_cy(a) + ed_rows(a) * CELL_H) {
            int pos = ed_pos_at_mouse(a, x, y);
            uint32_t now = uptime_cs();
            int dbl = ed_last_click_app == i &&
                      now - (uint32_t)ed_last_click_cs <= 40u;

            a->ed_cur = pos;
            a->ed_anchor = pos;
            if (dbl)
                ed_select_word(a, pos);
            ed_last_click_app = i;
            ed_last_click_cs = (int)now;
            a->ed_caret_on = 1;
            drag_cmd = 1;
            drag_kind = 14;
            drag_app = i;
            ed_follow(a);
            draw_edit_window(a);
            return 1;
        }
        return 1;                        /* статус/меню — поглотить           */
    }
    return 0;
}

static void ed_drag(int i, int x, int y)
{
    struct app *a = &apps[i];

    if (!a->alive)
        return;
    if (drag_kind == 12) {
        ed_scroll_to(a, y);
        draw_edit_window(a);
    } else if (drag_kind == 13) {
        ed_hscroll_to(a, x);
        draw_edit_window(a);
    } else if (drag_kind == 14) {
        int pos = ed_pos_at_mouse(a, x, y);

        if (pos != a->ed_cur) {
            a->ed_cur = pos;
            a->ed_caret_on = 1;
            ed_follow(a);
            draw_edit_window(a);
        }
    }
}

static int ed_hover(int mx, int my)
{
    for (int i = 0; i < MAX_APPS; i++) {
        struct app *a = &apps[i];
        int m;

        if (!a->alive || a->type != APP_EDIT || a->ed_menu < 0)
            continue;
        m = a->ed_menu;
        {
            int item = ed_hit_dropdown(a, mx, my);
            int bar = ed_hit_menu_bar(a, mx, my);

            if (bar) {
                int bm = bar - 1;

                if (bm != m) {
                    a->ed_menu = bm;
                    a->ed_menuhot = -1;
                    repaint_all();
                    return 1;
                }
            }
            if (item >= 0) {
                if (item < ed_menu_count(m) && ed_menu_enabled(a, m, item)) {
                    if (a->ed_menuhot != item) {
                        a->ed_menuhot = item;
                        repaint_all();
                        return 1;
                    }
                } else if (a->ed_menuhot != -1) {
                    a->ed_menuhot = -1;
                    repaint_all();
                    return 1;
                }
            } else if (a->ed_menuhot != -1) {
                a->ed_menuhot = -1;
                repaint_all();
                return 1;
            }
        }
    }
    return 0;
}

static void ed_wheel(int i, int dir)
{
    struct app *a = &apps[i];

    if (dir < 0)
        ed_scroll_lines(a, -3);
    else {
        int total = ed_visual_count(a);
        int rows = ed_rows(a);

        a->ed_top += 3;
        if (a->ed_top > total - rows)
            a->ed_top = total - rows;
        if (a->ed_top < 0)
            a->ed_top = 0;
    }
    draw_edit_window(a);
}

/* --- клавиатура ------------------------------------------------------------ */

static void ed_move(struct app *a, int pos, int extend)
{
    if (pos < 0) pos = 0;
    if (pos > a->ed_len) pos = a->ed_len;
    if (extend) {
        if (a->ed_anchor < 0)
            a->ed_anchor = a->ed_cur;
    } else {
        a->ed_anchor = -1;
    }
    a->ed_cur = pos;
    a->ed_caret_on = 1;
    ed_follow(a);
}

static void ed_move_vert(struct app *a, int dir, int extend)
{
    int vl, vc, target;

    ed_caret_vis(a, a->ed_cur, &vl, &vc);
    target = vl + dir;
    if (target < 0)
        target = 0;
    ed_move(a, ed_pos_visual(a, target, vc), extend);
}

static void ed_page(struct app *a, int dir, int extend)
{
    int vl, vc;

    ed_caret_vis(a, a->ed_cur, &vl, &vc);
    ed_move(a, ed_pos_visual(a, vl + dir * ed_rows(a), vc), extend);
}

static void ed_home_end(struct app *a, int end, int extend)
{
    int vl, vc, ve, nx, p = 0;

    ed_caret_vis(a, a->ed_cur, &vl, &vc);
    for (int v = 0;; v++) {
        ed_visual(a, p, &ve, &nx);
        if (v == vl) {
            ed_move(a, end ? ve : p, extend);
            return;
        }
        if (nx < 0)
            break;
        p = nx;
    }
}

static void ed_menu_key(struct app *a, uint8_t c)
{
    int m = a->ed_menu;
    int n = ed_menu_count(m);

    if (c == 0x1B) {
        a->ed_menu = -1;
        a->ed_menuhot = -1;
        return;
    }
    if (c == KBD_KEY_UP || c == KBD_KEY_DOWN) {
        int d = c == KBD_KEY_UP ? -1 : 1;

        a->ed_menuhot += d;
        if (a->ed_menuhot < -1)
            a->ed_menuhot = n - 1;
        if (a->ed_menuhot >= n)
            a->ed_menuhot = -1;
        return;
    }
    if (c == 0x0D && a->ed_menuhot >= 0) {
        ed_action((int)(a - apps), m, a->ed_menuhot);
        return;
    }
    a->ed_menu = -1;
    a->ed_menuhot = -1;
}

/* Возвращает 1, если окно закрылось. */
static int edit_key(int i, uint8_t c)
{
    struct app *a = &apps[i];

    a->ed_caret_on = 1;
    if (a->ed_menu >= 0) {
        ed_menu_key(a, c);
        /* Пункт меню мог открыть модальный диалог (Сохранить как/Открыть)
         * или закрыть окно. Рисовать лист ПОВЕРХ только что нарисованного
         * диалога нельзя — это затирало бы его. */
        if (a->alive && !ed_dlg_active())
            draw_edit_window(a);
        if (!a->alive)
            return 1;
        return 0;
    }

    if (c == 0x01) {                      /* Ctrl+A — выделить всё             */
        a->ed_anchor = 0;
        a->ed_cur = a->ed_len;
        ed_follow(a);
    } else if (c == 0x03) {               /* Ctrl+C                            */
        if (ed_sel_nonempty(a)) {
            int s, e;

            ed_sel_range(a, &s, &e);
            clip_len = ed_clip_fit(a->ed_text + s,
                                   ed_min(e - s, CLIP_MAX - 1));
            memcpy(clip_buf, a->ed_text + s, (size_t)clip_len);
            toast_show("Скопировано", 0);
        }
    } else if (c == 0x18) {               /* Ctrl+X                            */
        if (ed_sel_nonempty(a)) {
            int s, e;

            ed_sel_range(a, &s, &e);
            clip_len = ed_clip_fit(a->ed_text + s,
                                   ed_min(e - s, CLIP_MAX - 1));
            memcpy(clip_buf, a->ed_text + s, (size_t)clip_len);
            ed_snapshot(a, 0);
            ed_del_sel_raw(a);
            a->ed_typing = 0;
            ed_dirty(a);
            ed_follow(a);
        }
    } else if (c == 0x16) {               /* Ctrl+V                            */
        if (clip_len > 0) {
            ed_insert_text(a, clip_buf, clip_len);
            ed_follow(a);
        } else {
            toast_show("Буфер пуст", 1);
        }
    } else if (c == 0x1A) {               /* Ctrl+Z                            */
        ed_undo(a);
        ed_follow(a);
    } else if (c == 0x13) {               /* Ctrl+S                            */
        ed_save_action(i);
        return 0;
    } else if (c == 0x0E) {               /* Ctrl+N                            */
        ed_request(i, EDA_NEW);
        return 0;
    } else if (c == 0x0F) {               /* Ctrl+O                            */
        ed_request(i, EDA_OPEN);
        return 0;
    } else if (c == 0x17 || c == 0x04) {  /* Ctrl+W / Ctrl+D — закрыть         */
        ed_close_request(i);
        return !a->alive;
    } else if (c == 0x08 || c == 0x7F) {
        ed_backspace(a);
        ed_follow(a);
    } else if (c == 0x0D || c == 0x0A) {
        ed_insert_char(a, '\n');
        a->ed_typing = 0;
        ed_follow(a);
    } else if (c == 0x09) {
        ed_snapshot(a, 0);
        ed_del_sel_raw(a);
        ed_ins_raw(a, "    ", 4);
        a->ed_typing = 0;
        ed_follow(a);
    } else if (c == KBD_KEY_LEFT || c == KBD_KEY_SHIFT_LEFT ||
               c == KBD_KEY_CTRL_LEFT) {
        int ext = c == KBD_KEY_SHIFT_LEFT;

        a->ed_typing = 0;
        if (c == KBD_KEY_CTRL_LEFT)
            ed_move(a, ed_word_left(a, a->ed_cur), ext);
        else if (a->ed_cur > 0)
            ed_move(a, ed_prev_pos(a, a->ed_cur), ext);
        else
            ed_move(a, 0, ext);
    } else if (c == KBD_KEY_RIGHT || c == KBD_KEY_SHIFT_RIGHT ||
               c == KBD_KEY_CTRL_RIGHT) {
        int ext = c == KBD_KEY_SHIFT_RIGHT;

        a->ed_typing = 0;
        if (c == KBD_KEY_CTRL_RIGHT)
            ed_move(a, ed_word_right(a, a->ed_cur), ext);
        else
            ed_move(a, ed_next_pos(a, a->ed_cur), ext);
    } else if (c == KBD_KEY_UP || c == KBD_KEY_SHIFT_UP) {
        ed_move_vert(a, -1, c == KBD_KEY_SHIFT_UP);
    } else if (c == KBD_KEY_DOWN || c == KBD_KEY_SHIFT_DOWN) {
        ed_move_vert(a, 1, c == KBD_KEY_SHIFT_DOWN);
    } else if (c == KBD_KEY_HOME || c == KBD_KEY_SHIFT_HOME ||
               c == KBD_KEY_CTRL_HOME) {
        if (c == KBD_KEY_CTRL_HOME)
            ed_move(a, 0, 0);
        else
            ed_home_end(a, 0, c == KBD_KEY_SHIFT_HOME);
    } else if (c == KBD_KEY_END || c == KBD_KEY_SHIFT_END ||
               c == KBD_KEY_CTRL_END) {
        if (c == KBD_KEY_CTRL_END)
            ed_move(a, a->ed_len, 0);
        else
            ed_home_end(a, 1, c == KBD_KEY_SHIFT_END);
    } else if (c == KBD_KEY_PGUP) {
        ed_page(a, -1, 0);
    } else if (c == KBD_KEY_PGDN) {
        ed_page(a, 1, 0);
    } else if (c == KBD_KEY_DEL) {
        ed_delete(a);
        ed_follow(a);
    } else if (c >= 0x20 && c < 0x7F) {
        ed_insert_char(a, (char)c);
        ed_follow(a);
    }
    draw_edit_window(a);
    return 0;
}

/* --- мигающая каретка ------------------------------------------------------ */

static uint32_t ed_blink_cs = 0;

static int ed_tick(uint32_t now)
{
    uint32_t tick = now / 50u;           /* 500 мс                            */

    if (tick == ed_blink_cs)
        return 0;
    ed_blink_cs = tick;
    if (ed_dlg_active() || app_focus < 0)
        return 0;
    if (apps[app_focus].alive && apps[app_focus].type == APP_EDIT) {
        struct app *a = &apps[app_focus];

        a->ed_caret_on = !a->ed_caret_on;
        /* Перерисовываем ВСЁ окно редактора, а не только лист: иначе
         * мигание каретки затирало бы открытое меню и строку состояния
         * (лист рисуется раньше меню). Пока висит тост, кадр не трогаем:
         * тост лежит поверх статуса и мигал бы вместе с кареткой. */
        if (!toast_until)
            draw_edit_window(a);
        return 1;
    }
    return 0;
}

/* --- диалоговые клики/клавиши ---------------------------------------------- */

static void edlg_click(int x, int y)
{
    int bx, by, bw, bh;
    int lx, ly, lw, lh;
    int fx, fy, fw, fh;

    if (!ed_dlg_active())
        return;
    edlg_geom(&bx, &by, &bw, &bh);
    if (edlg_kind == EDLG_ASK) {
        int byy;

        bw = 400;
        bh = 150;
        bx = (fbw - bw) / 2;
        by = (fbh - bh) / 2;
        byy = by + bh - 34;
        for (int k = 0; k < 3; k++) {
            int x0 = bx + bw - 12 - 96 - (2 - k) * (96 + 8);

            if (x >= x0 && x < x0 + 96 && y >= byy && y < byy + 24) {
                if (k == 0)
                    edlg_ask_answer(1);
                else if (k == 1)
                    edlg_ask_answer(0);
                else
                    edlg_close();
                return;
            }
        }
        return;
    }
    edlg_list_rect(&lx, &ly, &lw, &lh);
    if (x >= lx && x < lx + lw && y >= ly && y < ly + lh) {
        int row = (y - ly - 1) / 16;

        if (row >= 0 && row < 9) {
            int k = edlg_scroll + row;

            if (k < edlg_n) {
                uint32_t now = uptime_cs();
                int dbl = edlg_last_row == k &&
                          now - (uint32_t)edlg_last_cs <= 40u;

                edlg_sel = k;
                edlg_last_row = k;
                edlg_last_cs = (int)now;
                if (dbl) {
                    edlg_name[0] = 0;
                    edlg_namelen = 0;
                    edlg_activate();
                } else {
                    repaint_all();
                }
            }
        }
        return;
    }
    edlg_field_rect(&fx, &fy, &fw, &fh);
    if (x >= fx && x < fx + fw && y >= fy && y < fy + fh)
        return;
    for (int k = 0; k < 2; k++) {
        int x0, y0, w0, h0;

        edlg_btn_rect(k, &x0, &y0, &w0, &h0);
        if (x >= x0 && x < x0 + w0 && y >= y0 && y < y0 + h0) {
            if (k == 0)
                edlg_activate();
            else
                edlg_close();
            return;
        }
    }
}

static void edlg_key(uint8_t c)
{
    if (!ed_dlg_active())
        return;
    if (c == 0x1B) {
        if (edlg_kind == EDLG_ASK) {
            edlg_close();
        } else {
            edlg_close();
        }
        return;
    }
    if (edlg_kind == EDLG_ASK) {
        if (c == 0x0D)
            edlg_ask_answer(1);
        return;
    }
    if (c == 0x0D || c == 0x0A) {
        edlg_activate();
        return;
    }
    if (c == KBD_KEY_UP || c == KBD_KEY_DOWN) {
        int d = c == KBD_KEY_UP ? -1 : 1;

        edlg_sel += d;
        if (edlg_sel < 0)
            edlg_sel = 0;
        if (edlg_sel >= edlg_n)
            edlg_sel = edlg_n > 0 ? edlg_n - 1 : 0;
        if (edlg_sel < edlg_scroll)
            edlg_scroll = edlg_sel;
        if (edlg_sel >= edlg_scroll + 9)
            edlg_scroll = edlg_sel - 9 + 1;
        repaint_all();
        return;
    }
    if (c == 0x08 || c == 0x7F) {
        if (edlg_namelen > 0) {
            edlg_name[--edlg_namelen] = 0;
            repaint_all();
        }
        return;
    }
    if (c >= 0x20 && c < 0x7F) {
        if (edlg_namelen < (int)sizeof(edlg_name) - 1) {
            edlg_name[edlg_namelen++] = (char)c;
            edlg_name[edlg_namelen] = 0;
            repaint_all();
        }
    }
}

/* Колесо над модальным диалогом листает список, а не текст под ним. */
static void edlg_wheel(int dir)
{
    if (!ed_dlg_active() || edlg_kind == EDLG_ASK || edlg_n <= 0)
        return;
    edlg_sel += dir;
    if (edlg_sel < 0)
        edlg_sel = 0;
    if (edlg_sel >= edlg_n)
        edlg_sel = edlg_n - 1;
    if (edlg_sel < edlg_scroll)
        edlg_scroll = edlg_sel;
    if (edlg_sel >= edlg_scroll + 9)
        edlg_scroll = edlg_sel - 9 + 1;
    repaint_all();
}

static void edlg_hover(int mx, int my)
{
    int hot = -1;
    int bx, by, bw, bh;

    if (!ed_dlg_active())
        return;
    edlg_geom(&bx, &by, &bw, &bh);
    if (edlg_kind == EDLG_ASK) {
        bw = 400; bh = 150;
        bx = (fbw - bw) / 2;
        by = (fbh - bh) / 2;
        for (int k = 0; k < 3; k++) {
            int x0 = bx + bw - 12 - 96 - (2 - k) * (96 + 8);
            int y0 = by + bh - 34;

            if (mx >= x0 && mx < x0 + 96 && my >= y0 && my < y0 + 24)
                hot = k;
        }
    } else {
        for (int k = 0; k < 2; k++) {
            int x0, y0, w0, h0;

            edlg_btn_rect(k, &x0, &y0, &w0, &h0);
            if (mx >= x0 && mx < x0 + w0 && my >= y0 && my < y0 + h0)
                hot = k;
        }
    }
    if (hot != edlg_hot) {
        edlg_hot = hot;
        repaint_all();
    }
}

/* --- проводник (APP_EXPLORER, Этап 38) ------------------------------------ */

/* Настоящий файловый менеджер в духе Windows Explorer, только без
 * дерева слева: панель «Назад/Вверх/Домой/Обновить», путь, список
 * каталога, прокрутка и строка состояния. Двойной клик (или Enter)
 * открывает: каталог — внутрь, .sh — в Терминале (через `sh -s`),
 * известный текстовый файл — в Блокноте. Неизвестное расширение НЕ
 * угадываем: показываем модальный вопрос «Чем открыть?» с двумя
 * существующими приложениями — Блокнот и Терминал.
 *
 * SIMPLIFIED (честно):
 *   · имена короче 64 байт, в каталоге показываем первые 64 записей;
 *   · сортировка — каталоги, затем strcmp имён (без natural sort);
 *   · история «Назад» — 8 путей, без «Вперёд»;
 *   · путь в верхнем поле только читается, руками не редактируется;
 *   · .sh исполняется построчно нашим шеллом: shebang/переменные/циклы
 *     не поддерживаются (см. user/sh.c);
 *   · для файла без расширения «Терминал» означает «запустить как
 *     сценарий» — другого смысла у открытия в терминале пока нет.
 */

#define EX_TOOL_H   28                  /* панель кнопок + поле пути         */
#define EX_STATUS_H 18                  /* нижняя строка состояния           */
#define EX_ROW      20                  /* высота строки списка              */
#define EX_SBAR_W   10                  /* полоса прокрутки справа           */

static const char *EX_BTN_TXT[4] = { "Назад", "Вверх", "Домой", "Обновить" };
static const int   EX_BTN_W[4]   = { 52, 52, 52, 76 };

static int ex_dlg_app = -1;             /* чей вопрос «Чем открыть?» показан */
static int ex_dlg_hot = -1;             /* пункт диалога под мышью           */

static int      last_ex_app = -1;       /* двойной клик по строке списка     */
static int      last_ex_x, last_ex_y;
static uint32_t last_ex_cs;

static void rrect_top(int x, int y, int w, int h, int r, uint32_t c);

static int ex_rows(const struct app *a)
{
    int h = a->h - 4 - TBH - EX_TOOL_H - EX_STATUS_H;

    if (h < EX_ROW)
        h = EX_ROW;
    return h / EX_ROW;
}

static int ex_list_y(const struct app *a) { return win_cy(a) + EX_TOOL_H; }

static int ex_list_h(const struct app *a)
{
    return ex_rows(a) * EX_ROW;
}

static int ex_status_y(const struct app *a)
{
    return ex_list_y(a) + ex_list_h(a);
}

static int ex_scroll_max(const struct app *a)
{
    int max = a->ex_count - ex_rows(a);

    return max > 0 ? max : 0;
}

static int ex_bar_x(const struct app *a)
{
    return win_cx(a) + a->w - 4 - EX_SBAR_W;
}

static void ex_set_title(struct app *a)
{
    const char *base = a->ex_dir;
    const char *p;
    char *d;

    for (p = a->ex_dir; *p; p++)
        if (*p == '/' || *p == '\\')
            base = p + 1;
    if (!*base)
        base = "/";
    d = ed_stpcpy(a->title, "Проводник - ");
    {
        int n = 0;

        while (base[n] && n < 44 && d - a->title < (int)sizeof(a->title) - 2)
            *d++ = base[n++];
        *d = 0;
    }
}

static void ex_home_path(char *out, int cap)
{
    struct pw_entry e;
    char tmp[PW_PATH_MAX];
    int j = 0;

    tmp[0] = 0;
    if (pw_getpwnam(g_user, &e) == 0 && e.home[0]) {
        for (int i = 0; e.home[i] && j < (int)sizeof(tmp) - 1; i++)
            tmp[j++] = e.home[i] == '\\' ? '/' : e.home[i];
        tmp[j] = 0;
    }
    if (j == 0)
        strcpy(tmp, "/root");
    if (tmp[0] != '/') {
        out[0] = '/';
        out[1] = 0;
        for (j = 0; tmp[j] && j < cap - 2; j++)
            out[j + 1] = tmp[j];
        out[j + 1] = 0;
    } else {
        for (j = 0; tmp[j] && j < cap - 1; j++)
            out[j] = tmp[j];
        out[j] = 0;
    }
    if (!out[0]) {
        strcpy(out, "/root");
    }
}

static void ex_parent_path(const char *dir, char *out, int cap)
{
    char tmp[EX_PATH_MAX];
    char *p;
    int n;

    if (strlen(dir) >= sizeof(tmp)) {
        strcpy(out, "/");
        return;
    }
    strcpy(tmp, dir);
    p = strrchr(tmp, '/');
    if (!p || p == tmp) {
        strcpy(out, "/");
        return;
    }
    *p = 0;
    n = (int)strlen(tmp);
    if (n >= cap)
        n = cap - 1;
    memcpy(out, tmp, (size_t)n);
    out[n] = 0;
}

static void ex_join(const char *dir, const char *name, char *out, int cap)
{
    int n = 0;

    if (!dir[0] || !strcmp(dir, "/")) {
        out[n++] = '/';
    } else {
        while (dir[n] && n < cap - 2) {
            out[n] = dir[n];
            n++;
        }
        if (n == 0 || out[n - 1] != '/')
            out[n++] = '/';
    }
    for (int i = 0; name[i] && n < cap - 1; i++)
        out[n++] = name[i];
    out[n] = 0;
}

static int ex_cmp(const char *na, int ta, const char *nb, int tb)
{
    int da = ta == DT_DIR ? 1 : 0;
    int db = tb == DT_DIR ? 1 : 0;

    if (da != db)
        return da ? -1 : 1;
    return strcmp(na, nb);
}

static void ex_add(struct app *a, const char *name, int type)
{
    int n = a->ex_count;

    if (n >= EX_ENT)
        return;
    {
        int i = 0;

        while (name[i] && i < EX_NAME_MAX - 1) {
            a->ex_name[n][i] = name[i];
            i++;
        }
        a->ex_name[n][i] = 0;
    }
    a->ex_type[n] = (unsigned char)type;
    a->ex_count++;
}

/* Прочитать каталог заново. 1 — успех (даже пустой), 0 — open отказал. */
static int ex_refresh(struct app *a)
{
    char buf[1024];
    int fd, n;

    a->ex_count = 0;
    a->ex_sel = 0;
    a->ex_scroll = 0;
    a->ex_hot_btn = -1;
    a->ex_hot_row = -1;
    if (strcmp(a->ex_dir, "/") != 0)
        ex_add(a, "..", DT_DIR);
    fd = open(a->ex_dir[0] ? a->ex_dir : "/", O_RDONLY, 0);
    if (fd < 0)
        return 0;
    while ((n = getdents(fd, buf, sizeof(buf))) > 0) {
        int off = 0;

        while (off < n) {
            struct linux_dirent *d = (struct linux_dirent *)(buf + off);

            if (d->d_reclen < 12 || off + d->d_reclen > n)
                break;
            if (strcmp(d->d_name, ".") != 0 &&
                strcmp(d->d_name, "..") != 0 && d->d_name[0] &&
                d->d_name[0] != '.')
                ex_add(a, d->d_name, D_TYPE(d) == DT_DIR ? DT_DIR : DT_REG);
            off += d->d_reclen;
        }
    }
    close(fd);

    /* Вставками: 64 записи — это дёшево и без malloc (его в libc нет). */
    for (int i = 1; i < a->ex_count; i++) {
        char name[EX_NAME_MAX];
        int type = a->ex_type[i];
        int j = i - 1;

        strcpy(name, a->ex_name[i]);
        while (j >= 0 &&
               ex_cmp(a->ex_name[j], a->ex_type[j], name, type) > 0) {
            strcpy(a->ex_name[j + 1], a->ex_name[j]);
            a->ex_type[j + 1] = a->ex_type[j];
            j--;
        }
        strcpy(a->ex_name[j + 1], name);
        a->ex_type[j + 1] = (unsigned char)type;
    }
    ex_set_title(a);
    return 1;
}

static void ex_hist_push(struct app *a, const char *dir)
{
    if (a->ex_hist_n >= EX_HIST) {
        for (int i = 1; i < EX_HIST; i++)
            strcpy(a->ex_hist[i - 1], a->ex_hist[i]);
        a->ex_hist_n = EX_HIST - 1;
    }
    if (strlen(dir) < EX_PATH_MAX)
        strcpy(a->ex_hist[a->ex_hist_n++], dir);
}

/* Перейти в каталог. push=0 — это «Назад», историю не пополняем. */
static int ex_navigate(struct app *a, const char *path, int push)
{
    char old[EX_PATH_MAX];
    char tmp[EX_PATH_MAX];

    if (!path || !*path)
        return 0;
    if (strlen(path) >= sizeof(tmp))
        return 0;
    strcpy(tmp, path);
    {
        int n = (int)strlen(tmp);

        while (n > 1 && tmp[n - 1] == '/')
            tmp[--n] = 0;
    }
    if (!strcmp(tmp, a->ex_dir)) {
        ex_refresh(a);
        return 1;
    }
    strcpy(old, a->ex_dir);
    strcpy(a->ex_dir, tmp);
    if (!ex_refresh(a)) {
        strcpy(a->ex_dir, old);
        ex_refresh(a);
        toast_show("Каталог недоступен", 1);
        return 0;
    }
    if (push)
        ex_hist_push(a, old);
    printf("gui: explorer: navigate %s\n", a->ex_dir);
    flush();
    return 1;
}

static void ex_back(struct app *a)
{
    while (a->ex_hist_n > 0) {
        char path[EX_PATH_MAX];
        char old[EX_PATH_MAX];

        strcpy(path, a->ex_hist[--a->ex_hist_n]);
        strcpy(old, a->ex_dir);
        strcpy(a->ex_dir, path);
        if (ex_refresh(a)) {
            printf("gui: explorer: back %s\n", a->ex_dir);
            flush();
            return;
        }
        strcpy(a->ex_dir, old);
    }
    ex_refresh(a);
    toast_show("История пуста", 1);
}

static void ex_follow(struct app *a)
{
    int rows = ex_rows(a);
    int max = ex_scroll_max(a);

    if (a->ex_count <= 0) {
        a->ex_sel = 0;
        a->ex_scroll = 0;
        return;
    }
    if (a->ex_sel < 0)
        a->ex_sel = 0;
    if (a->ex_sel >= a->ex_count)
        a->ex_sel = a->ex_count - 1;
    if (a->ex_sel < a->ex_scroll)
        a->ex_scroll = a->ex_sel;
    if (a->ex_sel >= a->ex_scroll + rows)
        a->ex_scroll = a->ex_sel - rows + 1;
    if (a->ex_scroll > max)
        a->ex_scroll = max;
    if (a->ex_scroll < 0)
        a->ex_scroll = 0;
}

static int ex_ext_eq(const char *name, const char *ext)
{
    const char *dot = strrchr(name, '.');
    int i = 0;

    if (!dot || dot == name || !dot[1])
        return 0;
    dot++;
    while (dot[i] && ext[i]) {
        char c = dot[i];
        char e = ext[i];

        if (c >= 'A' && c <= 'Z')
            c = (char)(c - 'A' + 'a');
        if (e >= 'A' && e <= 'Z')
            e = (char)(e - 'A' + 'a');
        if (c != e)
            return 0;
        i++;
    }
    return dot[i] == 0 && ext[i] == 0;
}

static int ex_is_text(const char *name)
{
    static const char *exts[] = {
        "txt", "text", "md", "log", "ini", "cfg", "conf", "c", "h", "py",
        "json", "xml", "html", "htm", "css", "js", "csv", "nfo", "yaml",
        "yml", "toml", "sh"
    };

    for (int i = 0; i < (int)(sizeof(exts) / sizeof(exts[0])); i++)
        if (ex_ext_eq(name, exts[i]))
            return 1;
    return 0;
}

static void ex_open_mode(int app, int mode)
{
    struct app *a = &apps[app];
    char path[EX_PATH_MAX];

    if (!a->alive || a->type != APP_EXPLORER)
        return;
    strcpy(path, a->ex_choose_path);
    a->ex_choose = 0;
    ex_dlg_app = -1;
    ex_dlg_hot = -1;
    if (mode == 0) {
        printf("gui: explorer: open text %s\n", path);
        flush();
        if (app_spawn_editor(path) < 0)
            toast_show("Слишком много окон", 1);
    } else if (mode == 1) {
        printf("gui: explorer: open script %s\n", path);
        flush();
        if (app_spawn_script(path) < 0)
            toast_show("Слишком много окон", 1);
    } else {
        printf("gui: explorer: chooser canceled\n");
        flush();
    }
    repaint_all();
}

static void ex_activate(int i)
{
    struct app *a = &apps[i];
    char path[EX_PATH_MAX];
    const char *name;

    if (!a->alive || a->type != APP_EXPLORER || a->ex_count <= 0)
        return;
    if (a->ex_sel < 0 || a->ex_sel >= a->ex_count)
        return;
    name = a->ex_name[a->ex_sel];
    if (!strcmp(name, "..")) {
        char up[EX_PATH_MAX];

        ex_parent_path(a->ex_dir, up, sizeof(up));
        ex_navigate(a, up, 1);
        repaint_all();
        return;
    }
    ex_join(a->ex_dir, name, path, sizeof(path));
    if (a->ex_type[a->ex_sel] == DT_DIR) {
        ex_navigate(a, path, 1);
        repaint_all();
        return;
    }
    if (ex_ext_eq(name, "sh")) {
        strcpy(a->ex_choose_path, path);
        ex_open_mode(i, 1);
        return;
    }
    if (ex_is_text(name)) {
        strcpy(a->ex_choose_path, path);
        ex_open_mode(i, 0);
        return;
    }
    strcpy(a->ex_choose_path, path);
    a->ex_choose = 1;
    ex_dlg_app = i;
    ex_dlg_hot = 0;
    printf("gui: explorer: chooser %s\n", path);
    flush();
    repaint_all();
}

static int ex_dlg_active(void)
{
    struct app *a;

    if (ex_dlg_app < 0 || ex_dlg_app >= MAX_APPS)
        return 0;
    a = &apps[ex_dlg_app];
    return a->alive && a->type == APP_EXPLORER && a->ex_choose;
}

static void exdlg_geom(int *x, int *y, int *w, int *h)
{
    *w = 460;
    *h = 200;
    *x = (fbw - *w) / 2;
    *y = (fbh - *h) / 2;
}

static void exdlg_opt_rect(int k, int *x, int *y, int *w, int *h)
{
    int bx, by, bw, bh;

    exdlg_geom(&bx, &by, &bw, &bh);
    *x = bx + 20;
    *y = by + 70 + k * 34;
    *w = bw - 40;
    *h = 30;
}

static void exdlg_close(void)
{
    if (ex_dlg_app >= 0 && ex_dlg_app < MAX_APPS)
        apps[ex_dlg_app].ex_choose = 0;
    ex_dlg_app = -1;
    ex_dlg_hot = -1;
    repaint_all();
}

static void exdlg_accept(int mode)
{
    int app = ex_dlg_app;

    if (!ex_dlg_active())
        return;
    ex_open_mode(app, mode);
}

static void exdlg_draw(void)
{
    int bx, by, bw, bh;
    struct app *a;
    char info[EX_PATH_MAX + 24];

    if (!ex_dlg_active())
        return;
    a = &apps[ex_dlg_app];
    exdlg_geom(&bx, &by, &bw, &bh);
    shadow_rect(bx + 6, by + 6, bw, bh, 104);
    rrect(bx - 1, by - 1, bw + 2, bh + 2, 7, COL_EX_EDGE);
    rrect(bx, by, bw, bh, 6, COL_EDIT_BG);
    rrect_top(bx, by, bw, 26, 6, COL_WIN_TTL);
    rect(bx + 12, by + 26, bw - 24, 1, COL_LINE_HI);
    text(bx + 14, by + 5, "Чем открыть?", COL_TEXT, 0xFFFFFFFFu);

    strcpy(info, a->ex_choose_path);
    text_clip(bx + 16, by + 38, bx + bw - 16, info,
              COL_EDIT_FG, COL_EDIT_BG);
    text(bx + 16, by + 52, "Выберите существующее приложение:",
         COL_EDIT_DIM, COL_EDIT_BG);

    for (int k = 0; k < 3; k++) {
        int x, y, w, h;
        int hot = (k == ex_dlg_hot);

        exdlg_opt_rect(k, &x, &y, &w, &h);
        rrect(x, y, w, h, 4, hot ? COL_EX_SEL : COL_EX_BAR);
        if (k == 0)
            text(x + 10, y + (h - CELL_H) / 2, "Блокнот  (текст)",
                 hot ? COL_EDIT_BG : COL_EX_FILE,
                 hot ? COL_EX_SEL : COL_EX_BAR);
        else if (k == 1)
            text(x + 10, y + (h - CELL_H) / 2, "Терминал  (запустить)",
                 hot ? COL_EDIT_BG : COL_EX_FILE,
                 hot ? COL_EX_SEL : COL_EX_BAR);
        else
            text(x + 10, y + (h - CELL_H) / 2, "Отмена",
                 hot ? COL_EDIT_BG : COL_EX_DIM,
                 hot ? COL_EX_SEL : COL_EX_BAR);
    }
}

static void exdlg_hover(int mx, int my)
{
    int hot = -1;

    if (!ex_dlg_active())
        return;
    for (int k = 0; k < 3; k++) {
        int x, y, w, h;

        exdlg_opt_rect(k, &x, &y, &w, &h);
        if (mx >= x && mx < x + w && my >= y && my < y + h) {
            hot = k;
            break;
        }
    }
    if (hot != ex_dlg_hot) {
        ex_dlg_hot = hot;
        repaint_all();
    }
}

static void exdlg_click(int x, int y)
{
    if (!ex_dlg_active())
        return;
    for (int k = 0; k < 3; k++) {
        int ox, oy, ow, oh;

        exdlg_opt_rect(k, &ox, &oy, &ow, &oh);
        if (x >= ox && x < ox + ow && y >= oy && y < oy + oh) {
            exdlg_accept(k);
            return;
        }
    }
}

static int exdlg_key(uint8_t c)
{
    if (!ex_dlg_active())
        return 0;
    if (c == 0x1B || c == 0x04) {
        exdlg_close();
        return 1;
    }
    if (c == KBD_KEY_UP || c == KBD_KEY_DOWN) {
        ex_dlg_hot += c == KBD_KEY_UP ? -1 : 1;
        if (ex_dlg_hot < 0)
            ex_dlg_hot = 0;
        if (ex_dlg_hot > 2)
            ex_dlg_hot = 2;
        repaint_all();
        return 1;
    }
    if (c == 0x0D || c == 0x0A) {
        if (ex_dlg_hot < 0)
            ex_dlg_hot = 0;
        exdlg_accept(ex_dlg_hot);
        return 1;
    }
    return 1;                            /* модальный: прочее глотаем         */
}

/* Иконки рисуем формами: в битмапном шрифте нет 📁/📄 (и эмодзи вне
 * BMP ему тоже не по зубам). Каталог — жёлтая папка с язычком, файл —
 * светлый лист с загнутым уголком. */
static void ex_icon(int x, int y, int dir, uint32_t c, uint32_t bg)
{
    if (dir) {
        rect(x, y + 4, 14, 10, c);
        rect(x, y + 2, 7, 3, c);
        rect(x + 2, y + 6, 10, 1, bg);
    } else {
        rect(x + 1, y + 2, 11, 14, c);
        rect(x + 10, y + 2, 2, 2, bg);
        for (int i = 0; i < 4; i++)
            rect(x + 4, y + 6 + i * 2, 5, 1, bg);
    }
}

static void ex_btn_rect(const struct app *a, int k, int *x, int *y,
                        int *w, int *h)
{
    int xx = win_cx(a) + 4;

    for (int i = 0; i < k; i++)
        xx += EX_BTN_W[i] + 4;
    *x = xx;
    *y = win_cy(a) + 4;
    *w = EX_BTN_W[k];
    *h = 20;
}

static void ex_scroll_to_y(struct app *a, int y)
{
    int ly = ex_list_y(a);
    int lh = ex_list_h(a);
    int max = ex_scroll_max(a);
    int th;
    int rel;

    if (max <= 0)
        return;
    th = lh * ex_rows(a) / (a->ex_count > 0 ? a->ex_count : 1);
    if (th < 12)
        th = 12;
    if (th > lh)
        th = lh;
    rel = y - ly - th / 2;
    if (rel < 0)
        rel = 0;
    if (rel > lh - th)
        rel = lh - th;
    a->ex_scroll = (lh > th) ? rel * max / (lh - th) : 0;
    if (a->ex_scroll > max)
        a->ex_scroll = max;
}

static void draw_explorer_content(struct app *a)
{
    int lx = win_cx(a);
    int ly = ex_list_y(a);
    int lw = a->w - 4;
    int lh = ex_list_h(a);
    int rows = ex_rows(a);
    int overflow = a->ex_count > rows;
    int sy = ex_status_y(a);

    cursor_erase();
    rect(win_cx(a), win_cy(a), a->w - 4,
         a->h - 4 - TBH, COL_EX_BG);

    /* Панель инструментов. */
    rect(lx, win_cy(a), lw, EX_TOOL_H, COL_EX_BAR);
    for (int k = 0; k < 4; k++) {
        int bx, by, bw, bh;
        int disabled = (k == 0 && a->ex_hist_n == 0) ||
                       (k == 1 && !strcmp(a->ex_dir, "/"));
        int hot = (a->ex_hot_btn == k) && !disabled;
        uint32_t bg = hot ? COL_EX_SEL : COL_EDIT_BG;
        uint32_t fg = disabled ? blend(COL_EX_DIM, COL_EX_BAR, 120)
                               : (hot ? COL_EDIT_BG : COL_EX_FILE);

        ex_btn_rect(a, k, &bx, &by, &bw, &bh);
        rrect(bx, by, bw, bh, 3, bg);
        text(bx + 6, by + 2, EX_BTN_TXT[k], fg, bg);
    }

    /* Поле пути: белое, только для чтения. */
    {
        int px = win_cx(a) + 4;
        int py = win_cy(a) + 4;
        int pw = a->w - 8;

        for (int k = 0; k < 4; k++)
            pw -= EX_BTN_W[k] + 4;
        px += 4 * 4;
        for (int k = 0; k < 4; k++)
            px += EX_BTN_W[k];
        if (pw > 20) {
            rrect(px, py, pw, 20, 3, COL_EDIT_BG);
            text_clip(px + 6, py + 2, px + pw - 4, a->ex_dir,
                      COL_EX_FILE, COL_EDIT_BG);
        }
    }

    /* Список. */
    rect(lx, ly, lw, lh, COL_EX_BG);
    for (int r = 0; r < rows; r++) {
        int idx = a->ex_scroll + r;
        int ry = ly + r * EX_ROW;
        int dir;
        uint32_t fg, bg;
        int selected;

        if (idx >= a->ex_count)
            break;
        selected = idx == a->ex_sel;
        bg = selected ? COL_EX_SEL
                      : (a->ex_hot_row == idx ? blend(COL_EX_SEL, COL_EX_BG, 36)
                                              : COL_EX_BG);
        dir = a->ex_type[idx] == DT_DIR;
        fg = selected ? COL_EDIT_BG : (dir ? COL_EX_DIR : COL_EX_FILE);
        rect(lx, ry, lw - (overflow ? EX_SBAR_W : 0), EX_ROW, bg);
        ex_icon(lx + 6, ry + 2, dir, fg, bg);
        text_clip(lx + 26, ry + 2, lx + lw - 8 - (overflow ? EX_SBAR_W : 0),
                  a->ex_name[idx], fg, bg);
    }

    /* Полоса прокрутки: желоб + ползунок (тянуть не нужно — клик/колесо). */
    if (overflow) {
        int sbm = ex_scroll_max(a);
        int th = lh * rows / a->ex_count;
        int ty = ly;

        if (th < 12)
            th = 12;
        if (th > lh)
            th = lh;
        if (sbm > 0)
            ty += (lh - th) * a->ex_scroll / sbm;
        rect(ex_bar_x(a), ly, EX_SBAR_W, lh,
             blend(COL_EX_BG, COL_EX_DIM, 22));
        rrect(ex_bar_x(a) + 2, ty, EX_SBAR_W - 4, th, 2,
              blend(COL_EX_DIM, COL_EX_BAR, 40));
    }

    /* Строка состояния. */
    rect(lx, sy, lw, EX_STATUS_H, COL_EX_BAR);
    {
        char info[96];
        char *p = ed_stpcpy(info, "Объектов: ");
        int cap = (int)sizeof(info) - 1;

        p = ed_putint(p, a->ex_count);
        if (a->ex_count > 0 && a->ex_sel >= 0 && a->ex_sel < a->ex_count) {
            *p++ = ' ';
            *p++ = '|';
            *p++ = ' ';
            for (int i = 0; a->ex_name[a->ex_sel][i] && p - info < cap; i++)
                *p++ = a->ex_name[a->ex_sel][i];
            *p = 0;
        }
        text_clip(lx + 6, sy + 1, lx + lw - 6, info,
                  COL_EX_FILE, COL_EX_BAR);
    }
}

static void ex_hover(int mx, int my)
{
    int hit = -1;
    int hb = -1, hr = -1;

    if (ex_dlg_active())
        return;
    for (int pass = 0; pass <= MAX_APPS; pass++) {
        int idx = pass == 0 ? app_focus : pass - 1;
        struct app *a;

        if (idx < 0 || idx >= MAX_APPS)
            continue;
        if (pass != 0 && idx == app_focus)
            continue;
        a = &apps[idx];
        if (!a->alive || a->minimized || a->type != APP_EXPLORER)
            continue;
        if (mx >= a->x && mx < a->x + a->w &&
            my >= a->y && my < a->y + a->h) {
            hit = idx;
            break;
        }
    }
    if (hit >= 0) {
        struct app *a = &apps[hit];

        for (int k = 0; k < 4; k++) {
            int x, y, w, h;

            ex_btn_rect(a, k, &x, &y, &w, &h);
            if (mx >= x && mx < x + w && my >= y && my < y + h) {
                hb = k;
                break;
            }
        }
        if (my >= ex_list_y(a) && my < ex_list_y(a) + ex_list_h(a) &&
            mx < ex_bar_x(a)) {
            int r = (my - ex_list_y(a)) / EX_ROW;
            int idx = a->ex_scroll + r;

            if (idx >= 0 && idx < a->ex_count)
                hr = idx;
        }
    }
    {
        int changed = 0;

        for (int i = 0; i < MAX_APPS; i++) {
            struct app *a = &apps[i];

            if (!a->alive || a->type != APP_EXPLORER)
                continue;
            if (i == hit) {
                if (a->ex_hot_btn != hb || a->ex_hot_row != hr)
                    changed = 1;
                a->ex_hot_btn = hb;
                a->ex_hot_row = hr;
            } else if (a->ex_hot_btn != -1 || a->ex_hot_row != -1) {
                a->ex_hot_btn = -1;
                a->ex_hot_row = -1;
                changed = 1;
            }
        }
        if (changed)
            repaint_all();
    }
}

static void ex_wheel(int i, int dir)
{
    struct app *a = &apps[i];
    int max;

    if (!a->alive || a->type != APP_EXPLORER)
        return;
    max = ex_scroll_max(a);
    a->ex_scroll += dir;
    if (a->ex_scroll < 0)
        a->ex_scroll = 0;
    if (a->ex_scroll > max)
        a->ex_scroll = max;
    draw_explorer_content(a);
}

static void ex_click(int i, int x, int y)
{
    struct app *a = &apps[i];

    if (!a->alive || a->type != APP_EXPLORER)
        return;

    for (int k = 0; k < 4; k++) {
        int bx, by, bw, bh;

        ex_btn_rect(a, k, &bx, &by, &bw, &bh);
        if (x >= bx && x < bx + bw && y >= by && y < by + bh) {
            if (k == 0) {
                if (a->ex_hist_n > 0)
                    ex_back(a);
            } else if (k == 1) {
                char up[EX_PATH_MAX];

                ex_parent_path(a->ex_dir, up, sizeof(up));
                ex_navigate(a, up, 1);
            } else if (k == 2) {
                char home[EX_PATH_MAX];

                ex_home_path(home, sizeof(home));
                ex_navigate(a, home, 1);
            } else {
                ex_refresh(a);
                printf("gui: explorer: refresh %s\n", a->ex_dir);
                flush();
            }
            return;
        }
    }

    if (y < ex_list_y(a) || y >= ex_list_y(a) + ex_list_h(a))
        return;
    if (x >= ex_bar_x(a)) {
        ex_scroll_to_y(a, y);
        return;
    }
    {
        int r = (y - ex_list_y(a)) / EX_ROW;
        int idx = a->ex_scroll + r;
        uint32_t now = uptime_cs();
        int dbl = 0;

        if (idx < 0 || idx >= a->ex_count)
            return;
        dbl = idx == last_ex_app &&
              now - last_ex_cs <= 40u &&
              (x > last_ex_x ? x - last_ex_x : last_ex_x - x) <= 8 &&
              (y > last_ex_y ? y - last_ex_y : last_ex_y - y) <= 8;
        a->ex_sel = idx;
        ex_follow(a);
        last_ex_app = idx;
        last_ex_cs = now;
        last_ex_x = x;
        last_ex_y = y;
        if (dbl) {
            last_ex_app = -1;
            ex_activate(i);
        }
    }
}

static int ex_key(int i, uint8_t c)
{
    struct app *a = &apps[i];
    int rows;

    if (!a->alive || a->type != APP_EXPLORER)
        return 0;
    if (c == 0x04 || c == 0x17) {        /* Ctrl+D / Ctrl+W — закрыть         */
        app_close(i);
        return 1;
    }
    if (c == 0x12) {                     /* Ctrl+R — обновить                 */
        ex_refresh(a);
        printf("gui: explorer: refresh %s\n", a->ex_dir);
        flush();
        repaint_all();
        return 0;
    }
    rows = ex_rows(a);
    if (c == KBD_KEY_UP) {
        a->ex_sel--;
        ex_follow(a);
        repaint_all();
    } else if (c == KBD_KEY_DOWN) {
        a->ex_sel++;
        ex_follow(a);
        repaint_all();
    } else if (c == KBD_KEY_PGUP) {
        a->ex_sel -= rows;
        ex_follow(a);
        repaint_all();
    } else if (c == KBD_KEY_PGDN) {
        a->ex_sel += rows;
        ex_follow(a);
        repaint_all();
    } else if (c == KBD_KEY_HOME) {
        a->ex_sel = 0;
        ex_follow(a);
        repaint_all();
    } else if (c == KBD_KEY_END) {
        a->ex_sel = a->ex_count - 1;
        ex_follow(a);
        repaint_all();
    } else if (c == KBD_KEY_LEFT || c == 0x08) {
        ex_back(a);
        repaint_all();
    } else if (c == KBD_KEY_RIGHT) {
        ex_activate(i);
    } else if (c == 0x0D || c == 0x0A) {
        ex_activate(i);
    }
    return 0;
}

/* --- геометрия стола (вычисляется один раз после fb_setup) ----------------- */

static void layout(void)
{
    taskbar_y = fbh - 28;
    btn_x = 6;  btn_y = taskbar_y + 5;  btn_w = 104;  btn_h = 18;
    dock_x0  = btn_x + btn_w + 8;        /* плитки сразу после «Пуска»        */
}

/* Forward-объявления: порядок отрисовки в файле — фон → док → окна →
 * меню, но клики/репаинт ссылаются на весь комплект сразу. */
static void draw_dock(void);
static void draw_menu(int hot);
static void draw_ctx(void);
static void draw_app_window(struct app *a, int active);
static void draw_term_content(struct app *a);
static const uint32_t *app_line(const struct app *a, int ln);

/* --- отрисовка ------------------------------------------------------------ */

/* Скруглить ТОЛЬКО верхние r рядов — заголовки окон (низ остаётся прямой). */
static void rrect_top(int x, int y, int w, int h, int r, uint32_t c)
{
    for (int j = 0; j < h; j++) {
        int li = 0, ri = 0;

        if (j < r) {
            li = corner_inset(r, j);
            ri = corner_inset(r, j);     /* углы симметричны                  */
        }
        for (int i = li; i < w - ri; i++)
            px(x + i, y + j, c);
    }
}

/* Статусы ховеров (btn_hot / menu_hot / dock_hot объявлены выше, в блоке
 * состояния окон). Честное упрощение: после полной перерисовки стола
 * ховеры рисуются «холодными» и ждут следующего движения мыши — Win 9x. */

/* Кнопка «Пуск»: под курсором расцветает (лицо и полоска теплее). */
static void draw_start(int hot)
{
    uint32_t face   = hot ? COL_PANEL_HOT : COL_BTN;
    uint32_t stripe = hot ? COL_LINE_HI : COL_ACCENT;

    rect(btn_x, btn_y, btn_w, btn_h, face);
    rect(btn_x, btn_y, 4, btn_h, stripe);
    text_center(btn_x + 4, btn_y + (btn_h - CELL_H) / 2,
                btn_w - 4, "Пуск", COL_TEXT, 0xFFFFFFFFu);
}

/* Маскот RedCat: голова с ушами, глаза-янтарь, носик и усы. Голова сидит в
 * тёмно-красном «светильнике»: ореол рисует своё пятно поверх градиента
 * стола, так что кот читается и в темноте, и на светлом «небе». Мы не лезли
 * в акцентный цвет (190,40,40) намеренно: он держит рамки панели задач —
 * и счётчик gt-desktop не должен смешивать обводку и кота. */
static void draw_cat(int cx, int cy, int r, int label)
{
    /* Два кольца ореола: чем ближе к голове, тем плотнее красное тонирует
     * градиент стола под собой (лерп от desk_col той же строки — фон на
     * глазах «утолщается» к силуэту). */
    for (int ring = 1; ring >= 0; ring--) {
        int rr = ring == 1 ? r + 16 : r + 7;
        int t  = ring == 1 ? 52 : 96;

        for (int dy = -rr; dy <= rr; dy++) {
            int hw = 0;

            while ((long long)(hw + 1) * (hw + 1) + (long long)dy * dy <=
                   (long long)rr * rr)
                hw++;
            if (hw <= 0)
                continue;
            uint32_t c = blend(desk_col(cy + dy), COL_CAT, t);
            for (int dx = -hw; dx <= hw; dx++)
                px(cx + dx, cy + dy, c);
        }
    }

    /* Голова — круг радиуса r, span по строкам. */
    for (int dy = -r; dy <= r; dy++) {
        int hw = 0;

        while ((long long)(hw + 1) * (hw + 1) + (long long)dy * dy <=
               (long long)r * r)
            hw++;
        for (int dx = -hw; dx <= hw; dx++)
            px(cx + dx, cy + dy, COL_CAT);
    }

    /* Уши: треугольник от вершины над головой до базы, врастающей в круг.
     * Внутреннее ухо — тот же треугольник, стянутый к центроиду на 45%.
     * Триангулировать строками: у каждой строки — лерп по обоим рёбрам;
     * span рисуем по min/max, потому что ребро может вести в любую
     * сторону (уходящее вогнутое основание). */
    for (int side = -1; side <= 1; side += 2) {
        int ax = cx + side * (r - 4),  ay = cy - r - 12;   /* вершина       */
        int bx = cx + side * 2,        by = cy - r + 4;   /* база внутрь   */
        int qx = cx + side * (r + 6),  qy = by;           /* база наружу   */
        int h  = by - ay;

        if (h <= 0)
            continue;
        /* заполненный треугольник ABC строками */
        for (int j = 0; j <= h; j++) {
            int t  = j * 255 / h;
            int x1 = ax + (bx - ax) * t / 255;
            int x2 = ax + (qx - ax) * t / 255;

            if (x1 > x2) { int s = x1; x1 = x2; x2 = s; }
            for (int x = x1; x <= x2; x++)
                px(x, ay + j, COL_CAT);
        }
        /* внутреннее ухо: вершины, тянутые к центроиду */
        int gx = (ax + bx + qx) / 3, gy = (ay + by + qy) / 3;
        int iax = ax + (gx - ax) * 45 / 100, iay = ay + (gy - ay) * 45 / 100;
        int ibx = bx + (gx - bx) * 45 / 100, iby = by + (gy - by) * 45 / 100;
        int iqx = qx + (gx - qx) * 45 / 100;
        int ih  = iby - iay;

        if (ih <= 0)
            continue;
        for (int j = 0; j <= ih; j++) {
            int t  = j * 255 / ih;
            int x1 = iax + (ibx - iax) * t / 255;
            int x2 = iax + (iqx - iax) * t / 255;

            if (x1 > x2) { int s = x1; x1 = x2; x2 = s; }
            for (int x = x1; x <= x2; x++)
                px(x, iay + j, COL_CAT_IN);
        }
    }

    /* Глаза: две вертикальные янтарные щели (кот «смотрит»). */
    rect(cx - r / 3, cy - 4, 3, 6, COL_CAT_EYE);
    rect(cx + r / 3 - 2, cy - 4, 3, 6, COL_CAT_EYE);
    /* Носик — 3 пикселя, симметрично от cx. */
    rect(cx - 1, cy + 5, 3, 3, COL_CAT_NOSE);
    /* Усы: по три с каждой стороны, чуть веером вниз. */
    for (int side = -1; side <= 1; side += 2) {
        for (int w = 0; w < 3; w++) {
            int y0 = cy + 2 + w * 4;
            int x0 = cx + side * (r + 1);

            for (int i = 0; i < 16; i++)
                px(x0 + side * i, y0 + w * i / 8 - w, COL_MAGIC);
        }
    }

    /* Подпись под маскотом: фирменное имя тем же приглушённым тоном.
     * На маленьких «портретных» котах (лorgin) подпись не нужна — там
     * подпись рисует сам экран логина, крупнее и по центру панели. */
    if (label)
        text_center(cx - 40, cy + r + 14, 80, "RedCatOS",
                    COL_DIM, 0xFFFFFFFFu);
}

/* Часы панели задач: ЧЕСТНЫЙ аптайм «UP HH:MM:SS» (RTC в системе нет).
 * Место — правый край панели; рисуем только свою полосу, чтобы тик раз
 * в секунду не перекрашивал весь стол. Ширина фиксирована: 11 глифов
 * (2 буквы + пробел + 8 цифр) — цифры не «прыгают» по горизонтали. */
static void draw_clock(void)
{
    char t[16];
    uint32_t total = uptime_cs() / 100u;
    int h = (int)(total / 3600u);
    int m = (int)((total / 60u) % 60u);
    int s = (int)(total % 60u);
    int x = fbw - 10 - 11 * CELL_W;
    int y = taskbar_y + (fbh - taskbar_y - CELL_H) / 2;

    if (h > 99)
        h = 99;
    t[0]  = (char)('0' + h / 10);
    t[1]  = (char)('0' + h % 10);
    t[2]  = ':';
    t[3]  = (char)('0' + m / 10);
    t[4]  = (char)('0' + m % 10);
    t[5]  = ':';
    t[6]  = (char)('0' + s / 10);
    t[7]  = (char)('0' + s % 10);
    t[8]  = 0;

    rect(x - 6, taskbar_y + 2, 6 + 11 * CELL_W + 10,
         fbh - taskbar_y - 2, COL_TASKBAR);
    text(x, y, "UP", COL_DIM, 0xFFFFFFFFu);
    text(x + 3 * CELL_W, y, t, COL_TEXT, 0xFFFFFFFFu);
}

/* Рабочий стол: градиентное небо + маскот + панель задач + кнопка «Пуск»
 * + док открытых приложений. ОКНА ЗДЕСЬ НЕ РИСУЮТСЯ: клик по «Пуск»
 * перекрашивает только фон/панель, окна рисует repaint_all ПОВЕРХ —
 * именно поэтому открытие меню не «ущемляет» терминал. */
/* --- desktop wallpaper cache: deep-space gradient + soft nebula + stars --- */
static uint32_t wall_color(int x, int y)
{
    int t = taskbar_y > 1 ? y * 255 / (taskbar_y - 1) : 0;
    int r = 21 + t * 7 / 255;
    int g = 3 + t * 2 / 255;
    int b = 8 + t * 3 / 255;
    int cx, cy, rad, f;
    long dx, dy, d2, rr;

    /* red nebula, upper-right */
    cx = fbw * 3 / 4; cy = taskbar_y / 3; rad = fbw * 3 / 5;
    dx = x - cx; dy = y - cy; d2 = dx * dx + dy * dy; rr = (long)rad * rad;
    if (d2 < rr) {
        f = (int)((rr - d2) * 76 / rr);
        r += f * 62 / 76;
        g += f * 8 / 76;
        b += f * 12 / 76;
    }
    /* warm crimson haze, lower-left */
    cx = fbw / 5; cy = taskbar_y * 4 / 5; rad = fbw / 2;
    dx = x - cx; dy = y - cy; d2 = dx * dx + dy * dy; rr = (long)rad * rad;
    if (d2 < rr) {
        f = (int)((rr - d2) * 42 / rr);
        r += f * 34 / 42;
        g += f * 5 / 42;
        b += f * 7 / 42;
    }
    /* vignette */
    dx = x - fbw / 2; dy = y - taskbar_y / 2;
    d2 = dx * dx + dy * dy;
    rr = (long)(fbw * fbw / 4 + taskbar_y * taskbar_y / 4);
    if (d2 > rr / 2) {
        f = (int)((d2 - rr / 2) * 78 / (rr / 2));
        if (f > 78) f = 78;
        r -= f * 4 / 5;
        g -= f * 2 / 5;
        b -= f * 3 / 5;
    }
    if (r < 0) r = 0; if (r > 255) r = 255;
    if (g < 0) g = 0; if (g > 255) g = 255;
    if (b < 0) b = 0; if (b > 255) b = 255;
    return RGB(r, g, b);
}

static void wall_build(void)
{
    uint32_t seed = 0x9E3779B9u;

    if (wall_ready && wall_w == fbw && wall_h == fbh)
        return;
    for (int y = 0; y < taskbar_y && y < WALL_MAX_H; y++)
        for (int x = 0; x < fbw && x < WALL_MAX_W; x++)
            wall_buf[y * WALL_MAX_W + x] = wall_color(x, y);

    for (int i = 0; i < 260; i++) {
        seed = seed * 1664525u + 1013904223u;
        int sx = (int)((seed >> 8) % (uint32_t)fbw);
        seed = seed * 1664525u + 1013904223u;
        int sy = (int)((seed >> 8) % (uint32_t)(taskbar_y > 1 ? taskbar_y : 1));
        seed = seed * 1664525u + 1013904223u;
        int br = 34 + (int)((seed >> 16) % 110u);
        int bb = br + 18; if (bb > 255) bb = 255;
        wall_buf[sy * WALL_MAX_W + sx] = RGB(bb, br, br);
        if ((seed & 15u) == 0 && sx + 1 < fbw) {
            int b2 = br / 2;
            wall_buf[sy * WALL_MAX_W + sx + 1] = RGB(b2 + 10, b2, b2);
        }
        if ((seed & 31u) == 0 && sy + 1 < taskbar_y) {
            int b2 = br / 2;
            wall_buf[(sy + 1) * WALL_MAX_W + sx] = RGB(b2 + 10, b2, b2);
        }
    }
    wall_w = fbw; wall_h = fbh; wall_ready = 1;
}

static void wall_blit(int x, int y, int w, int h)
{
    if (!wall_ready || wall_w != fbw || wall_h != fbh)
        wall_build();
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > fbw) w = fbw - x;
    if (y + h > taskbar_y) h = taskbar_y - y;
    if (w <= 0 || h <= 0)
        return;
    for (int j = 0; j < h; j++) {
        int sy = y + j;
        if (fbbpp == 32) {
            uint8_t *dst = (uint8_t *)(uintptr_t)(lfb + (size_t)sy * fbpitch + (size_t)x * 4);
            memcpy(dst, &wall_buf[sy * WALL_MAX_W + x], (size_t)w * 4);
        } else {
            for (int i = 0; i < w; i++)
                px(x + i, sy, wall_buf[sy * WALL_MAX_W + x + i]);
        }
    }
}

static void draw_desktop(void)
{
    wall_build();
    wall_blit(0, 0, fbw, taskbar_y);         /* план: стол выше панели           */

    /* Панель задач: плоская «полка» + 2-пиксельная красная линия сверху. */
    rect(0, taskbar_y, fbw, fbh - taskbar_y, COL_TASKBAR);
    rect(0, taskbar_y, fbw, 2, COL_ACCENT);

    draw_start(btn_hot);                 /* ховер обязан пережить перерисовку */
    draw_dock();
    draw_clock();
}

/* Расписаем плитки дока: у терминала подпись "sh" (масштаб плитки таков,
 * что длинные слова не влезают; для будущих типов — короткие метки). */
static const char *dock_label(const struct app *a)
{
    if (a->type == APP_EDIT)
        return "ed";
    if (a->type == APP_EXPLORER)
        return "ex";
    return "sh";
}

/* Док: плитка на каждое живое окно; активное — светлее с красной чертой,
 * свёрнутое — блёклым текстом без черты. */
static void draw_dock(void)
{
    int k = 0;

    for (int i = 0; i < MAX_APPS; i++) {
        struct app *a = &apps[i];
        int x, y, w, h;
        uint32_t face;
        uint32_t fg;

        if (!a->alive)
            continue;
        app_dock_rect(k++, &x, &y, &w, &h);
        face = (i == app_focus && !a->minimized) ? COL_PANEL_HOT : COL_BTN;
        if (i == dock_hot)
            face = COL_PANEL_HOT;
        rrect(x, y, w, h, 3, face);
        fg = a->minimized ? blend(COL_TEXT, COL_TASKBAR, 120) : COL_TEXT;
        text_center(x, y + (h - CELL_H) / 2, w, dock_label(a),
                    fg, 0xFFFFFFFFu);
        if (!a->minimized)
            rect(x + 6, y + h - 4, w - 12, 2, COL_LINE_HI);
    }
}

/* Строка меню: имя юзера и подпись секции — без карточки (юзеру — яркий
 * MAGIC, подписи — приглушённые с лёгкой линией), пункт — карточка с
 * подсветкой под мышью. */
static void draw_menu_row(int i, int hot)
{
    int x, y, w, h;

    menu_item_rect(i, &x, &y, &w, &h);
    if (MENU[i].kind == ROW_USER) {
        text(x + 10, y + (h - CELL_H) / 2, MENU[i].label,
             COL_MAGIC, 0xFFFFFFFFu);
        return;
    }
    if (MENU[i].kind == ROW_LABEL) {
        text(x + 10, y + (h - CELL_H) / 2, MENU[i].label,
             blend(COL_TEXT, COL_PANEL, 110), 0xFFFFFFFFu);
        rect(x + 10, y + h - 1, w - 20, 1,
             blend(COL_PANEL, COL_TEXT, 48));
        return;
    }
    rrect(x + 5, y + 3, w - 10, h - 6, 3, hot ? COL_PANEL_HOT : COL_BTN);
    text(x + 12, y + (h - CELL_H) / 2, MENU[i].label, COL_TEXT,
         0xFFFFFFFFu);
}

/* Меню «Пуск»: секции «Приложения», «Питание», «Сеанс» + пункты.
 * Рисуем С ПОСЛЕДНИМ слоем (после окон) — меню всегда поверх. */
static void draw_menu(int hot)
{
    int x = btn_x;
    int top = taskbar_y - MENU_N * MENU_ROW;

    /* Панель светлее фона, иначе на тёмном градиенте она растворяется и
     * карточки пунктов висят в воздухе; остов — лерп к тексту на 40%.
     * Тень рисуем ДО панели (панель прикроет её внутренность). */
    shadow_rect(x + 4, top + 4, MENU_W, MENU_N * MENU_ROW, 96);
    rrect(x - 1, top - 1, MENU_W + 2, MENU_N * MENU_ROW + 2, 7,
          blend(COL_PANEL, COL_TEXT, 40));
    rrect(x, top, MENU_W, MENU_N * MENU_ROW, 6, COL_PANEL);
    for (int i = 0; i < MENU_N; i++)
        draw_menu_row(i, MENU[i].kind == ROW_ITEM && i == hot);
}

/* Контекстное меню: панель как у «Пуск», строки-карточки с ховером.
 * Рисуется последним слоем — поверх окон и «Пуск». */
static void draw_ctx(void)
{
    int n = ctx_count();
    int h = n * CTX_ROW;

    shadow_rect(ctx_x + 4, ctx_y + 4, CTX_W, h, 96);
    rrect(ctx_x - 1, ctx_y - 1, CTX_W + 2, h + 2, 6,
          blend(COL_PANEL, COL_TEXT, 40));
    rrect(ctx_x, ctx_y, CTX_W, h, 5, COL_PANEL);
    for (int i = 0; i < n; i++) {
        int x, y, w, row;

        ctx_item_rect(i, &x, &y, &w, &row);
        rrect(x + 4, y + 3, w - 8, row - 6, 3,
              i == ctx_hot ? COL_PANEL_HOT : COL_BTN);
        text(x + 12, y + (row - CELL_H) / 2, ctx_label(i), COL_TEXT,
             0xFFFFFFFFu);
    }
}

/* Alt+Tab: временная панель со всеми живыми окнами и подсветкой того,
 * на которое переключились. Живёт 2.5 с (или до клика) — без key-up
 * от TTY удержание Alt не определить, поэтому это «мигающий» вариант
 * Windows-переключателя, а не модальный оверлей. */
static void draw_switcher(void)
{
    int n = 0, w = 232, h, x, y;

    for (int i = 0; i < MAX_APPS; i++)
        if (apps[i].alive)
            n++;
    if (n == 0)
        return;
    h = 26 + n * 20;
    x = (fbw - w) / 2;
    y = (taskbar_y - h) / 2;
    shadow_rect(x + 5, y + 5, w, h, 96);
    rrect(x - 1, y - 1, w + 2, h + 2, 7, blend(COL_PANEL, COL_TEXT, 40));
    rrect(x, y, w, h, 6, COL_PANEL);
    text(x + 12, y + 5, "Переключение окон", COL_DIM, 0xFFFFFFFFu);
    rect(x + 10, y + 22, w - 20, 1, blend(COL_PANEL, COL_TEXT, 48));
    {
        int k = 0;

        for (int i = 0; i < MAX_APPS; i++) {
            int ry = y + 26 + k * 20;
            uint32_t fg;

            if (!apps[i].alive)
                continue;
            rrect(x + 5, ry + 2, w - 10, 16, 3,
                  i == app_focus ? COL_PANEL_HOT : COL_BTN);
            fg = apps[i].type == APP_EDIT ? COL_MAGIC :
                 apps[i].type == APP_EXPLORER ? COL_EX_DIR : COL_TEXT;
            text(x + 14, ry + 2, apps[i].title, fg, 0xFFFFFFFFu);
            k++;
        }
    }
}

/* Заметка об отказе: полоса внизу справа над панелью задач. Зачем:
 * сценарий «нажал Выключить — ничего не произошло» должен быть виден:
 * под не-root ядро честно отвечает EPERM, и отказ уходил только в
 * serial, который в GUI никто не видит (баг-репорт Этапа 30). Ширина
 * — по числу глифов (utf8), а не байт: кириллица двухбайтная.
 * Живёт до следующего клика (сброс в desktop_click) — проще
 * честного таймера. */
static void draw_notice(void)
{
    int h = 20;
    int w = 24 + (utf8_codepoints(notice_name) +
                   utf8_codepoints(": не выполнено")) * CELL_W;
    int x = fbw - w - 10;
    int y = taskbar_y - h - 10;

    shadow_rect(x + 3, y + 3, w, h, 96);
    rrect(x, y, w, h, 4, COL_ACCENT);
    text(x + 12, y + (h - CELL_H) / 2, notice_name, COL_TEXT, 0xFFFFFFFFu);
    text(x + 12 + utf8_codepoints(notice_name) * CELL_W,
         y + (h - CELL_H) / 2, ": не выполнено", COL_TEXT, 0xFFFFFFFFu);
}

/* Показать тост на 3 секунды. Копирование длинного текста в сообщение не
 * входит (буфер фиксированный) — влезает короткая фраза, остальное в serial. */
static void toast_show(const char *msg, int err)
{
    int i = 0;

    while (msg[i] && i < (int)sizeof(toast_msg) - 1) {
        toast_msg[i] = msg[i];
        i++;
    }
    toast_msg[i] = 0;
    toast_err = err;
    toast_until = uptime_cs() + 300u;     /* 3 с                               */
    toast_pending = 1;
}

static void draw_toast(void)
{
    int h = 20;
    int w = 24 + utf8_codepoints(toast_msg) * CELL_W;
    int x = fbw - w - 10;
    int y = taskbar_y - h - 10;

    shadow_rect(x + 3, y + 3, w, h, 96);
    rrect(x, y, w, h, 4, toast_err ? COL_ACCENT : COL_PANEL);
    text(x + 12, y + (h - CELL_H) / 2, toast_msg, COL_TEXT, 0xFFFFFFFFu);
}

/* Полный кадр: фон + НЕактивные окна (в порядке слотов) + активное окно
 * поверх + меню (самое последнее). Все перерисовки стола — через эту
 * функцию (кроме локальных правок курсора), чтобы z-порядок был один.
 * Курсор стирается ДО кадра: стрелка не должна попасть в пиксели,
 * которые cur_save потом «вернёт» поверх СВЕЖЕГО фона (гост-артефакт
 * старого слоя: клик по «Пуск» оставлял контур стрелки на столе).
 * Вызывающий после repaint_all обязан вернуть курсор cursor_move. */

static int sens_btn_x = -1, sens_btn_y = -1, sens_btn_w = 0, sens_btn_h = 0;
static int sens_plus_x = 0, sens_plus_y = 0, sens_plus_w = 0, sens_plus_h = 0;
static int sens_minus_x = 0, sens_minus_y = 0, sens_minus_w = 0, sens_minus_h = 0;
static int sens_px = 0, sens_py = 0, sens_pw = 0, sens_ph = 0;


static void sens_apply(int *x, int *y)
{
    static int have = 0;
    static int raw_prev_x = 0, raw_prev_y = 0, cur_x = 0, cur_y = 0;

    if (!have) {
        have = 1;
        raw_prev_x = *x;
        raw_prev_y = *y;
        cur_x = *x;
        cur_y = *y;
        return;
    }
    cur_x += (int)((long)(*x - raw_prev_x) * mouse_gain / 100L);
    cur_y += (int)((long)(*y - raw_prev_y) * mouse_gain / 100L);
    if (cur_x < 0) cur_x = 0;
    if (cur_y < 0) cur_y = 0;
    if (cur_x >= fbw) cur_x = fbw - 1;
    /* Панель задач — обычная часть экрана: не отрезаем её от курсора.
     * Старый кламп по taskbar_y не давал даже навести «Пуск» и часы. */
    if (cur_y >= fbh) cur_y = fbh - 1;
    raw_prev_x = *x;
    raw_prev_y = *y;
    *x = cur_x;
    *y = cur_y;
}

static void draw_settings_panel(void)
{
    char buf[64];
    int w = 420, h = 160;
    int x = (fbw - w) / 2;
    int y = (taskbar_y - h) / 2;
    int pad = 16;
    int bwx = 26, bwy = 18;

    shadow_rect(x + 5, y + 5, w, h, 96);
    rrect(x, y, w, h, 8, COL_MAGIC);
    rrect(x + 1, y + 1, w - 2, h - 2, 7, COL_WIN_BG);
    rrect_top(x + 1, y + 1, w - 2, 28, 7, COL_WIN_TTL);

    text(x + 12, y + 6, "Настройки", COL_TEXT, 0xFFFFFFFFu);
    text(x + pad, y + 42, "Чувствительность мыши:", COL_TEXT, 0xFFFFFFFFu);
    {
        int i = 0, t = 0, x = mouse_gain;
        char tmp[16];

        if (x == 0)
            tmp[t++] = '0';
        else
            while (x > 0) {
                tmp[t++] = (char)('0' + x % 10);
                x /= 10;
            }
        while (t > 0)
            buf[i++] = tmp[--t];
        buf[i++] = '%';
        buf[i] = 0;
    }
    text(x + pad + 260, y + 42, buf, COL_ACCENT, 0xFFFFFFFFu);

    sens_minus_x = x + pad; sens_minus_y = y + 78;
    sens_minus_w = bwx; sens_minus_h = bwy;
    rrect(sens_minus_x, sens_minus_y, sens_minus_w, sens_minus_h, 3, COL_BTN);
    text(sens_minus_x + 8, sens_minus_y + 1, "-", COL_TEXT, 0xFFFFFFFFu);

    sens_plus_x = x + pad + bwx + 8; sens_plus_y = y + 78;
    sens_plus_w = bwx; sens_plus_h = bwy;
    rrect(sens_plus_x, sens_plus_y, sens_plus_w, sens_plus_h, 3, COL_BTN);
    text(sens_plus_x + 8, sens_plus_y + 1, "+", COL_TEXT, 0xFFFFFFFFu);

    text(x + pad, y + 126, "Стрелки — изменить, Esc/Enter — закрыть", COL_DIM, 0xFFFFFFFFu);

    sens_btn_x = x + w - 90; sens_btn_y = y + 78;
    sens_btn_w = 78; sens_btn_h = bwy;
    rrect(sens_btn_x, sens_btn_y, sens_btn_w, sens_btn_h, 3, COL_BTN);
    text(sens_btn_x + 12, sens_btn_y + 1, "Закрыть", COL_TEXT, 0xFFFFFFFFu);

    sens_px = x; sens_py = y; sens_pw = w; sens_ph = h;
}

static void repaint_all(void)
{
    cursor_erase();
    draw_desktop();
    for (int i = 0; i < MAX_APPS; i++) {
        struct app *a = &apps[i];

        if (a->alive && !a->minimized && i != app_focus)
            draw_app_window(a, 0);
    }
    if (app_focus >= 0 && apps[app_focus].alive && !apps[app_focus].minimized)
        draw_app_window(&apps[app_focus], 1);
    if (settings_open)
        draw_settings_panel();
    if (menu_open)
        draw_menu(menu_hot);
    if (ctx_kind != CTX_NONE)             /* контекстное меню — поверх окон     */
        draw_ctx();
    if (switcher_until && uptime_cs() < switcher_until)
        draw_switcher();                  /* Alt+Tab-оверлей                    */
    if (notice_live)                     /* заметка — поверх ВСЕГО            */
        draw_notice();
    else if (toast_until)
        draw_toast();
    if (ed_dlg_active())                 /* модальный диалог — самый верх     */
        edlg_draw();
    if (ex_dlg_active())                 /* вопрос проводника — тоже поверх   */
        exdlg_draw();
}

static int rect_overlap(int ax, int ay, int aw, int ah,
                        int bx, int by, int bw, int bh)
{
    return ax < bx + bw && ax + aw > bx && ay < by + bh && ay + ah > by;
}

/* Fast repaint for window move/resize: only the old+new area, and only the
 * windows that intersect it. Full repaint_all() is too slow while dragging. */
static void repaint_drag_area(int x0, int y0, int x1, int y1)
{
    int w, h;

    cursor_erase();
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > fbw) x1 = fbw;
    if (y1 > taskbar_y) y1 = taskbar_y;
    if (x1 <= x0 || y1 <= y0)
        return;
    w = x1 - x0;
    h = y1 - y0;

    wall_blit(x0, y0, w, h);

    for (int i = 0; i < MAX_APPS; i++) {
        struct app *a = &apps[i];

        if (!a->alive || a->minimized || i == app_focus)
            continue;
        if (drag_cmd && drag_kind == 1 && i == drag_app)
            continue;
        if (rect_overlap(x0, y0, w, h,
                         a->x - 6, a->y - 6, a->w + 12, a->h + 12))
            draw_app_window(a, 0);
    }
    if (app_focus >= 0 && apps[app_focus].alive &&
        !apps[app_focus].minimized &&
        !(drag_cmd && drag_kind == 1 && app_focus == drag_app)) {
        struct app *a = &apps[app_focus];

        if (rect_overlap(x0, y0, w, h,
                         a->x - 6, a->y - 6, a->w + 12, a->h + 12))
            draw_app_window(a, 1);
    }
}

/* Перерисовать подсветки под курсором: «Пуск», плитки дока и строки
 * меню. Вызов — из mouse_step ДО перестановки курсора: под
 * перерисованной областью обязан оказаться свежий курсор, а не наоборот. */
/* Window move uses a snapshot: while the titlebar is dragged, only the
 * wallpaper and lower windows are repainted, then the captured pixels are
 * blitted at the new position. The full window is redrawn on release. */
static void drag_snapshot_capture(struct app *a)
{
    int w = a->w, h = a->h;

    drag_snap_ready = 0;
    drag_snap_live = 0;
    if (w <= 0 || h <= 0 || w > WALL_MAX_W || h > WALL_MAX_H)
        return;
    for (int j = 0; j < h; j++) {
        if (fbbpp == 32 && a->x >= 0 && a->x + w <= fbw) {
            const void *src = (const void *)(uintptr_t)(lfb + (size_t)(a->y + j) * fbpitch + (size_t)a->x * 4);
            memcpy(&drag_snap_buf[j * WALL_MAX_W], src, (size_t)w * 4);
        } else {
            for (int i = 0; i < w; i++)
                drag_snap_buf[j * WALL_MAX_W + i] = px_get(a->x + i, a->y + j);
        }
    }
    drag_snap_w = w;
    drag_snap_h = h;
    drag_snap_ready = 1;
}

static void drag_snapshot_blit(int x, int y)
{
    if (!drag_snap_ready)
        return;
    for (int j = 0; j < drag_snap_h; j++) {
        int dy = y + j;
        int sx0 = 0, sx1 = drag_snap_w;

        if (dy < 0 || dy >= taskbar_y)
            continue;
        if (x < 0) sx0 = -x;
        if (x + sx1 > fbw) sx1 = fbw - x;
        if (sx1 <= sx0)
            continue;
        if (fbbpp == 32) {
            uint8_t *dst = (uint8_t *)(uintptr_t)(lfb + (size_t)dy * fbpitch + (size_t)(x + sx0) * 4);
            memcpy(dst, &drag_snap_buf[j * WALL_MAX_W + sx0], (size_t)(sx1 - sx0) * 4);
        } else {
            for (int i = sx0; i < sx1; i++)
                px(x + i, dy, drag_snap_buf[j * WALL_MAX_W + i]);
        }
    }
}


static void update_hover(int mx, int my)
{
    int on;

    /* Erase the pointer before any hover redraw. Otherwise the saved pixels
     * under the pointer are restored over the freshly painted control and
     * leave old-colour patches when the mouse moves quickly. */
    cursor_erase();

    if (ed_dlg_active()) {
        edlg_hover(mx, my);
        return;
    }
    if (ex_dlg_active()) {
        exdlg_hover(mx, my);
        return;
    }
    on = mx >= btn_x && mx < btn_x + btn_w &&
         my >= btn_y && my < btn_y + btn_h;

    if (on != btn_hot) {
        btn_hot = on;
        draw_start(on);
    }

    /* Плитка дока под мышью (обход живых слотов тем же порядком, что
     * и в отрисовке, — расхождение числе выглядело бы «прыжком»). */
    {
        int k = 0, hit = -1;

        for (int i = 0; i < MAX_APPS; i++) {
            int x, y, w, h;

            if (!apps[i].alive)
                continue;
            app_dock_rect(k, &x, &y, &w, &h);
            if (mx >= x && mx < x + w && my >= y && my < y + h) {
                hit = i;
                break;
            }
            k++;
        }
        if (hit != dock_hot) {
            dock_hot = hit;
            draw_dock();
        }
    }

    if (ctx_kind != CTX_NONE) {
        int x, y, w, h, idx = -1;

        for (int i = 0; i < ctx_count(); i++) {
            ctx_item_rect(i, &x, &y, &w, &h);
            if (mx >= x && mx < x + w && my >= y && my < y + h) {
                idx = i;
                break;
            }
        }
        if (idx != ctx_hot) {
            ctx_hot = idx;
            draw_ctx();
        }
    }

    if (menu_open) {
        int x, y, w, h, idx = -1;

        for (int i = 0; i < MENU_N; i++) {
            menu_item_rect(i, &x, &y, &w, &h);
            if (MENU[i].kind != ROW_ITEM)
                continue;
            if (mx >= x && mx < x + w && my >= y && my < y + h) {
                idx = i;
                break;
            }
        }
        if (idx != menu_hot) {
            menu_hot = idx;
            draw_menu(idx);
        }
    }
    ed_hover(mx, my);
    ex_hover(mx, my);
}

/* Окно приложения: тень + светлая рамка + заголовок с [–][□][X] +
 * контент (терминальные клетки). active — у кого красный заголовок;
 * неактивный — тот же цвет, залитый к тёмной панели (лерп). */
static void draw_app_window(struct app *a, int active)
{
    uint32_t ttl = active ? COL_WIN_TTL
                          : blend(COL_WIN_TTL, COL_TASKBAR, 140);
    uint32_t line = active ? COL_LINE_HI
                           : blend(ttl, COL_TASKBAR, 120);

    /* Тень вправо-вниз, ДО тела окна: «плашка» окно прикроет её внутреннюю
     * часть, останется классический жёсткий кант, как у Win 9x. */
    shadow_rect(a->x + 5, a->y + 5, a->w, a->h, 96);

    /* Рамка 1px светлым тоном: двойной rrect — внешняя заливка рамочного
     * цвета, поверх — внутренняя скруглённая заливка фона. */
    rrect(a->x, a->y, a->w, a->h, 6, COL_MAGIC);
    rrect(a->x + 1, a->y + 1, a->w - 2, a->h - 2, 5, COL_WIN_BG);

    /* Заголовок: скругление только сверху, снизу — нить-подчёрк. */
    rrect_top(a->x + 1, a->y + 1, a->w - 2, TBH, 5, ttl);
    rect(a->x + 5, a->y + TBH + 1, a->w - 10, 1, line);

    text_clip(win_cx(a) + 4, a->y + 2 + (TBH - CELL_H) / 2,
              a->x + a->w - 3 * TBB - 10, a->title,
              COL_TEXT, 0xFFFFFFFFu);

    /* Кнопки заголовка: рисуем формами, без шрифтовых символов (□ и – в
     * битмапном шрифте нет): X — буквой, □ — рамка 9×9, – — полоска 8×2. */
    for (int k = 0; k < 3; k++) {
        int bx, by, bw, bh;

        tb_btn_rect(a, k, &bx, &by, &bw, &bh);
        rrect(bx, by, bw, bh, 3, COL_BTN);
        if (k == 0) {                        /* X — буквой                   */
            text(bx + 4, by + (bh - CELL_H) / 2, "X",
                 COL_TEXT, 0xFFFFFFFFu);
        } else if (k == 1) {                 /* □ — рамка                    */
            rect(bx + 4, by + 4, 9, 1, COL_TEXT);
            rect(bx + 4, by + 12, 9, 1, COL_TEXT);
            rect(bx + 4, by + 4, 1, 9, COL_TEXT);
            rect(bx + 12, by + 4, 1, 9, COL_TEXT);
        } else {                             /* – — полоска                  */
            rect(bx + 4, by + 7, 8, 2, COL_TEXT);
        }
    }

    /* Контент по типу приложения: терминал рисует клетки, блокнот —
     * свой текстовый буфер, проводник — список каталога. */
    if (a->type == APP_EDIT)
        draw_edit_window(a);
    else if (a->type == APP_EXPLORER)
        draw_explorer_content(a);
    else
        draw_term_content(a);
}

/* --- выделение и Ctrl+C / Ctrl+V (Этап 32) --------------------------------- */

/* Модель — зеркало консоли ядра (§14.9): якорь и конец выделения в
 * АБСОЛЮТНЫХ номерах строк буфера (переживают прокрутку колесом и не
 * плывут при выводе), любой свежий вывод снимает выделение, Ctrl+C с
 * непустым выделением КОПИРУЕТ (снимая его), Ctrl+C без выделения —
 * прерывание, Ctrl+V вставляет байты как будто их набрали руками.
 * Отличие честно: буфер обмена у gui СВОЙ (256 байт) — общий
 * userland-слой с консолью ядра пока не вынесен (как и общий слой
 * чтения строки). */

static int term_sel_valid(const struct app *a)
{
    return a->sel_l0 >= 0;
}

/* Непустое выделение: нулевой размер (клик без drag) выделением НЕ
 * считается — Ctrl+C по нему остаётся прерыванием, как без выделения. */
static int term_sel_nonempty(const struct app *a)
{
    return a->sel_l0 >= 0 &&
           (a->sel_l0 != a->sel_l1 || a->sel_c0 != a->sel_c1);
}

static int term_sel_minl(const struct app *a)
{
    return a->sel_l0 < a->sel_l1 ? a->sel_l0 : a->sel_l1;
}

static int term_sel_maxl(const struct app *a)
{
    return a->sel_l0 < a->sel_l1 ? a->sel_l1 : a->sel_l0;
}

/* Диапазон колонок выделения на строке ln (включительно), линейная
 * модель «якорь → конец»: на краевых строках диапазон до/от колонки
 * якоря, в середине — вся ширина. */
static void term_sel_line_cols(const struct app *a, int ln, int *c0, int *c1)
{
    *c0 = (ln == a->sel_l0) ? a->sel_c0 : 0;
    *c1 = (ln == a->sel_l1) ? a->sel_c1 : T_COLS - 1;
    if (*c0 > *c1) {
        int s = *c0;

        *c0 = *c1;
        *c1 = s;
    }
}

/* Снять выделение (ядро делает то же на каждом putc: строки под
 * выделением меняются — вслепую следить за клетками не стали). */
static void term_sel_reset(struct app *a)
{
    a->sel_l0 = -1;
}

/* --- скроллбар и индикатор нового вывода (Этап 35) ------------------------ */

#define SBAR_W 6

static int term_total(const struct app *a)
{
    return a->curline + 1;
}

static int term_max_top(const struct app *a)
{
    int rows = win_rows(a);

    return a->curline > rows - 1 ? a->curline - (rows - 1) : 0;
}

static int term_top(const struct app *a)
{
    int top = a->curline - a->scroll - (win_rows(a) - 1);

    return top < 0 ? 0 : top;
}

static int term_bar_x(const struct app *a)
{
    return win_cx(a) + win_cols(a) * CELL_W - SBAR_W;
}

static int term_thumb_h(const struct app *a)
{
    int h = win_rows(a) * CELL_H;
    int total = term_total(a);
    int th;

    if (total <= win_rows(a))
        return 0;
    th = h * win_rows(a) / total;
    if (th < 12)
        th = 12;
    if (th > h)
        th = h;
    return th;
}

/* Перетаскивание ползунка: y → видимая верхняя строка → scroll. */
static void term_scroll_to_y(struct app *a, int y)
{
    int h = win_rows(a) * CELL_H;
    int th = term_thumb_h(a);
    int max = term_max_top(a);
    int rel, top;

    if (th <= 0 || h <= th)
        return;
    rel = y - win_cy(a) - th / 2;
    if (rel < 0)
        rel = 0;
    if (rel > h - th)
        rel = h - th;
    top = rel * max / (h - th);
    a->scroll = max - top;
    if (a->scroll < 0)
        a->scroll = 0;
    if (a->scroll > max)
        a->scroll = max;
    if (a->scroll == 0)
        a->new_output = 0;
}

static int term_bar_hit(const struct app *a, int x, int y)
{
    return term_thumb_h(a) > 0 &&
           x >= term_bar_x(a) && x < term_bar_x(a) + SBAR_W &&
           y >= win_cy(a) && y < win_cy(a) + win_rows(a) * CELL_H;
}

/* Кнопка «новый вывод»: 18×14 внизу справа (левее скроллбара). */
static void term_newout_rect(const struct app *a, int *x, int *y, int *w, int *h)
{
    *w = 18;
    *h = 14;
    *x = term_bar_x(a) - *w - 3;
    *y = win_cy(a) + win_rows(a) * CELL_H - *h - 3;
}

static int term_newout_hit(const struct app *a, int x, int y)
{
    int bx, by, bw, bh;

    term_newout_rect(a, &bx, &by, &bw, &bh);
    return a->new_output && a->scroll > 0 &&
           x >= bx && x < bx + bw && y >= by && y < by + bh;
}

static void draw_term_bars(struct app *a)
{
    int h = win_rows(a) * CELL_H;
    int th = term_thumb_h(a);

    if (th <= 0)
        return;

    /* Желоб + ползунок. Рисуем ПОВЕРХ последних 6 px текста: терминал
     * печатает максимум 72 колонки и правый край почти всегда пуст. */
    rect(term_bar_x(a), win_cy(a), SBAR_W, h,
         blend(COL_WIN_BG, COL_TEXT, 26));
    {
        int max = term_max_top(a);
        int top = term_top(a);
        int ty = win_cy(a);

        if (max > 0)
            ty += (h - th) * top / max;
        rrect(term_bar_x(a), ty, SBAR_W, th, 2, COL_DIM);
    }

    if (a->new_output && a->scroll > 0) {
        int x, y, w, bh;

        term_newout_rect(a, &x, &y, &w, &bh);
        rrect(x, y, w, bh, 3, COL_ACCENT);
        for (int i = 0; i < 5; i++)     /* белая стрелка вниз               */
            rect(x + w / 2 - i, y + 3 + i, i * 2 + 1, 1, COL_TEXT);
        rect(x + w / 2 - 1, y + 8, 3, 3, COL_TEXT);
    }
}

/* Перерисовать контентную область терминала: строк/колонок — сколько
 * влезает в геометрию окна. Буфер уже окна (окно шире) — фоном; буфер
 * уже колонок (окно уже) — рисуем только левые T_COLS клеток. Разворот
 * окна по ширине сверх буфера оставляет фон справа — честность
 * шапки файла. Строки выделения рисуются инверсией той же пары цветов,
 * что основа (тёмный глиф на светлом — классика, как у ядра). */
static void draw_term_content(struct app *a)
{
    int cols = win_cols(a), rows = win_rows(a);
    int bottom = a->curline - a->scroll;
    int top = bottom - (rows - 1);

    if (top < 0)
        top = 0;
    /* Этап 35: см. draw_edit_content — спасаем кадр от «гостя» старого
     * фона под курсором (особенно заметно при перетаскивании ползунка). */
    cursor_erase();
    rect(win_cx(a), win_cy(a), cols * CELL_W, rows * CELL_H, COL_WIN_BG);
    for (int r = 0; r < rows; r++) {
        int ln = top + r;
        const uint32_t *cells;
        int s0 = 0, s1 = -1;

        if (ln > bottom)
            break;
        cells = app_line(a, ln);
        if (term_sel_valid(a) &&
            ln >= term_sel_minl(a) && ln <= term_sel_maxl(a)) {
            term_sel_line_cols(a, ln, &s0, &s1);
            if (s1 >= cols)
                s1 = cols - 1;           /* выделение шире окна — обрезка      */
        }
        for (int c = 0; c < cols && c < T_COLS && cells[c]; c++) {
            int sel = c >= s0 && c <= s1;

            glyph(win_cx(a) + c * CELL_W, win_cy(a) + r * CELL_H,
                  cells[c],
                  sel ? COL_WIN_BG : COL_TEXT,
                  sel ? COL_TEXT  : COL_WIN_BG);
        }
        /* Этап 33: курсор-подчёркивание — как в консоли ядра: 8×2 px на
         * дне клетки, куда напечатается следующий символ (curline/curcol).
         * Рисуем ПОСЛЕ глифов: клетка с символом красится фоном целиком
         * и затёрла бы линию. Не мигает (доктрина ядра, vga.c). Прячется
         * сам собой: мёртвое окно, строка курсора выше видимой полосы
         * (прокрутка — цикл прервался раньше), колонка за шириной окна. */
        if (a->alive && ln == a->curline && a->curcol < cols)
            rect(win_cx(a) + a->curcol * CELL_W,
                 win_cy(a) + r * CELL_H + CELL_H - 2, CELL_W, 2, COL_TEXT);
    }
    draw_term_bars(a);
}

/* --- состояние сеанса ------------------------------------------------------ */

static int  mouse_fd = -1;               /* /dev/mouse                         */

/* Фон экрана логина: тот же градиент «неба» и тот же кот, что и на столе —
 * вход в систему и рабочий стол читаются как одно место, меняется лишь
 * карточка посередине (на десктопе к ней добавится панель задач). */

static int log_x, log_y, log_w, log_h;
static int login_scale = 1;

#define FLD_W        (184 * login_scale)
#define FLD_H        ((CELL_H + 6) * login_scale)
#define FLD_X        ((fbw - FLD_W) / 2)
#define LOGIN_TITLE_Y (fbh / 4)
#define LOGIN_FIELD_Y (fbh / 2 - FLD_H / 2)
#define LOGIN_TEXT_Y  (LOGIN_FIELD_Y + 3 * login_scale)



/* Draw the generated RedCat logo at the bottom center of the screen. */
static uint32_t logo_sample(int sx, int sy)
{
    unsigned k = redcat_logo_idx[(size_t)sy * REDCAT_LOGO_W + sx];
    const unsigned char *p = redcat_logo_pal + k * 3;

    return RGB(p[0], p[1], p[2]);
}

static uint32_t logo_scaled_pixel(int dx, int dy, int tw, int th)
{
    int fy = ((dy * 2 + 1) * REDCAT_LOGO_H * 256) / (2 * th) - 128;
    int sy0, wy, sy1;
    int fx = ((dx * 2 + 1) * REDCAT_LOGO_W * 256) / (2 * tw) - 128;
    int sx0, wx, sx1;
    uint32_t c00, c10, c01, c11;
    int r, g, b;

    if (fy < 0) fy = 0;
    sy0 = fy >> 8;
    wy = fy & 255;
    sy1 = sy0 + 1 < REDCAT_LOGO_H ? sy0 + 1 : sy0;
    if (fx < 0) fx = 0;
    sx0 = fx >> 8;
    wx = fx & 255;
    sx1 = sx0 + 1 < REDCAT_LOGO_W ? sx0 + 1 : sx0;

    c00 = logo_sample(sx0, sy0);
    c10 = logo_sample(sx1, sy0);
    c01 = logo_sample(sx0, sy1);
    c11 = logo_sample(sx1, sy1);
    r = ((((c00 >> 16) & 255) * (256 - wx) + ((c10 >> 16) & 255) * wx) * (256 - wy) +
         (((c01 >> 16) & 255) * (256 - wx) + ((c11 >> 16) & 255) * wx) * wy) >> 16;
    g = ((((c00 >> 8) & 255) * (256 - wx) + ((c10 >> 8) & 255) * wx) * (256 - wy) +
         (((c01 >> 8) & 255) * (256 - wx) + ((c11 >> 8) & 255) * wx) * wy) >> 16;
    b = (((c00 & 255) * (256 - wx) + (c10 & 255) * wx) * (256 - wy) +
         ((c01 & 255) * (256 - wx) + (c11 & 255) * wx) * wy) >> 16;
    return RGB(r, g, b);
}

static uint32_t logo_scaled_smooth(int dx, int dy, int tw, int th)
{
    int x1 = dx + 1 < tw ? dx + 1 : dx;
    int y1 = dy + 1 < th ? dy + 1 : dy;
    uint32_t a = logo_scaled_pixel(dx, dy, tw, th);
    uint32_t b = logo_scaled_pixel(x1, dy, tw, th);
    uint32_t c = logo_scaled_pixel(dx, y1, tw, th);
    uint32_t d = logo_scaled_pixel(x1, y1, tw, th);
    int r = (((a >> 16) & 255) + ((b >> 16) & 255) + ((c >> 16) & 255) + ((d >> 16) & 255)) / 4;
    int g = (((a >> 8) & 255) + ((b >> 8) & 255) + ((c >> 8) & 255) + ((d >> 8) & 255)) / 4;
    int bl = ((a & 255) + (b & 255) + (c & 255) + (d & 255)) / 4;
    return RGB(r, g, bl);
}

static void draw_logo_bottom(int target_h)
{
    int tw, th, x0, y0;

    if (target_h < 64)
        target_h = 64;
    if (target_h > 512)
        target_h = 512;
    tw = target_h;
    th = target_h;
    x0 = (fbw - tw) / 2;
    y0 = fbh - th - 14;
    if (y0 < 0)
        y0 = 0;

    for (int dy = 0; dy < th; dy++)
        for (int dx = 0; dx < tw; dx++)
            px(x0 + dx, y0 + dy, logo_scaled_pixel(dx, dy, tw, th));
}

/* Large, dim RedCat watermark behind the login UI. */
static int wm_x, wm_y, wm_size;
static int em_x, em_y, em_size;

static uint32_t emblem_pixel(int dx, int dy, int size)
{
    uint32_t c = logo_scaled_smooth(dx, dy, size, size);
    int r = (int)((c >> 16) & 255);
    int g = (int)((c >> 8) & 255);
    int b = (int)(c & 255);
    int lum = r > g ? r : g;
    int a;

    if (b > lum)
        lum = b;
    if (lum < 4)
        return RGB(0, 0, 0);
    a = lum * 60 / 255;
    if (a > 60)
        a = 60;
    return blend(c, RGB(0, 0, 0), 255 - a);
}

static uint32_t bg_pixel(int x, int y)
{
    if (em_size > 0 && x >= em_x && x < em_x + em_size &&
        y >= em_y && y < em_y + em_size)
        return emblem_pixel(x - em_x, y - em_y, em_size);
    return RGB(0, 0, 0);
}

static void draw_watermark(void)
{
    if (wm_size <= 0)
        return;
    for (int dy = 0; dy < wm_size; dy++)
        for (int dx = 0; dx < wm_size; dx++)
            px(wm_x + dx, wm_y + dy,
               blend(logo_scaled_pixel(dx, dy, wm_size, wm_size),
                     RGB(0, 0, 0), 205));
}

/* --- animated starfield ------------------------------------------------- */
#define STAR_COUNT 190
static int star_x[STAR_COUNT], star_y[STAR_COUNT];
static int star_speed[STAR_COUNT], star_phase[STAR_COUNT], star_size[STAR_COUNT];
static uint32_t star_seed = 0x9E3779B9u;

static int star_rand(void)
{
    star_seed = star_seed * 1664525u + 1013904223u;
    return (int)((star_seed >> 16) & 0x7FFF);
}

static int star_in_ui(int x, int y)
{
    int sc = login_scale;

    if (x >= log_x - 8 * sc && x < log_x + log_w + 8 * sc &&
        y >= LOGIN_TITLE_Y - 8 * sc && y < LOGIN_TITLE_Y + CELL_H * sc + 8 * sc)
        return 1;
    if (x >= FLD_X - 10 * sc && x < FLD_X + FLD_W + 10 * sc &&
        y >= LOGIN_FIELD_Y - 10 * sc && y < LOGIN_FIELD_Y + FLD_H + 10 * sc)
        return 1;
    return 0;
}

static uint32_t star_color(int i)
{
    uint32_t t = uptime_cs() / 2;
    int ph = (int)((t + (uint32_t)star_phase[i]) & 255u);
    int tw = ph < 128 ? ph : 255 - ph;
    int b = 80 + tw + (star_size[i] > 1 ? 30 : 0);

    if (b > 235)
        b = 235;
    return RGB(b, b * 3 / 4, b * 3 / 4);
}

static void star_erase(int i)
{
    int sz = star_size[i];

    for (int y = 0; y < sz; y++)
        for (int x = 0; x < sz; x++)
            px(star_x[i] + x, star_y[i] + y,
               bg_pixel(star_x[i] + x, star_y[i] + y));
}

static void star_draw(int i)
{
    uint32_t c = star_color(i);
    int sz = star_size[i];

    for (int y = 0; y < sz; y++)
        for (int x = 0; x < sz; x++)
            px(star_x[i] + x, star_y[i] + y, c);
}

static void stars_init(void)
{
    star_seed = 0x9E3779B9u;
    for (int i = 0; i < STAR_COUNT; i++) {
        star_x[i] = star_rand() % fbw;
        star_y[i] = star_rand() % fbh;
        star_speed[i] = 1 + star_rand() % 3;
        star_phase[i] = star_rand() & 255;
        star_size[i] = (star_rand() % 11 == 0) ? 2 : 1;
    }
}

static void stars_draw_all(void)
{
    for (int i = 0; i < STAR_COUNT; i++)
        if (!star_in_ui(star_x[i], star_y[i]))
            star_draw(i);
}

static void stars_step(void)
{
    for (int i = 0; i < STAR_COUNT; i++) {
        int ox = star_x[i], oy = star_y[i];

        if (!star_in_ui(ox, oy))
            star_erase(i);
        star_y[i] += star_speed[i];
        if (star_y[i] >= fbh) {
            star_y[i] = 0;
            star_x[i] = star_rand() % fbw;
            star_phase[i] = star_rand() & 255;
        }
        if (!star_in_ui(star_x[i], star_y[i]))
            star_draw(i);
    }
}




static void draw_login_emblem(void)
{
    if (em_size <= 0)
        return;
    for (int dy = 0; dy < em_size; dy++)
        for (int dx = 0; dx < em_size; dx++) {
            uint32_t c = logo_scaled_smooth(dx, dy, em_size, em_size);
            int r = (int)((c >> 16) & 255);
            int g = (int)((c >> 8) & 255);
            int b = (int)(c & 255);
            int lum = r > g ? r : g;
            int a;

            if (b > lum)
                lum = b;
            if (lum < 4)
                continue;
            a = lum * 60 / 255;
            if (a > 60)
                a = 60;
            px(em_x + dx, em_y + dy,
               blend(c, px_get(em_x + dx, em_y + dy), 255 - a));
        }
}

static void draw_login_bg(void)
{
    rect(0, 0, fbw, fbh, 0x000000u);
    stars_draw_all();
    draw_login_emblem();
}

/* Окно логина: логотип + два поля (login/pass) + подсказка. */

static void layout_login(void)
{
    int logo_h, logo_top;

    login_scale = (fbh + 359) / 480;
    if (login_scale < 1)
        login_scale = 1;
    if (login_scale > 2)
        login_scale = 2;

    log_w = 360 * login_scale;
    log_h = 170 * login_scale;
    log_x = (fbw - log_w) / 2;

    logo_h = 160 * login_scale;
    logo_top = fbh - logo_h - 14;
    log_y = (logo_top - log_h) / 2;
    if (log_y < 24 * login_scale)
        log_y = 24 * login_scale;
    if (log_y + log_h > logo_top - 16)
        log_y = logo_top - log_h - 16;
    if (log_y < 0)
        log_y = 0;

    wm_size = 0;
    wm_x = 0;
    wm_y = 0;

    em_size = 200 * login_scale;
    em_x = (fbw - em_size) / 2;
    em_y = LOGIN_FIELD_Y + FLD_H / 2 - em_size / 2 + 20 * login_scale;
    if (em_y < 0)
        em_y = 0;
}

/* Геометрия полей логина: один и тот же rect проживают и полный
 * draw_login, и быстрая redraw_field (набор одного символа) — расхождение
 * пусть в 1 пиксель оставит на поле «шрам» от старого текста. */

/* Белая «карточка»-поле: скруглённая заливка + кольцо фокуса вокруг.
 * Активное поле кольцуется фирменным красным; неактивное — почти
 * сливается с тёмной панелью (лерп в сторону текста на 56/255). */
static void dot_scaled(int cx, int cy, int r, uint32_t c);

static void draw_field_logo(void)
{
    int sc = login_scale;
    int ls = 18 * sc;
    int lx = FLD_X + FLD_W - ls - 4 * sc;
    int ly = LOGIN_FIELD_Y + (FLD_H - ls) / 2;
    uint32_t bg = RGB(14, 14, 20);

    for (int dy = 0; dy < ls; dy++)
        for (int dx = 0; dx < ls; dx++)
            px(lx + dx, ly + dy,
               blend(logo_scaled_pixel(dx, dy, ls, ls), bg, 130));
}

static void field_box(int x, int y, int w, int h, int focus)
{
    int sc = login_scale;

    rrect(x - 2 * sc, y - 2 * sc, w + 4 * sc, h + 4 * sc, 6 * sc,
          focus ? blend(COL_ACCENT, RGB(0, 0, 0), 40)
                : blend(COL_PANEL, COL_TEXT, 56));
    rrect(x, y, w, h, 4 * sc, RGB(14, 14, 20));
}

/* Окно логина: тёмная карточка с красной шапкой, белые поля с кольцами. */
static void draw_login(const char *user, const char *pass,
                       int focus_pass)
{
    int sc = login_scale;
    char title[64];
    int n = 0;
    const char *pre = "Добро пожаловать, ";

    (void)focus_pass;

    while (*pre && n < (int)sizeof(title) - 1)
        title[n++] = *pre++;
    while (user && *user && n < (int)sizeof(title) - 1)
        title[n++] = *user++;
    if (n < (int)sizeof(title) - 1)
        title[n++] = '!';
    title[n] = 0;

    text_center_scaled(log_x, LOGIN_TITLE_Y, log_w, title,
                       COL_TEXT, 0xFFFFFFFFu, sc);

    field_box(FLD_X, LOGIN_FIELD_Y, FLD_W, FLD_H, 1);
    {
        int i = 0;

        for (const char *p = pass; *p; p++, i++)
            dot_scaled(FLD_X + i * CELL_W * sc + CELL_W * sc / 2,
                       LOGIN_TEXT_Y + CELL_H * sc / 2,
                       2 * sc, COL_TEXT);
        if (!*pass)
            rect(FLD_X + 4 * sc, LOGIN_TEXT_Y, 2 * sc, CELL_H * sc, COL_ACCENT);
    }
}

/* --- ▼ и список пользователей у поля «Логин» (Этап 31) --------------------- */

/* Пользователь просил: у поля логина — стрелочка, по клику выпадает
 * список учётных записей из /etc/passwd, пункт выбирается мышью; набрать
 * имя руками по-прежнему можно (клик мышью лишь ставит фокус в поле).
 * Список читается СВЕЖИМ при каждом открытии (pw_enum): учётка, созданная
 * userscontrol в этом же сеансе, появилась бы без перезапуска gui. */

#define UDROP_MAX 8                      /* пунктов в списке не более           */
#define DROP_IH   (CELL_H + 8)           /* высота пункта: 24 px               */

static char udrop_names[UDROP_MAX][PW_NAME_MAX];
static int  udrop_count;                 /* сколько разобрали                  */
static int  udrop_open;                  /* список показан                     */
static int  udrop_hot;                   /* пункт под мышью или -1             */

/* Кнопка ▼: 18×22 справа от поля логина, лицо как у карточек меню
 * (rrect COL_BTN), треугольник — формами: глифа ▼ в шрифте 8×16 нет. */
static void draw_udrop_btn(void)
{
    int bx = FLD_X + FLD_W + 4, by = log_y + 30;

    rrect(bx, by, 18, FLD_H, 4, COL_BTN);
    rect(bx + 4, by + 9,  11, 2, COL_TEXT);
    rect(bx + 6, by + 11,  7, 2, COL_TEXT);
    rect(bx + 8, by + 13,  3, 2, COL_TEXT);
}

/* Геометрия раскрытого списка: под полем логина, ширина = поле. Пункт —
 * карточка 176×24 с зазором 2; список может закрывать поле пароля и
 * подсказку — обычное поведение всплывающего меню. */
static int drop_y(void)
{
    return log_y + 30 + FLD_H + 4;
}

static int drop_h(void)
{
    return udrop_count * (DROP_IH + 2) + 8;
}

/* Номер пункта под мышью или -1. */
static int drop_hit(int mx, int my)
{
    int dy = drop_y();

    if (mx < FLD_X || mx >= FLD_X + FLD_W || my < dy + 4)
        return -1;
    int k = (my - dy - 4) / (DROP_IH + 2);
    int oy = dy + 4 + k * (DROP_IH + 2);
    if (k >= udrop_count || my >= oy + DROP_IH)
        return -1;
    return k;
}

static void draw_udrop(void)
{
    int dx = FLD_X, dy = drop_y(), w = FLD_W;

    shadow_rect(dx + 4, dy + 4, w, drop_h(), 92);
    rrect(dx, dy, w, drop_h(), 6, COL_PANEL);
    for (int k = 0; k < udrop_count; k++) {
        int ix = dx + 4, iy = dy + 4 + k * (DROP_IH + 2);

        rrect(ix, iy, w - 8, DROP_IH, 4,
              k == udrop_hot ? COL_PANEL_HOT : COL_BTN);
        text(ix + 6, iy + 4, udrop_names[k], COL_TEXT, 0xFFFFFFFFu);
    }
}

/* Свежие имена из /etc/passwd (по порядку записей, root первым). */
static void udrop_load(void)
{
    udrop_count = 0;
    udrop_hot   = -1;
    for (int n = 0; udrop_count < UDROP_MAX; n++) {
        struct pw_entry e;

        if (pw_enum(n, &e) != 0)
            break;
        strcpy(udrop_names[udrop_count++], e.name);
    }
    if (udrop_count == 0)                /* passwd нет/вреден — root fallback  */
        strcpy(udrop_names[udrop_count++], "root");
}

/* Кадр логина целиком: карточка + кнопка ▼ + список, если открыт.
 * Всякий, кто менял состояние карточки (мышь), рисует через него —
 * и сразу ставит курсор поверх нового фона. */
static void draw_login_screen(const char *user, const char *pass,
                              int focus_pass)
{
    (void)focus_pass;
    draw_login(user, pass, 1);
}

/* Клик мышью на карточке логина. 0 — перекрашивать нужно только курсор,
 * 1 — кадр изменился (сообщение возвращает draw_login_screen). */
static int login_click(int mx, int my, char *user, int *focus_pass)
{
    (void)user;
    if (mx >= FLD_X && mx < FLD_X + FLD_W &&
        my >= LOGIN_FIELD_Y && my < LOGIN_FIELD_Y + FLD_H) {
        *focus_pass = 1;
        return 1;
    }
    return 0;
}

/* Проверить логин. Возвращает 1 = успех. Для root в свежем образе пароль
 * пустой: записи в /etc/shadow НЕТ — pw_shadow вернет отказ, и это не
 * ошибка, а «пароль не задан» (pw_check принимает пустую строку). Поток
 * повторяет /bin/login: getpwnam → shadow (или пустое поле) → pw_check;
 * проверено вместе с ним и в login-test (двойным входом). */
static int do_login_check(const char *user, const char *pass)
{
    struct pw_entry e;
    char rec[128];

    if (pw_getpwnam(user, &e) != 0)
        return 0;
    if (pw_shadow(e.name, rec, sizeof(rec)) != 0)
        rec[0] = '\0';                   /* нет записи = пароль не задан     */
    if (!pw_check(rec, pass))
        return 0;
    /* Имя вошедшего — строке 0 меню; честный кламп под размер буфера. */
    {
        size_t l = strlen(e.name);

        if (l >= sizeof(g_user))
            l = sizeof(g_user) - 1;
        memcpy(g_user, e.name, l);
        g_user[l] = 0;
    }
    /* Привилегии — как login.c: gid ДО uid (иначе назад уже не вернуться).
     * Если мы не root в чужом сеансе — остаёмся собой, шелл унаследует
     * наш uid (честная модель SIMPLIFIED, см. шапку файла). */
    if (setgid(e.gid) < 0 || setuid(e.uid) < 0)
        printf("gui: cannot set uid/gid\n");
    return 1;
}

/* --- приложения и терминал (окно поверх /bin/sh) --------------------------- */

#define SHELL "\\bin\\sh"                  /* как в init.c (Windows-путь)       */

/* Этап 37: мост «команда ed → нативный Блокнот». На диске это два
 * крошечных файла в /root: .gui-live — «GUI жив», .gui-edit — заявка.
 * На read-only live-CD файлы создать нельзя, поэтому ed дополнительно
 * умеет SYS_GUIEDIT (kernel-backed одна строка), а GUI опрашивает оба
 * источника. Это не API и не сокеты — SIMPLIFIED-очередь под одну ed. */
#define GUI_LIVE_FILE "/root/.gui-live"
#define GUI_EDIT_FILE "/root/.gui-edit"

/* Самое свежее живое и НЕсвёрнутое окно — фокус. Свёрнутые не получают
 * клавиш: они «в доке», как в настоящих настольных системах. */
static void pick_focus(void)
{
    app_focus = -1;
    for (int i = MAX_APPS - 1; i >= 0; i--)
        if (apps[i].alive && !apps[i].minimized) {
            app_focus = i;
            break;
        }
}

/* Alt+Tab: следующее живое окно по порядку слотов. Свёрнутое поднимаем
 * (Windows тоже показывает свёрнутые в переключателе). Оверлей держится
 * 2.5 с — повторные нажатия листают дальше. */
static void alt_tab(void)
{
    int order[MAX_APPS], n = 0, cur = -1, next;

    for (int i = 0; i < MAX_APPS; i++) {
        if (!apps[i].alive)
            continue;
        if (i == app_focus)
            cur = n;
        order[n++] = i;
    }
    if (n == 0) {
        printf("gui: alt-tab: no windows\n");
        flush();
        return;
    }
    next = cur < 0 ? 0 : (cur + 1) % n;
    app_focus = order[next];
    apps[app_focus].minimized = 0;
    switcher_until = uptime_cs() + 250u;  /* оверлей на 2.5 с (без key-up от
                                          * TTY удержание Alt не определить) */
    printf("gui: alt-tab: focus %d\n", app_focus);
    flush();
}

/* Питание из меню: fork + execve бинаря. Права решает ЯДРО (sys_reboot,
 * uid == 0) — gui лишь честно сообщает, что просил и что вышло. Успешный
 * execve в reboot/poweroff/system machine уводит машину — waitpid никогда
 * не вернётся; иначе (нет файла, EPERM у не-root) возвращаемся сразу:
 * return 1 — вызывающий показывает заметку, отказ НЕ прячем в serial. */
static int power_exec(const char *path, const char *name)
{
    printf("gui: menu -> %s\n", name);
    flush();

    int pid = fork();
    if (pid == 0) {
        char *argv[] = { (char *)name, NULL };

        execve(path, argv);
        exit(127);                       /* execve не удался                  */
    }
    int st = 0;

    waitpid(pid, &st, 0);
    if (st != 0) {
        printf("gui: %s failed (%d)\n", name, st);
        flush();
        notice_name = name;
        notice_live = 1;
        return 1;
    }
    return 0;
}

/* Разворот/возврат окна: save текущего прямоугольника → новый на весь
 * стол (выше панели задач). Кнопка □ работает обеими сторонами. */
static void app_toggle_max(int i)
{
    struct app *a = &apps[i];

    if (a->maximized) {
        a->x = a->rx;  a->y = a->ry;
        a->w = a->rw;  a->h = a->rh;
        a->maximized = 0;
    } else {
        a->rx = a->x;  a->ry = a->y;
        a->rw = a->w;  a->rh = a->h;
        a->x = 1;      a->y = 1;
        a->w = fbw - 2;  a->h = taskbar_y - 1;
        a->maximized = 1;
    }
    a->snap = 0;
    printf("gui: window %d: %s\n", i, a->maximized ? "maximized" : "restored");
    flush();
}

/* Применить зону Aero Snap к окну. restore-прямоугольник хранится в
 * rx..rh: у половины — ДОпримагниченная геометрия, у развёрнутого —
 * та, что была до разворота. Повторный snap не перезаписывает restore
 * (иначе «оттащил — вернулось» теряло бы исходный размер). */
static void app_snap(int i, int zone)
{
    struct app *a = &apps[i];

    if (zone == SNAP_TOP) {
        if (!a->maximized) {
            a->rx = a->x;  a->ry = a->y;
            a->rw = a->w;  a->rh = a->h;
            a->x = 1;  a->y = 1;
            a->w = fbw - 2;  a->h = taskbar_y - 1;
            a->maximized = 1;
        }
        a->snap = 0;
        printf("gui: window %d: snapped top\n", i);
        flush();
        return;
    }

    if (!a->snap && !a->maximized) {
        a->rx = a->x;  a->ry = a->y;
        a->rw = a->w;  a->rh = a->h;
    }
    a->maximized = 0;
    a->snap = zone;
    a->y = 1;
    a->h = taskbar_y - 1;
    if (zone == SNAP_LEFT) {
        a->x = 0;
        a->w = fbw / 2;
    } else {
        a->x = fbw / 2;
        a->w = fbw - fbw / 2;
    }
    printf("gui: window %d: snapped %s\n", i,
           zone == SNAP_LEFT ? "left" : "right");
    flush();
}

/* Начали тащить примагниченное окно — вернуть ему прежний размер и
 * поставить под курсор (как Windows): иначе окно «прилипло» бы к краю
 * и жест переноса не имел бы смысла. */
static void unsnap_for_drag(int i, int mx, int my)
{
    struct app *a = &apps[i];
    int w, h, nx, ny;

    if (!a->maximized && !a->snap)
        return;
    w = a->rw > 0 ? a->rw : a->w;
    h = a->rh > 0 ? a->rh : a->h;
    nx = mx - w / 2;
    ny = my - TBH / 2;
    if (nx < -(w - 24)) nx = -(w - 24);
    if (nx > fbw - 24)  nx = fbw - 24;
    if (ny < 0) ny = 0;
    if (ny > taskbar_y - 1 - h) ny = taskbar_y - 1 - h;
    if (ny < 0) ny = 0;
    a->x = nx;  a->y = ny;
    a->w = w;   a->h = h;
    a->maximized = 0;
    a->snap = 0;
    printf("gui: window %d: unsnapped\n", i);
    flush();
}

/* Открыть приложение в свободном слоте. Терминал: pipes → fork → dup2 →
 * execve /bin/sh. РЕБЁНОК обязать закрыть ALL чужие пайпы и мышь: иначе
 * соседний sh держал бы чужой write-конец (EOF при закрытии окна не
 * сработал бы — чужой дескриптор держит пайп открытым).
 *
 * Этап 38: сюда же пришёл режим `sh -s <файл>` — Проводник открывает
 * .sh не «набором команды в терминале», а argv-массивом. Строка шелла
 * ограничена LINE_MAX=128, а путь к файлу может быть длиннее, поэтому
 * source-команду не печатаем, а честно передаём аргументом execve. */
static int app_slot(void)
{
    for (int i = 0; i < MAX_APPS; i++)
        if (!apps[i].alive)
            return i;
    printf("gui: too many windows\n");
    flush();
    return -1;
}

static int app_spawn_term(const char *script)
{
    int slot = app_slot();
    int pin[2], pout[2], pid;
    char *argv[4];
    struct app *a;

    if (slot < 0)
        return -1;
    a = &apps[slot];
    argv[0] = SHELL;
    argv[1] = NULL;
    argv[2] = NULL;
    argv[3] = NULL;
    if (script) {
        argv[1] = "-s";
        argv[2] = (char *)script;
    }

    if (pipe(pin) < 0 || pipe(pout) < 0) {
        printf("gui: pipe failed\n");
        flush();
        return -1;
    }
    pid = fork();
    if (pid < 0) {
        printf("gui: fork failed\n");
        flush();
        close(pin[0]); close(pin[1]);
        close(pout[0]); close(pout[1]);
        return -1;
    }
    if (pid == 0) {                      /* ребёнок: вся работа — в пайпах    */
        if (mouse_fd >= 0) close(mouse_fd);   /* sh не нужна мышь            */
        for (int j = 0; j < MAX_APPS; j++) {  /* и ЧУЖИЕ пайпы окон          */
            if (apps[j].alive) {
                if (apps[j].in_fd  >= 0) close(apps[j].in_fd);
                if (apps[j].out_fd >= 0) close(apps[j].out_fd);
            }
        }
        close(pin[1]);
        close(pout[0]);
        if (dup2(pin[0], 0) < 0) exit(127);   /* stdin = пайп               */
        close(pin[0]);
        if (dup2(pout[1], 1) < 0) exit(127);  /* stdout = пайп              */
        dup2(1, 2);                           /* stderr = stdout            */
        close(pout[1]);
        execve(SHELL, argv);
        fprintf(2, "gui: %s not found\n", SHELL);
        exit(127);
    }
    close(pin[0]);
    close(pout[1]);
    a->in_fd  = pin[1];
    a->out_fd = pout[0];
    a->pid    = pid;
    strcpy(a->title, "Терминал");
    if (script) {
        const char *base = script;
        const char *p;
        char *d;

        for (p = script; *p; p++)
            if (*p == '/' || *p == '\\')
                base = p + 1;
        d = ed_stpcpy(a->title, "Терминал - ");
        for (int k = 0; base[k] && k < 40; k++)
            *d++ = base[k];
        *d = 0;
    }
    /* Размер и центр — прежние (580×376 чтобы тестовые якоря не поплыли). */
    a->w = T_COLS * CELL_W + 4;          /* +2×рамка                          */
    a->h = T_ROWS * CELL_H + 24;         /* +заголовок 20 +2×рамка            */
    a->x = (fbw - a->w) / 2;
    a->y = (fbh - a->h) / 2;
    a->rx = a->ry = a->rw = a->rh = 0;
    a->maximized = 0;
    a->minimized = 0;
    a->snap = 0;
    a->type      = APP_TERM;
    a->alive     = 1;
    app_reset(a);
    app_focus = slot;
    if (script)
        printf("gui: script terminal started (pid %d): %s\n", a->pid, script);
    else
        printf("gui: terminal started (pid %d)\n", a->pid);
    flush();
    return slot;
}

static int app_spawn(int type)
{
    int slot;
    struct app *a;

    if (type == APP_TERM)
        return app_spawn_term(NULL);

    slot = app_slot();
    if (slot < 0)
        return -1;
    a = &apps[slot];

    if (type == APP_EDIT) {
        /* Блокнот — нативное окно без процесса и пайпов. Этап 36:
         * запускается пустым «Безымянным», как Notepad в Windows; файл
         * открывается через Файл → Открыть (Ctrl+O). */
        a->pid = -1;
        a->in_fd = -1;
        a->out_fd = -1;
        a->ed_len = 0;
        a->ed_cur = 0;
        a->ed_anchor = -1;
        a->ed_top = 0;
        a->ed_left = 0;
        a->ed_wrap = 1;
        a->ed_dirty = 0;
        a->ed_menu = -1;
        a->ed_menuhot = -1;
        a->ed_file[0] = 0;
        a->ed_undo_ok = 0;
        a->ed_undo_len = 0;
        a->ed_undo_cur = 0;
        a->ed_typing = 0;
        a->ed_caret_on = 1;
        ed_set_title(a);
        a->w = T_COLS * CELL_W + 4;
        a->h = T_ROWS * CELL_H + 24;
        a->x = (fbw - a->w) / 2;
        a->y = (fbh - a->h) / 2;
        a->rx = a->ry = a->rw = a->rh = 0;
        a->maximized = 0;
        a->minimized = 0;
        a->snap = 0;
        a->type = APP_EDIT;
        a->alive = 1;
        app_reset(a);
        printf("gui: editor started (untitled)\n");
    } else if (type == APP_EXPLORER) {
        /* Проводник — нативное окно, стартует в домашнем каталоге
         * вошедшего. Пиксельная геометрия 600×400: в 640×480 стол
         * получает поля по 20 px, а списку хватает 16 строк. */
        a->pid = -1;
        a->in_fd = -1;
        a->out_fd = -1;
        a->ex_count = 0;
        a->ex_sel = 0;
        a->ex_scroll = 0;
        a->ex_hot_btn = -1;
        a->ex_hot_row = -1;
        a->ex_hist_n = 0;
        a->ex_choose = 0;
        a->ex_choose_path[0] = 0;
        ex_home_path(a->ex_dir, sizeof(a->ex_dir));
        if (!ex_refresh(a)) {
            strcpy(a->ex_dir, "/");
            ex_refresh(a);
        }
        a->w = 600;
        a->h = 400;
        if (a->w > fbw - 8)  a->w = fbw - 8;
        if (a->h > taskbar_y - 8) a->h = taskbar_y - 8;
        a->x = (fbw - a->w) / 2;
        a->y = (fbh - a->h) / 2;
        if (a->y + a->h > taskbar_y - 3)
            a->y = taskbar_y - 3 - a->h;
        if (a->y < 0)
            a->y = 0;
        a->rx = a->ry = a->rw = a->rh = 0;
        a->maximized = 0;
        a->minimized = 0;
        a->snap = 0;
        a->type = APP_EXPLORER;
        a->alive = 1;
        app_reset(a);
        printf("gui: explorer started in %s\n", a->ex_dir);
    } else {
        return -1;                       /* будущие типы — по мере появления  */
    }

    app_focus = slot;
    flush();
    return slot;
}

static int app_spawn_script(const char *path)
{
    return app_spawn_term(path);
}


/* Открыть Блокнот по просьбе команды ed (Этап 37). Окно создаётся
 * штатным app_spawn(APP_EDIT), затем в него загружается файл — ровно
 * тот же ed_load, что и у Файл → Открыть. Пустой путь = «Безымянный». */
static int app_spawn_editor(const char *path)
{
    int slot = app_spawn(APP_EDIT);

    if (slot < 0)
        return -1;
    if (path && *path && !ed_load(&apps[slot], path)) {
        /* Окно уже есть: пусть останется пустым, а причина — в тосте. */
        printf("gui: editor: request failed for %s\n", path);
        flush();
    }
    return slot;
}

/* Проверить очередь /root/.gui-edit. ed пишет туда одну строку-путь и
 * выходит; GUI забирает её на ближайшем тике poll (≤250 мс). */
static void gui_check_editor_request(void)
{
    char path[256];
    int fd, n;
    int i;

    fd = open(GUI_EDIT_FILE, O_RDONLY, 0);
    if (fd < 0)
        return;
    n = read(fd, path, sizeof(path) - 1);
    close(fd);
    unlink(GUI_EDIT_FILE);
    if (n < 0)
        n = 0;
    path[n] = 0;
    while (n > 0 && (path[n - 1] == '\n' || path[n - 1] == '\r'))
        path[--n] = 0;
    for (i = 0; i < n; i++)
        if (path[i] == '\n' || path[i] == '\r')
            path[i] = 0;
    printf("gui: editor requested: %s\n", path[0] ? path : "(untitled)");
    flush();
    if (app_spawn_editor(path) >= 0)
        repaint_all();
}

/* Та же заявка, но из SYS_GUIEDIT — путь для read-only live-CD, где
 * /root/.gui-edit записать нельзя. ed кладёт строку в ядро, GUI забирает
 * её на ближайшем 250-мс тике (см. kernel/proc/syscall.c). */
static void gui_check_editor_syscall(void)
{
    char path[256];
    int n = gui_edit_poll(path, sizeof(path));

    if (n < 0)
        return;                          /* заявки нет (-ENOENT) или ошибка  */
    path[n] = 0;
    printf("gui: editor requested: %s\n", path[0] ? path : "(untitled)");
    flush();
    if (app_spawn_editor(path) >= 0)
        repaint_all();
}

/* Один байт нажатой клавиши → в stdin дочернего шелла. */
static void term_key(int i, uint8_t c)
{
    struct app *a = &apps[i];

    if (c == 0x04) {                     /* Ctrl+D закрывает окно терминала   */
        app_close(i);
        return;
    }
    if (a->in_fd >= 0)
        (void)write(a->in_fd, &c, 1);
}

/* --- UTF-8 ввод -----------------------------------------------------------
 * kbd.c отдаёт кириллицу как последовательность UTF-8. Спецклавиши
 * (стрелки и т.п.) занимают байты 0x80..0x9F, которые пересекаются с
 * continuation-байтами UTF-8, поэтому байты собираются в буфер по
 * ведущему байту: пока последовательность не завершена, continuation-
 * байты не могут быть приняты за KBD_KEY_*. */
static int  gui_utf8_left;
static int  gui_utf8_len;
static char gui_utf8_buf[4];

static void gui_utf8_emit(const char *s, int n)
{
    int i = app_focus;

    if (ed_dlg_active() || ex_dlg_active() || settings_open || menu_open)
        return;
    if (i < 0 || !apps[i].alive)
        return;
    if (apps[i].type == APP_EDIT) {
        ed_insert_text(&apps[i], s, n);
        apps[i].ed_typing = 1;
        ed_follow(&apps[i]);
        draw_edit_window(&apps[i]);
    } else if (apps[i].type == APP_TERM) {
        for (int k = 0; k < n; k++)
            term_key(i, (uint8_t)s[k]);
    }
}

/* 1 — байт поглощён сборщиком (или это начало UTF-8), 0 — обычная
 * клавиша/ASCII и её должен обработать основной цикл. */
static int gui_utf8_feed(uint8_t c)
{
    if (gui_utf8_left > 0) {
        if ((c & 0xC0) == 0x80) {
            if (gui_utf8_len < (int)sizeof(gui_utf8_buf))
                gui_utf8_buf[gui_utf8_len++] = (char)c;
            gui_utf8_left--;
            if (gui_utf8_left == 0) {
                gui_utf8_emit(gui_utf8_buf, gui_utf8_len);
                gui_utf8_len = 0;
            }
            return 1;
        }
        /* Оборванная последовательность: начинаем разбор заново. */
        gui_utf8_left = 0;
        gui_utf8_len = 0;
    }
    if (c >= 0xC2 && c <= 0xF4) {
        gui_utf8_buf[0] = (char)c;
        gui_utf8_len = 1;
        gui_utf8_left = (c >= 0xF0) ? 3 : (c >= 0xE0) ? 2 : 1;
        return 1;
    }
    return 0;
}

/* Готов вывод sh (poll): кусок → буфер клеток (и колесо обнуляем). EOF —
 * sh умер сам: чистим и закрываем. Зеркало в stdout — serial для тестов. */
static void term_read(int i)
{
    struct app *a = &apps[i];
    char buf[512];
    int  n = read(a->out_fd, buf, sizeof(buf));

    if (n <= 0) {
        app_close(i);
        return;
    }
    app_feed(a, buf, n);
    a->sel_l0 = -1;                      /* свежий вывод снимает выделение     */
    write(1, buf, n);                    /* зеркало: вывод sh в serial        */
    /* Этап 35: если пользователь смотрит историю, НЕ дёргаем вид вниз —
     * показываем индикатор «есть новый вывод». Иначе — как раньше. */
    if (a->scroll > 0)
        a->new_output = 1;
    else
        a->scroll = 0;
    if (!a->minimized)
        draw_term_content(a);
}

/* Ctrl+C с непустым выделением: собрать текст в буфер обмена. Строки
 * склеиваются '\n', хвостовые пробелы обрезаются (кромка открытой
 * первой пустой строки не приносит '\n'), непечатные → '?' — приём
 * консоли ядра из §14.9. Строки, стёртые кольцом scrollback, слушаются
 * пустыми (за границей кольца данных нет). После копирования выделение
 * снимается — как у ядра. */
static void term_copy(void)
{
    struct app *a = &apps[app_focus];
    char line[T_COLS + 1];
    int lmin = term_sel_minl(a);
    int lmax = term_sel_maxl(a);
    int oldest = a->curline - T_SCROLL + 1;
    int n = 0;

    if (lmin < oldest)
        lmin = oldest;
    for (int ln = lmin; ln <= lmax && n < CLIP_MAX - 1; ln++) {
        const uint32_t *cells = app_line(a, ln);
        int c0, c1, e = 0;

        term_sel_line_cols(a, ln, &c0, &c1);
        for (int c = c0; c <= c1 && c < T_COLS; c++) {
            uint32_t cp = cells[c];

            line[e++] = (cp >= 0x20 && cp <= 0x7e) ? (char)cp : '?';
        }
        while (e > 0 && line[e - 1] == ' ')
            e--;                         /* хвостовые пробелы — прочь         */
        if (n > 0)
            clip_buf[n++] = '\n';
        for (int k = 0; k < e && n < CLIP_MAX - 1; k++)
            clip_buf[n++] = line[k];
    }
    clip_buf[n] = 0;
    clip_len = n;
    term_sel_reset(a);
    draw_term_content(a);
    printf("gui: clipboard: %d bytes\n", clip_len);
    flush();
    toast_show("Скопировано", 0);
}

/* Ctrl+V: разложить буфер обмена в stdin шелла байтами, '\n' → '\r'
 * (Enter понимают и tty-слой, и raw-редактор sh). Пайпы ядра не
 * различают вставку от набора — никакого отдельного пути доставки. */
static void term_paste(void)
{
    struct app *a = &apps[app_focus];

    if (clip_len == 0) {
        printf("gui: clipboard: empty\n");
        flush();
        toast_show("Буфер пуст", 1);
        return;
    }
    for (int k = 0; k < clip_len && a->in_fd >= 0; k++) {
        uint8_t b = (uint8_t)clip_buf[k];

        if (b == '\n')
            b = '\r';
        (void)write(a->in_fd, &b, 1);
    }
    toast_show("Вставлено", 0);
}

/* Закрыть окно. Терминал: EOF в stdin → sh умирает → дочитываем вывод →
 * waitpid. Блокнот: просто снять окно (несохранённый текст теряется —
 * SIMPLIFIED, Ctrl+S есть). ОКНО может уйти с экрана до/во время —
 * вызывающий делает полный кадр. */
static void app_close(int i)
{
    struct app *a = &apps[i];
    char buf[256];
    int status = 0;

    if (!a->alive)
        return;
    a->alive = 0;
    if (a->type == APP_TERM) {
        int n;

        if (a->in_fd >= 0) {             /* EOF вниз по stdin — sh завершится */
            close(a->in_fd);
            a->in_fd = -1;
        }
        while ((n = read(a->out_fd, buf, sizeof(buf))) > 0) {
            app_feed(a, buf, n);
            write(1, buf, n);
        }
        if (a->pid >= 0) {               /* ребёнок подобран                  */
            waitpid(a->pid, &status, 0);
            printf("gui: terminal closed (pid was %d)\n", a->pid);
            a->pid = -1;
        }
        (void)status;
        close(a->out_fd);
        a->out_fd = -1;
    } else if (a->type == APP_EXPLORER) {
        printf("gui: explorer closed\n");
        a->in_fd = a->out_fd = a->pid = -1;
        if (ex_dlg_app == i) {
            ex_dlg_app = -1;
            ex_dlg_hot = -1;
        }
    } else {
        printf("gui: editor closed\n");
        a->in_fd = a->out_fd = a->pid = -1;
    }
    flush();
    if (ctx_kind == CTX_WIN && ctx_app == i) {
        ctx_kind = CTX_NONE;             /* меню закрытого окна больше не нужно */
        ctx_hot = -1;
    }
    if (app_focus == i)
        pick_focus();                    /* фокус переехал тому, кто жив      */
}

/* --- обработка ввода на рабочем столе ------------------------------------- */

/* Правый клик: меню окна (Свернуть/Развернуть/Закрыть) или рабочего стола
 * (Терминал/Блокнот/Проводник). Окно ищем тем же проходом, что и ЛКМ;
 * правый клик по окну заодно поднимает его (как Windows). */
static int desktop_rclick(int x, int y)
{
    notice_live = 0;
    if (ed_dlg_active() || ex_dlg_active())
        return 0;                        /* модальный диалог: ПКМ мимо       */
    ed_menu_close_all();
    switcher_until = 0;
    menu_open = 0;
    menu_hot = -1;
    ctx_kind = CTX_NONE;

    for (int pass = 0; pass <= MAX_APPS; pass++) {
        int idx = pass == 0 ? app_focus : pass - 1;
        struct app *a;

        if (idx < 0)
            continue;
        if (pass != 0 && idx == app_focus)
            continue;
        a = &apps[idx];
        if (!a->alive || a->minimized)
            continue;
        if (x >= a->x && x < a->x + a->w &&
            y >= a->y && y < a->y + a->h) {
            app_focus = idx;
            ctx_open(CTX_WIN, idx, x, y);
            printf("gui: rclick: window %d at %d,%d\n", idx, x, y);
            flush();
            repaint_all();
            cursor_move(x, y);
            return 0;
        }
    }

    ctx_open(CTX_DESK, -1, x, y);
    printf("gui: rclick: desktop at %d,%d\n", x, y);
    flush();
    repaint_all();
    cursor_move(x, y);
    return 0;
}

/* Выполнить выбранный пункт «Пуск». Отдельная функция нужна и мыши, и
 * клавиатуре: стрелки + Enter больше не требуют попадания в 200×20 px.
 * Возврат: 0 — обычный клик, 1 — выйти из GUI, 2 — сменить пользователя. */
static int menu_activate(int i, int mx, int my)
{
    int act;

    menu_open = 0;
    menu_hot  = -1;
    if (i < 0 || i >= MENU_N || MENU[i].kind != ROW_ITEM)
        return 0;
    act = MENU[i].act;

    if (act == MI_TERM || act == MI_EDIT || act == MI_EXPLORER) {
        app_spawn(act == MI_TERM ? APP_TERM :
                  act == MI_EDIT ? APP_EDIT : APP_EXPLORER);
        repaint_all();
        cursor_move(mx, my);
        return 0;
    }
    if (act == MI_LOGOFF) {
        for (int j = 0; j < MAX_APPS; j++)   /* окна — вниз, потом всё     */
            if (apps[j].alive)
                app_close(j);
        printf("gui: bye\n");
        flush();
        return 1;
    }
    if (act == MI_SETTINGS) {
        settings_open = 1;
        repaint_all();
        cursor_move(mx, my);
        return 0;
    }
    if (act == MI_SWITCH) {
        /* Новая карточка логина: сеанс кончается, все окна вниз (как и
         * при «Выйти»); rc=2 ловится в desktop_loop→main. */
        for (int j = 0; j < MAX_APPS; j++)
            if (apps[j].alive)
                app_close(j);
        printf("gui: session: user switch\n");
        flush();
        return 2;
    }
    /* Питание: успех — машина умирает сама; отказ (нет файла, EPERM у
     * non-root) возвращается сразу и остаётся заметкой на экране. */
    if (act == MI_REBOOT)
        power_exec("\\bin\\reboot", "reboot");
    else if (act == MI_POWEROFF)
        power_exec("\\bin\\poweroff", "poweroff");
    repaint_all();
    cursor_move(mx, my);
    return 0;
}

/* Следующий выбираемый пункт меню в направлении dir (+1 вниз, −1 вверх).
 * Строки-подписи и имя пользователя пропускаются. */
static int menu_next_item(int dir)
{
    int i = menu_hot;

    if (i < 0)
        i = dir > 0 ? -1 : 0;       /* вверх с пустого выбора — с последнего */
    for (int n = 0; n < MENU_N; n++) {
        i = (i + dir + MENU_N) % MENU_N;
        if (MENU[i].kind == ROW_ITEM)
            return i;
    }
    return -1;
}

/* Щелчок ЛКМ. Возвращает 1 — выйти из GUI («Выйти из GUI», Ctrl+D),
 * 2 — сменить пользователя (снова карточка логина; окна закрываются). */
static int desktop_click(int x, int y)
{
    notice_live = 0;
    if (settings_open) {
        if (x >= sens_minus_x && x < sens_minus_x + sens_minus_w &&
            y >= sens_minus_y && y < sens_minus_y + sens_minus_h) {
            if (mouse_gain > 10) mouse_gain -= 10;
            settings_save();
            repaint_all();
            return 0;
        }
        if (x >= sens_plus_x && x < sens_plus_x + sens_plus_w &&
            y >= sens_plus_y && y < sens_plus_y + sens_plus_h) {
            if (mouse_gain < 300) mouse_gain += 10;
            settings_save();
            repaint_all();
            return 0;
        }
        if (x >= sens_btn_x && x < sens_btn_x + sens_btn_w &&
            y >= sens_btn_y && y < sens_btn_y + sens_btn_h) {
            settings_save();
            settings_open = 0;
            repaint_all();
            return 0;
        }
        return 0;
    }
                     /* любой клик гасит заметку          */

    /* Модальный диалог блокнота перекрывает весь стол. */
    if (ed_dlg_active()) {
        edlg_click(x, y);
        cursor_move(x, y);
        return 0;
    }
    if (ex_dlg_active()) {
        exdlg_click(x, y);
        cursor_move(x, y);
        return 0;
    }

    /* Alt+Tab-оверлей: первый клик только снимает его (как Windows). */
    if (switcher_until) {
        switcher_until = 0;
        repaint_all();
        cursor_move(x, y);
        return 0;
    }

    /* 0. Открытое контекстное меню: клик по строке выполняет действие,
     * мимо — просто закрывает (клик не «проваливается» в окно). */
    if (ctx_kind != CTX_NONE) {
        int hit = -1, kind = ctx_kind, app = ctx_app;

        for (int i = 0; i < ctx_count(); i++) {
            int ix, iy, iw, ih;

            ctx_item_rect(i, &ix, &iy, &iw, &ih);
            if (x >= ix && x < ix + iw && y >= iy && y < iy + ih) {
                hit = i;
                break;
            }
        }
        ctx_kind = CTX_NONE;
        ctx_hot = -1;
        if (hit >= 0) {
            if (kind == CTX_WIN) {
                printf("gui: context: window %d item %d\n", app, hit);
                if (hit == 0) {
                    apps[app].minimized = 1;
                    pick_focus();
                } else if (hit == 1) {
                    app_toggle_max(app);
                } else if (apps[app].type == APP_EDIT) {
                    ed_close_request(app);
                } else {
                    app_close(app);
                }
            } else {
                printf("gui: context: desktop item %d\n", hit);
                app_spawn(hit == 0 ? APP_TERM :
                          hit == 1 ? APP_EDIT : APP_EXPLORER);
            }
            flush();
        }
        repaint_all();
        cursor_move(x, y);
        return 0;
    }

    /* 0a. Меню активного блокнота: строка меню и выпадающий список
     * лежат ПОВЕРХ окна и перехватывают клик раньше тела. */
    {
        int hit_menu = 0;

        for (int i = 0; i < MAX_APPS; i++) {
            struct app *a = &apps[i];

            if (!a->alive || a->type != APP_EDIT)
                continue;
            if (ed_hit_menu_bar(a, x, y) || ed_hit_dropdown(a, x, y) >= 0) {
                app_focus = i;
                ed_menu_click(i, x, y);
                repaint_all();
                cursor_move(x, y);
                return 0;
            }
        }
        if (ed_menu_open_any()) {
            ed_menu_close_all();
            repaint_all();               /* клик мимо — меню закрылось       */
        }
        (void)hit_menu;
    }

    /* 1. Пункты открытого меню. */
    if (menu_open) {
        for (int i = 0; i < MENU_N; i++) {
            int ix, iy, iw, ih;

            if (MENU[i].kind != ROW_ITEM)
                continue;
            menu_item_rect(i, &ix, &iy, &iw, &ih);
            if (x < ix || x >= ix + iw || y < iy || y >= iy + ih)
                continue;

            return menu_activate(i, x, y);
        }
        /* Клик мимо пунктов — закрыть меню (как в Windows): окно НЕ верхом. */
        menu_open = 0;
        menu_hot  = -1;
        repaint_all();
        cursor_move(x, y);
        return 0;
    }

    /* 2. Кнопка «Пуск»: togglе меню-панели (открытое меню — оно же закрывает). */
    if (x >= btn_x && x < btn_x + btn_w && y >= btn_y && y < btn_y + btn_h) {
        menu_open = !menu_open;
        menu_hot = -1;
        repaint_all();
        cursor_move(x, y);
        return 0;
    }

    /* 3. Док: клик по плитке живого окна — свернуть/поднять.  */
    {
        int k = 0;

        for (int i = 0; i < MAX_APPS; i++) {
            int tx, ty, tw, th;

            if (!apps[i].alive)
                continue;
            app_dock_rect(k++, &tx, &ty, &tw, &th);
            if (x >= tx && x < tx + tw && y >= ty && y < ty + th) {
                if (app_focus == i && !apps[i].minimized) {
                    apps[i].minimized = 1;   /* активное на плитке — свернуть */
                    pick_focus();
                } else {
                    apps[i].minimized = 0;   /* свёрнутое/чужое — поднять     */
                    app_focus = i;
                }
                repaint_all();
                cursor_move(x, y);
                return 0;
            }
        }
    }

    /* 4. Окна: сперва активное, затем остальные слоты. Кнопки заголовка
     * (X/□/–), тело с фокусом, угол-грип — старт drag-ресайза. */
    for (int pass = 0; pass <= MAX_APPS; pass++) {
        int idx = pass == 0 ? app_focus : pass - 1;
        struct app *a;

        if (idx < 0)
            continue;
        if (pass != 0 && idx == app_focus)
            continue;                    /* активное уже проверено            */
        a = &apps[idx];
        if (!a->alive || a->minimized)
            continue;                    /* свёрнутое рисуется в доке         */

        for (int k = 0; k < 3; k++) {
            int tx, ty, tw, th;

            tb_btn_rect(a, k, &tx, &ty, &tw, &th);
            if (x >= tx && x < tx + tw && y >= ty && y < ty + th) {
                app_focus = idx;         /* кнопка — это клик по окну         */
                if (k == 0) {
                    if (a->type == APP_EDIT)
                        ed_close_request(idx);
                    else
                        app_close(idx); /* [X]                               */
                }
                else if (k == 1)
                    app_toggle_max(idx); /* [□]                               */
                else {
                    a->minimized = 1;    /* [–]                               */
                    pick_focus();
                }
                repaint_all();
                cursor_move(x, y);
                return 0;
            }
        }

        if (x >= a->x && x < a->x + a->w && y >= a->y && y < a->y + a->h) {
            int ez;

            app_focus = idx;             /* клик по телу — окно поверх        */

            /* Виджеты терминала проверяем ДО edge/grip: скроллбар лежит в
             * 6-px полосе правого края (а его низ — в грипе), иначе клик
             * по нему начинал бы ресайз. */
            if (a->type == APP_TERM && term_newout_hit(a, x, y)) {
                a->scroll = 0;
                a->new_output = 0;
                printf("gui: new-output: back to tail\n");
                flush();
                draw_term_content(a);
                return 0;
            }
            if (a->type == APP_TERM && term_bar_hit(a, x, y)) {
                printf("gui: scrollbar: drag start\n");
                flush();
                drag_cmd = 1;
                drag_kind = 11;
                drag_app = idx;
                term_scroll_to_y(a, y);
                draw_term_content(a);
                return 0;
            }

            ez = edge_hit(a, x, y);
            if (grip_hit(a, x, y)) {
                drag_cmd = 1;            /* угол пойман: тянуть будет мышь    */
                drag_kind = 0;
                drag_app = idx;
                drag_mx = x;  drag_my = y;
                drag_w = a->w;  drag_h = a->h;
            } else if (ez) {
                /* Этап 33: край/угол пойман — тянуть будет мышь. База —
                 * вся геометрия: W/N правят и позицию, и размер сразу. */
                drag_cmd = 1;
                drag_kind = ez;
                drag_app = idx;
                drag_mx = x;  drag_my = y;
                drag_w = a->w;  drag_h = a->h;
                drag_x = a->x;  drag_y = a->y;
            } else if (y < a->y + 2 + TBH) {
                /* Титулбар (кнопки проверены выше): двойной клик —
                 * развернуть/восстановить (Этап 35), одиночный — перенос.
                 * У развёрнутого окна одиночный клик ничего не таскает,
                 * но двойной обязан вернуть прежний размер. */
                uint32_t now = uptime_cs();
                int dbl = idx == last_tb_app &&
                          now - last_tb_cs <= 40u &&
                          (x > last_tb_x ? x - last_tb_x : last_tb_x - x) <= 4 &&
                          (y > last_tb_y ? y - last_tb_y : last_tb_y - y) <= 4;

                last_tb_app = idx;
                last_tb_cs  = now;
                last_tb_x   = x;
                last_tb_y   = y;
                if (dbl) {
                    last_tb_app = -1;    /* тройной клик не разворачивает дважды */
                    app_toggle_max(idx);
                } else if (!a->maximized) {
                    /* Из примагниченного/развёрнутого — сперва вернуть
                     * прежний размер под курсор, потом обычный перенос. */
                    unsnap_for_drag(idx, x, y);
                    drag_cmd = 1;
                    drag_kind = 1;
                    drag_snap_ready = 0;
                    drag_snap_live = 0;
                    drag_app = idx;
                    drag_mx = x;  drag_my = y;
                    drag_x = a->x;  drag_y = a->y;
                    drag_w = a->w;  drag_h = a->h;
                    drag_snap = 0;
                }
            } else if (a->type == APP_EDIT) {
                /* Меню, каретка, выделение или полосы прокрутки. */
                ed_click(idx, x, y);
            } else if (a->type == APP_EXPLORER) {
                /* Кнопки панели, строки, полоса прокрутки, двойной клик. */
                ex_click(idx, x, y);
            } else {
                /* Тело терминала: старт выделения — якорь в клетке под
                 * мышью. Строка — АБСОЛЮТНЫЙ номер буфера (переживёт
                 * прокрутку); ниже последней строки буфера тянуть
                 * нечего — клампим к видимой границе. */
                int cx = x - win_cx(a), cy = y - win_cy(a);
                int col = cx >= 0 ? cx / CELL_W : 0;
                int row = cy >= 0 ? cy / CELL_H : 0;
                int cols = win_cols(a), rows = win_rows(a);
                int top = a->curline - a->scroll - (rows - 1);
                int vis_bottom = a->curline - a->scroll;
                int ln;

                if (col > cols - 1) col = cols - 1;
                if (col > T_COLS - 1) col = T_COLS - 1;
                if (row > rows - 1) row = rows - 1;
                if (top < 0)
                    top = 0;
                ln = top + row;
                if (ln > vis_bottom)
                    ln = vis_bottom;
                a->sel_l0 = a->sel_l1 = ln;
                a->sel_c0 = a->sel_c1 = col;
                drag_cmd = 1;
                drag_kind = 2;
                drag_app = idx;
            }
            repaint_all();
            cursor_move(x, y);
            return 0;
        }
    }

    return 0;                            /* клик мимо всего — ничего           */
}

/* Этап 34: какая форма курсора в точке (x,y). При активном драге форма
 * ЗАФИКСИРОВАНА за видом тяги (как у Windows: тянешь край — двусторонняя
 * стрелка не мигает в обычную, куда бы мышь ни уехала); перенос окна и
 * выделение текста — обычная стрелка. Без драга — ховер: верхнее живое
 * окно под мышью, порядок прохода ТОТ ЖЕ, что в desktop_click (активное,
 * затем слоты) — иначе курсор и клик поймали бы разные окна. Края и углы
 * ловятся только у окна: над «Пуск»/доком/меню — стрелка; открытое меню
 * перекрывает окна, поэтому тоже всегда стрелка. */
static int pointer_shape(int x, int y)
{
    if (menu_open || ctx_kind != CTX_NONE || ed_dlg_active() ||
        ex_dlg_active() || ed_menu_open_any())
        return CS_ARROW;
    if (drag_cmd) {
        if (drag_kind >= 3 && drag_kind <= 9)
            return ez_shape(drag_kind);
        if (drag_kind == 0)
            return CS_NWSE;              /* грип — правый-нижний угол        */
        return CS_ARROW;                 /* перенос (1) и выделение (2)      */
    }
    for (int pass = 0; pass <= MAX_APPS; pass++) {
        int idx = pass == 0 ? app_focus : pass - 1;
        struct app *a;

        if (idx < 0)
            continue;
        if (pass != 0 && idx == app_focus)
            continue;                    /* активное уже проверено           */
        a = &apps[idx];
        if (!a->alive || a->minimized)
            continue;                    /* свёрнутое рисуется в доке        */
        if (x >= a->x && x < a->x + a->w && y >= a->y && y < a->y + a->h)
            return grip_hit(a, x, y) ? CS_NWSE : ez_shape(edge_hit(a, x, y));
    }
    return CS_ARROW;
}

/* Порция событий мыши: движение тянет курсор (и drag, пока ЛКМ держат),
 * фронт ЛКМ даёт клик, колесо листает историю АКТИВНОГО терминала.
 * Возвращает 1 — выйти из GUI, 2 — сменить пользователя. */
static int mouse_step(int *mx, int *my, int *prev)
{
    struct mouse_ev ev[8];
    int n = read(mouse_fd, ev, sizeof(ev));

    if (n < 0)
        return 0;
    for (int i = 0; i < n / (int)sizeof(ev[0]); i++) {
        struct mouse_ev *e = &ev[i];
        int lmb = e->buttons & MOUSE_LMB;
        int was = *prev & MOUSE_LMB;
        int rmb = e->buttons & MOUSE_RMB;
        int rwas = *prev & MOUSE_RMB;

        { int mx_tmp = e->x, my_tmp = e->y; sens_apply(&mx_tmp, &my_tmp); e->x = (int16_t)mx_tmp; e->y = (int16_t)my_tmp; }
        *mx = e->x;
        *my = e->y;
        if (rmb && !rwas) {              /* фронт ПКМ = контекстное меню      */
            desktop_rclick(e->x, e->y);
        } else if (lmb && !was) {        /* фронт нажатия = клик              */
            int rc = desktop_click(e->x, e->y);

            if (rc) {                    /* 1 = выход, 2 = смена юзера        */
                /* Хвост батча (обычноrelease) НЕ должен доехать до
                 * нового сеанса: «lup» после пересоздания стола перекрасил
                 * бы стрелку в точку клика немного ВО ВТОРОМ сеансе.
                 * Опустошаем очередь (poll с нулевым таймаутом — нигде
                 * не блокируемся) и гасим курсор: login рисует кадр сам,
                 * а новый desktop поставит стрелку заново. */
                struct mouse_ev tmp[8];

                for (;;) {
                    int dfd = mouse_fd;

                    if (poll(&dfd, 1, 0) <= 0)
                        break;
                    if (read(mouse_fd, tmp, sizeof(tmp)) <= 0)
                        break;
                }
                cursor_erase();
                return rc;
            }
        } else if (lmb && was && drag_cmd) {
            struct app *a = &apps[drag_app];

            if (drag_kind == 0) {
                /* Тянем угол: размер = базовый + сдвиг мыши, клампы к минимуму
                 * окна, краям экрана и панели задач. Каждый шаг — полный кадр
                 * (старое место окна «подтирается» тем же repaint_all). */
                int nw = drag_w + (e->x - drag_mx);
                int nh = drag_h + (e->y - drag_my);
                int ox = a->x, oy = a->y, ow = a->w, oh = a->h;

                if (nw < MIN_W) nw = MIN_W;
                if (nh < MIN_H) nh = MIN_H;
                if (a->x + nw > fbw - 1)     nw = fbw - 1 - a->x;
                if (a->y + nh > taskbar_y - 1) nh = taskbar_y - 1 - a->y;
                if (nw != a->w || nh != a->h) {
                    a->w = nw;
                    a->h = nh;
                    if (a->maximized)
                        a->maximized = 0;
                    repaint_drag_area(ox < a->x ? ox : a->x,
                                      oy < a->y ? oy : a->y,
                                      (ox + ow > a->x + a->w ? ox + ow : a->x + a->w) + 12,
                                      (oy + oh > a->y + a->h ? oy + oh : a->y + a->h) + 12);
                }
            } else if (drag_kind == 1) {
                /* Тянем титулбар: позиция = базовая + сдвиг мыши. Клампы
                 * держат заголовок (левые 24 px) досягаемым у любого края
                 * и не дают протащить низ окна под панель задач.
                 * Этап 35: у краёв экрана показываем зону Aero Snap —
                 * окно при отпускании займёт половину/весь стол. */
                int nx = drag_x + (e->x - drag_mx);
                int ny = drag_y + (e->y - drag_my);
                int nz = snap_zone_at(e->x, e->y);
                int ox = a->x, oy = a->y;

                if (nx < -(a->w - 24)) nx = -(a->w - 24);
                if (nx > fbw - 24)     nx = fbw - 24;
                if (ny < 0)                ny = 0;
                if (ny > taskbar_y - 1 - a->h) ny = taskbar_y - 1 - a->h;
                if (nx != a->x || ny != a->y || nz != drag_snap) {
                    int ow = a->w, oh = a->h;
                    int old_snap = drag_snap;

                    if (!drag_snap_ready)
                        drag_snapshot_capture(a);
                    a->x = nx;
                    a->y = ny;
                    drag_snap = nz;
                    /* Paint the new window first. Then clean only the
                     * vacated strips; the overlap is already correct. */
                    drag_snapshot_blit(nx, ny);
                    {
                        int ddx = nx - ox, ddy = ny - oy;

                        if (ddx > 0)
                            repaint_drag_area(ox - 12, oy - 12,
                                              nx, oy + oh + 12);
                        else if (ddx < 0)
                            repaint_drag_area(nx + ow, oy - 12,
                                              ox + ow + 12, oy + oh + 12);
                        if (ddy > 0)
                            repaint_drag_area(ox - 12, oy - 12,
                                              ox + ow + 12, ny);
                        else if (ddy < 0)
                            repaint_drag_area(ox - 12, ny + oh,
                                              ox + ow + 12, oy + oh + 12);
                    }
                    /* Remove the previous edge preview. Without this the
                     * red half-screen overlay stays behind after the cursor
                     * leaves the snap zone. */
                    if (old_snap && old_snap != drag_snap) {
                        int px, py, pw, ph;

                        snap_preview_rect(old_snap, &px, &py, &pw, &ph);
                        repaint_drag_area(px, py, px + pw, py + ph);
                        drag_snapshot_blit(nx, ny);
                    }
                    if (drag_snap)
                        draw_snap_preview(drag_snap);
                }
            } else if (drag_kind >= 3 && drag_kind <= 9) {
                /* Этап 33: тянем край/угол (EZ_*). База — геометрия на
                 * момент нажатия, клампы те же, что у грипа: минимум окна,
                 * края экрана и панель задач. Диагональ правит обе стороны
                 * сразу, противоположная сторона окна стоит на месте. */
                int nx = a->x, ny = a->y;
                int nw = a->w, nh = a->h;
                int ox = a->x, oy = a->y, ow = a->w, oh = a->h;
                int dx = e->x - drag_mx, dy = e->y - drag_my;

                if (drag_kind == EZ_W || drag_kind == EZ_NW ||
                    drag_kind == EZ_SW) {
                    nx = drag_x + dx;
                    if (nx < 0) nx = 0;
                    if (nx > drag_x + drag_w - MIN_W)
                        nx = drag_x + drag_w - MIN_W;
                    nw = drag_x + drag_w - nx;
                }
                if (drag_kind == EZ_E || drag_kind == EZ_NE) {
                    nw = drag_w + dx;
                    if (nw < MIN_W) nw = MIN_W;
                    if (a->x + nw > fbw - 1) nw = fbw - 1 - a->x;
                }
                if (drag_kind == EZ_N || drag_kind == EZ_NW ||
                    drag_kind == EZ_NE) {
                    ny = drag_y + dy;
                    if (ny < 0) ny = 0;
                    if (ny > drag_y + drag_h - MIN_H)
                        ny = drag_y + drag_h - MIN_H;
                    nh = drag_y + drag_h - ny;
                }
                if (drag_kind == EZ_S || drag_kind == EZ_SW) {
                    nh = drag_h + dy;
                    if (nh < MIN_H) nh = MIN_H;
                    if (a->y + nh > taskbar_y - 1) nh = taskbar_y - 1 - a->y;
                }
                if (nx != a->x || ny != a->y || nw != a->w || nh != a->h) {
                    a->x = nx;
                    a->y = ny;
                    a->w = nw;
                    a->h = nh;
                    if (a->maximized)
                        a->maximized = 0;
                    repaint_drag_area(ox < nx ? ox : nx,
                                      oy < ny ? oy : ny,
                                      (ox + ow > nx + nw ? ox + ow : nx + nw) + 12,
                                      (oy + oh > ny + nh ? oy + oh : ny + nh) + 12);
                }
            } else if (drag_kind == 11) {
                /* Тянем ползунок скроллбара. */
                if (a->alive) {
                    term_scroll_to_y(a, e->y);
                    draw_term_content(a);
                }
            } else if (drag_kind == 12 || drag_kind == 13 || drag_kind == 14) {
                ed_drag(drag_app, e->x, e->y);
            } else if (a->alive) {
                /* Тянем выделение: конец следит за мышью в той же клетке
                 * сетки, что и якорь (грип/титулбар поймали раньше —
                 * до выделения доходит только тело терминала). */
                int cx = e->x - win_cx(a), cy = e->y - win_cy(a);
                int col = cx >= 0 ? cx / CELL_W : 0;
                int row = cy >= 0 ? cy / CELL_H : 0;
                int cols = win_cols(a), rows = win_rows(a);
                int top = a->curline - a->scroll - (rows - 1);
                int vis_bottom = a->curline - a->scroll;
                int ln;

                if (col > cols - 1) col = cols - 1;
                if (col > T_COLS - 1) col = T_COLS - 1;
                if (row > rows - 1) row = rows - 1;
                if (top < 0)
                    top = 0;
                ln = top + row;
                if (ln > vis_bottom)
                    ln = vis_bottom;     /* ниже последней строки буфера       */
                if (ln != a->sel_l1 || col != a->sel_c1) {
                    a->sel_l1 = ln;
                    a->sel_c1 = col;
                    draw_term_content(a);
                }
            } else {
                drag_cmd = 0;            /* sh умер, пока тянули: снять        */
                a->sel_l0 = -1;
            }
        } else if (!lmb && was && drag_cmd) {
            if (drag_kind == 14 && apps[drag_app].alive &&
                apps[drag_app].ed_anchor == apps[drag_app].ed_cur)
                apps[drag_app].ed_anchor = -1;   /* клик без drag: без выделения */
            if (drag_kind == 2 &&
                apps[drag_app].sel_l0 == apps[drag_app].sel_l1 &&
                apps[drag_app].sel_c0 == apps[drag_app].sel_c1)
                apps[drag_app].sel_l0 = -1;   /* клик без drag: снять           */
            if (drag_kind == 1 && drag_snap) {
                /* Перед примагничиванием вернуть окно в геометрию НАЧАЛА
                 * переноса: app_snap сохраняет rx/ry как «куда вернуть».
                 * Без этого верхний snap запоминал бы уже уехавшую под
                 * курсор (и прижату к y=0) позицию, и восстановление
                 * ставило окно вплотную к верхнему краю. */
                struct app *a = &apps[drag_app];

                a->x = drag_x;  a->y = drag_y;
                a->w = drag_w;  a->h = drag_h;
                app_snap(drag_app, drag_snap); /* отпустили у края — snap      */
                repaint_all();
            }
            if (drag_kind == 1 && !drag_snap) {
                struct app *da = &apps[drag_app];
                int ax = da->x, ay = da->y, aw = da->w, ah = da->h;

                drag_cmd = 0;
                drag_snap_ready = 0;
                drag_snap_live = 0;
                repaint_drag_area(ax - 12, ay - 12, ax + aw + 12, ay + ah + 12);
            } else {
                drag_snap_ready = 0;
                drag_snap_live = 0;
            }
            drag_snap = 0;
            drag_cmd = 0;                /* отпустили — захват кончился       */
        } else if (e->wheel != 0 && ed_dlg_active()) {
            edlg_wheel(e->wheel > 0 ? 1 : -1);
        } else if (e->wheel != 0 && ex_dlg_active()) {
            /* Вопрос проводника модальный: колесо под ним не листает. */
        } else if (e->wheel < 0 && app_focus >= 0) {
            /* wheel-up — в историю (к старым строкам). Знак как у QEMU:
             * wheel-up даёт wheel = −1. Граница зависит от РАЗМЕРА окна:
             * сколько строк влезает — столько и листаем. */
            struct app *a = &apps[app_focus];

            if (a->type == APP_EDIT) {
                ed_wheel(app_focus, -1);
            } else if (a->type == APP_EXPLORER) {
                ex_wheel(app_focus, -1);
            } else {
                int rows = win_rows(a);
                int max = a->curline > rows - 1 ? a->curline - (rows - 1) : 0;

                if (a->scroll < max) {
                    a->scroll++;
                    draw_term_content(a);
                }
            }
        } else if (e->wheel > 0 && app_focus >= 0) {
            /* wheel-down — к живому выводу. Свежий вывод в терминале больше
             * не сбрасывает прокрутку (Этап 35: индикатор «новый вывод»),
             * поэтому вниз идём явно, шаг за шагом. */
            struct app *a = &apps[app_focus];

            if (a->type == APP_EDIT) {
                ed_wheel(app_focus, 1);
            } else if (a->type == APP_EXPLORER) {
                ex_wheel(app_focus, 1);
            } else if (a->scroll > 0) {
                a->scroll--;
                if (a->scroll == 0)
                    a->new_output = 0;
                draw_term_content(a);
            }
        }
        *prev = e->buttons;
    }

    if (!drag_cmd) update_hover(*mx, *my);
    cursor_move(*mx, *my);
    return 0;
}

/* Клавиша при свёрнутых окнах (фокуса нет): только «выход по Ctrl+D». */
static int desktop_key(uint8_t c)
{
    if (c == 0x04) {
        printf("gui: bye\n");
        flush();
        return 1;
    }
    return 0;
}

/* Цикл событий рабочего стола. Возвращает 1 — выйти из GUI (текстовый
 * вход), 2 — сменить пользователя (main заново даст login_loop). */
static int desktop_loop(void)
{
    int mx = fbw / 2, my = fbh / 2;      /* старт центра, как у мыши kernel    */
    int mprev = 0;

    repaint_all();
    cursor_move(mx, my);
    clock_sec = (int)(uptime_cs() / 100u);  /* кадр уже содержит часы         */

    for (;;) {
        if (gui_control(GUI_CTL_POLL)) {
            printf("gui: stop requested\n");
            flush();
            return 1;
        }
        int fds[2 + MAX_APPS];           /* клава, мышь и пайпы всех окон      */
        int nfds = 0;
        int kfd = -1, mfd = -1;
        int afd[MAX_APPS];               /* индекс приложения по позиции poll  */
        int mask;
        uint8_t c;

        for (int i = 0; i < MAX_APPS; i++)
            afd[i] = -1;

        fds[nfds] = 0;  kfd = nfds; nfds++;
        if (mouse_fd >= 0) { fds[nfds] = mouse_fd; mfd = nfds++; }
        for (int i = 0; i < MAX_APPS; i++) {
            if (apps[i].alive && apps[i].out_fd >= 0) {
                fds[nfds] = apps[i].out_fd;
                afd[i] = nfds++;
            }
        }

        mask = poll(fds, nfds, 250);     /* 4 Гц: часы + отложенные тосты     */

        /* Часы: перерисовываем только свою полосу, когда сменилась секунда.
         * Курсор стираем/ставим обратно — иначе cur_save вернул бы старые
         * пиксели панели поверх нового времени. */
        {
            uint32_t now = uptime_cs();
            int sec = (int)(now / 100u);

            if (sec != clock_sec) {
                clock_sec = sec;
                cursor_erase();
                draw_clock();
                cursor_move(mx, my);
            }
            if (switcher_until && now >= switcher_until) {
                switcher_until = 0;      /* Alt+Tab-оверлей погас             */
                repaint_all();
                cursor_move(mx, my);
            }
            if (toast_pending) {
                toast_pending = 0;       /* показать тост сразу               */
                repaint_all();
                cursor_move(mx, my);
            }
            if (toast_until && now >= toast_until) {
                toast_until = 0;         /* 3 секунды истекли                 */
                repaint_all();
                cursor_move(mx, my);
            }
            if (ed_tick(now))            /* мигающая каретка блокнота         */
                cursor_move(mx, my);
            gui_check_editor_request();  /* ed из терминала → окно Блокнота   */
            gui_check_editor_syscall();  /* то же для read-only live-CD       */
        }

        if (mask <= 0)
            continue;                    /* таймаут/ошибка — просто снова      */

        if (mfd >= 0 && (mask & (1 << mfd))) {
            int rc = mouse_step(&mx, &my, &mprev);

            if (rc)
                return rc;               /* выход или смена пользователя      */
        }

        for (int i = 0; i < MAX_APPS; i++) {
            if (afd[i] < 0 || !(mask & (1 << afd[i])))
                continue;
            term_read(i);
            if (!apps[i].alive) {
                /* EOF: sh умер сам — полное перекрашивание, иначе пиксели
                 * закрытого окна оставались бы призраком до движения мыши
                 * (баг Этапа 27: два снимка подряд байт-в-байт равны). */
                repaint_all();
            }
            /* Вывод перерисовал содержимое окна — вернуть курсор поверх:
             * иначе стрелка, стоявшая в окне, исчезала до движения мыши. */
            cursor_move(mx, my);
        }

        if (kfd >= 0 && (mask & (1 << kfd)) && read(0, &c, 1) == 1) {
            /* Сначала собираем UTF-8: continuation-байты кириллицы
             * пересекаются с кодами стрелок 0x80..0x9F. */
            if (gui_utf8_feed(c)) {
                cursor_move(mx, my);
                continue;
            }
            /* Модальный диалог блокнота забирает клавиатуру целиком. */
            if (ed_dlg_active()) {
                edlg_key(c);
                repaint_all();
                cursor_move(mx, my);
                continue;
            }
            if (ex_dlg_active()) {
                exdlg_key(c);
                repaint_all();
                cursor_move(mx, my);
                continue;
            }
            if (settings_open) {
                if (c == KBD_KEY_UP || c == '+' || c == '=') {
                    if (mouse_gain < 300) mouse_gain += 10;
                } else if (c == KBD_KEY_DOWN || c == '-' || c == '_') {
                    if (mouse_gain > 10) mouse_gain -= 10;
                } else if (c == 0x1B || c == 0x0D || c == 0x0A) {
                    settings_save();
                    settings_open = 0;
                }
                repaint_all();
                cursor_move(mx, my);
                continue;
            }
            /* Этап 35: оконные сочетания обрабатываются ДО меню/терминала:
             * Alt+Tab листает окна, Ctrl+Esc открывает/закрывает «Пуск». */
            if (c == KBD_KEY_ALT_TAB) {
                menu_open = 0;
                menu_hot = -1;
                ctx_kind = CTX_NONE;
                ed_menu_close_all();
                alt_tab();
                repaint_all();
                cursor_move(mx, my);
                continue;
            }
            /* Любая другая клавиша снимает оверлей Alt+Tab: выбор сделан.
             * Кадр перерисовываем сразу — иначе панель оставалась бы на
             * экране до следующего полного repaint_all. */
            if (switcher_until) {
                switcher_until = 0;
                repaint_all();
                cursor_move(mx, my);
            }
            if (c == KBD_KEY_CTRL_ESC) {
                ed_menu_close_all();
                menu_open = !menu_open;
                menu_hot = -1;
                ctx_kind = CTX_NONE;
                repaint_all();
                cursor_move(mx, my);
                continue;
            }
            if (menu_open) {
                /* Клавиатурное управление меню: стрелки двигают выбор по
                 * пунктам (подписи пропускаются), Enter выполняет. Это
                 * тот же путь, что у мыши, — menu_activate(). */
                if (c == KBD_KEY_DOWN || c == KBD_KEY_UP) {
                    menu_hot = menu_next_item(c == KBD_KEY_DOWN ? 1 : -1);
                    repaint_all();
                    cursor_move(mx, my);
                    continue;
                }
                if ((c == '\r' || c == '\n') && menu_hot >= 0) {
                    int r = menu_activate(menu_hot, mx, my);

                    if (r)
                        return r;
                    continue;
                }
                /* Пока меню открыто, клавиши в окна НЕ проходят: Esc и
                 * Ctrl+D закрывают меню, остальное глотаем (Windows-стиль). */
                if (c == 0x04 || c == 0x1B) {
                    menu_open = 0;
                    menu_hot = -1;
                    repaint_all();
                    cursor_move(mx, my);
                }
                continue;
            }
            if (app_focus >= 0) {        /* окно есть — клавиши идут в него   */
                int k = app_focus;

                if (apps[k].type == APP_EDIT) {
                    edit_key(k, c);      /* блокнот: правка/сохранение        */
                    if (!apps[k].alive) {   /* Ctrl+D закрыл окно            */
                        repaint_all();
                        cursor_move(mx, my);
                    }
                } else if (apps[k].type == APP_EXPLORER) {
                    ex_key(k, c);        /* список, история, открытие         */
                    if (!apps[k].alive) {
                        repaint_all();
                        cursor_move(mx, my);
                    }
                } else {
                    /* Ctrl+C с непустым выделением — копировать, без — как был
                     * байт 0x03 (прерывание); Ctrl+V — вставка. Остальное —
                     * прежний путь в stdin шелла. */
                    if (c == 0x03 && term_sel_nonempty(&apps[k]))
                        term_copy();
                    else if (c == 0x16)
                        term_paste();
                    else
                        term_key(k, c);
                    if (!apps[k].alive) {   /* Ctrl+D закрыл окно        */
                        repaint_all();
                        cursor_move(mx, my);
                    }
                }
            } else if (desktop_key(c)) {
                return 1;                /* Ctrl+D на пустом столе            */
            }
            /* Правка блокнота/эхо терминала могли закрасить курсор. */
            cursor_move(mx, my);
        }
    }
}

/* --- экран логина ---------------------------------------------------------- */

/* Строка поля с эхом/маской: перерисовка исключительно своего поля.
 * blink=1 достаётся мигающий курсор в конце текста. Глиф идёт от y,
 * бокс был нарисован от y−3 (см. draw_login): затираем ровно карточку,
 * чтобы старые буквы не выжили в верхних 3 px. */
static void dot_scaled(int cx, int cy, int r, uint32_t c)
{
    for (int y = -r; y <= r; y++)
        for (int x = -r; x <= r; x++)
            if (x * x + y * y <= r * r)
                px(cx + x, cy + y, c);
}

static void redraw_field(int x, int y, const char *val, int mask_char, int blink)
{
    int sc = login_scale;

    field_box(x, y - 3 * sc, FLD_W, FLD_H, 1);
    if (mask_char) {
        int i = 0;

        for (const char *p = val; *p; p++, i++)
            dot_scaled(x + i * CELL_W * sc + CELL_W * sc / 2,
                       y + CELL_H * sc / 2, 2 * sc, COL_TEXT);
    } else if (*val) {
        text_scaled(x, y, val, COL_TEXT, 0xFFFFFFFFu, sc);
    }
    if (blink && !*val)
        rect(x + 4 * sc, y, 2 * sc, CELL_H * sc, COL_ACCENT);
}

/* Цикл ввода логина: два поля (логин / пароль), Enter переходит дальше.
 * Мышь живёт здесь же (Этап 31): фокус полей по клику, кнопка ▼ под
 * полем логина раскрывает список учётных записей /etc/passwd. */
static int login_loop(void)
{
    char user[24] = "root";
    char pass[24] = "";
    int focus_pass = 1;
    int mx = fbw / 2, my = fbh / 2;      /* курсор стартует в центре           */
    int mprev = 0;

    notice_live = 0;                     /* свежий сеанс — заметок быть        */
                                         /* не должно                          */
    udrop_open = 0;                      /* новый сеанс — список закрыт        */
    udrop_hot  = -1;
    layout_login();
    stars_init();
    draw_login_bg();
    draw_login_screen(user, pass, focus_pass);
    if (mouse_fd >= 0)
        cursor_move(mx, my);

    for (;;) {
        int fds[2];                      /* клавиатура + мышь                  */
        int nfds = 0;
        int kfd = -1, mfd = -1;
        int mask;
        uint8_t c;

        fds[nfds] = 0;  kfd = nfds; nfds++;
        if (mouse_fd >= 0) { fds[nfds] = mouse_fd; mfd = nfds++; }

        if (gui_control(GUI_CTL_POLL))
            return 1;
        mask = poll(fds, nfds, 40);
        if (mask < 0)
            continue;
        if (mask == 0) {
            stars_step();
            if (mouse_fd >= 0)
                cursor_move(mx, my);
            if (gui_control(GUI_CTL_POLL))
                return 1;
            continue;
        }                    /* таймаут/ошибка — просто снова      */

        /* Модель — та же, что у стола: клик = фронт нажатия, перекраска
         * после батча, курсор всегда поверх свежего фона. */
        if (mfd >= 0 && (mask & (1 << mfd))) {
            struct mouse_ev ev[8];
            int n = read(mouse_fd, ev, sizeof(ev));
            int dirty = 0;

            for (int i = 0; i < n / (int)sizeof(ev[0]); i++) {
                struct mouse_ev *e = &ev[i];
                int lmb = e->buttons & MOUSE_LMB;
                int was = mprev & MOUSE_LMB;

                { int mx_tmp = e->x, my_tmp = e->y; sens_apply(&mx_tmp, &my_tmp); e->x = (int16_t)mx_tmp; e->y = (int16_t)my_tmp; }
                mx = e->x;
                my = e->y;
                if (lmb && !was) {
                    dirty += login_click(mx, my, user, &focus_pass);
                } else if (udrop_open) {
                    int h = drop_hit(mx, my);

                    udrop_hot = h;       /* подсветка пункта под мышью         */
                    if (h >= 0)
                        dirty++;
                } else if (udrop_hot >= 0) {
                    udrop_hot = -1;      /* ушли со списка — убрать подсветку  */
                    dirty++;
                }
                mprev = e->buttons;
            }
            if (dirty)
                draw_login_screen(user, pass, focus_pass);
            cursor_move(mx, my);
        }

        if (!(mask & (1 << kfd)) || read(0, &c, 1) != 1)
            continue;

        if (c == 0x1B && udrop_open) {   /* Esc закрывает список               */
            udrop_open = 0;
            udrop_hot  = -1;
            draw_login_screen(user, pass, focus_pass);
            cursor_move(mx, my);
            continue;
        }

        if (c == '\r' || c == '\n') {    /* Enter — submit текущего поля       */
            if (do_login_check(user, pass)) {
                printf("gui: login ok user=%s\n", user);
                flush();
                return 0;                  /* аутентифицировались — к столу      */
            }
            printf("gui: login denied user=%s\n", user);
            flush();
            pass[0] = 0;
            focus_pass = 1;
            draw_login_screen(user, pass, focus_pass);
            cursor_move(mx, my);
            continue;
        }

        if (c == 0x08) {                 /* Backspace                          */
            pass[strlen(pass) ? strlen(pass) - 1 : 0] = 0;
            draw_login_screen(user, pass, focus_pass);
            cursor_move(mx, my);
            continue;
        }

        if (c < 0x20 || c > 0x7e)
            continue;                    /* не печатный — мимо                 */

        {
            size_t l = strlen(pass);
            if (l + 1 < sizeof(pass)) {
                pass[l] = (char)c;
                pass[l + 1] = 0;
                redraw_field(FLD_X, LOGIN_TEXT_Y, pass, 1, 1);
            }
        }
    }
}

/* --- точка входа ----------------------------------------------------------- */

int main(int argc, char **argv)
{
    struct termios saved;
    struct termios raw;
    int ret = 0;

    (void)argc;                          /* аргументы нам не нужны            */
    (void)argv;

    /* Слоты окон: pid/пайпы «нет» = −1 (0 — это stdin, спутать нельзя).  */
    for (int i = 0; i < MAX_APPS; i++) {
        apps[i].pid    = -1;
        apps[i].in_fd  = -1;
        apps[i].out_fd = -1;
        apps[i].sel_l0 = -1;             /* слоты без выделения               */
    }

    /* Сырой режим tty — сразу: события приходят байтами, а не строками. */
    if (ioctl(0, TCGETS, &saved) == 0) {
        raw = saved;
        raw.c_lflag = 0;                 /* raw = без ICANON и ECHO           */
        ioctl(0, TCSETS, &raw);
    }

    /* Мышь: открываем до fetch экрана — BSD-модель «fd есть всегда». */
    mouse_fd = open("/dev/mouse", O_RDONLY, 0);

    /* Экран: /proc/fb + VA = identity. Текстовый режим — GUI не нужен. */
    if (!fb_setup()) {
        printf("gui: no framebuffer (text mode)\n");
        flush();
        ret = 1;
        goto out;
    }

    /* Заморозка консоли: пиксели — наши, tty продолжает писать в тень и
     * serial (проверено: serial_putc идёт ВСЕГДА, тень fb тоже). */
    if (ioctl(0, KIOCGUI, (void *)(long)GUI_ON) < 0) {
        printf("gui: freeze denied\n");
        flush();
        ret = 1;
        goto out;
    }

    /* Этап 37: признак живого GUI для команды ed. Файл создаём ДО
     * login_loop (мы ещё root), а ed читает только наличие. */
    {
        int mf = open(GUI_LIVE_FILE, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (mf >= 0) {
            char pidbuf[16];
            int pl = 0, pv = getpid();
            do { pidbuf[pl++] = (char)('0' + pv % 10); pv /= 10; } while (pv && pl < 15);
            for (int i = 0; i < pl / 2; i++) {
                char t = pidbuf[i]; pidbuf[i] = pidbuf[pl - 1 - i];
                pidbuf[pl - 1 - i] = t;
            }
            pidbuf[pl++] = '\n';
            write(mf, pidbuf, pl);
            close(mf);
        }
        unlink(GUI_EDIT_FILE);           /* старую заявку не исполняем       */
        gui_edit_clear();                /* ...и kernel-очередь тоже         */
    }

    gui_control(GUI_CTL_CLEAR);      /* снять старую заявку на остановку  */
    settings_load();
    layout();                            /* геометрия стола/окна              */
    for (;;) {
        if (login_loop())                /* аутентификация / stop requested   */
            break;
        int rc = desktop_loop();         /* стол, меню, терминал              */

        if (rc == 1)
            break;                       /* «Выйти из GUI» — в текстовый вход */
        /* rc == 2 — «Сменить пользователя»: снова карточка логина.       */
    }

out:
    unlink(GUI_LIVE_FILE);                       /* ed больше не должен писать */
    unlink(GUI_EDIT_FILE);
    gui_edit_clear();                            /* и недоставленную заявку    */
    ioctl(0, KIOCGUI, (void *)(long)GUI_OFF);   /* вернуть консоль            */
    ioctl(0, TCSETS, &saved);            /* вернуть, что было                 */
    if (mouse_fd >= 0)
        close(mouse_fd);
    return ret;
}
