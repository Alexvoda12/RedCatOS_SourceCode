/* vga.h — текстовый драйвер VGA (режим 03h: 80×25, 16 цветов).
 *
 * Текстовый видеобуфер — не «картинка», а обычные память по адресу 0xB8000:
 * два байта на клетку — [символ][атрибут]. Атрибут: старшая тетрада —
 * фон, младшая — цвет текста (те самые ANSI-цвета, только упакованные
 * в 4+4 бита). Никаких пикселей и мышей — как в настоящем TTY.
 */
#ifndef REDCATOS_VGA_H
#define REDCATOS_VGA_H

#include "types.h"

#define VGA_WIDTH  80
#define VGA_HEIGHT 25
#define VGA_MEMORY ((uint16_t *)0xB8000)   /* identity-map: физ = виртуал */

/* Цвета (младшая тетрада атрибута) — те же значения, что в ANSI. */
enum vga_color {
    VGA_BLACK = 0, VGA_BLUE, VGA_GREEN, VGA_CYAN,
    VGA_RED, VGA_MAGENTA, VGA_BROWN, VGA_LIGHT_GREY,
    VGA_DARK_GREY, VGA_LIGHT_BLUE, VGA_LIGHT_GREEN, VGA_LIGHT_CYAN,
    VGA_LIGHT_RED, VGA_LIGHT_MAGENTA, VGA_YELLOW, VGA_WHITE,
};

static inline uint8_t vga_attr(uint8_t fg, uint8_t bg)
{
    return (uint8_t)(fg | (bg << 4));
}

void vga_init(void);                 /* очистка + включить мигающий курсор */
void vga_clear(void);
void vga_putc(char c);               /* \n — новая строка в колонку 0       */
void vga_write(const char *s);
void vga_set_attr(uint8_t attr);     /* атрибут для дальнейшего вывода      */
uint8_t vga_get_attr(void);          /* текущий атрибут (save/restore в klog) */
void vga_set_cursor(int x, int y);
void vga_erase_eol(void);               /* стереть до конца строки (ESC[K) */
int  vga_rows(void);                 /* клеток по вертикали (для PgUp/PgDn) */

/* --- «заморозка» экрана (Этап 27, GUI) -----------------------------------
 * GUI на время своей работы забирает пиксельный экран: vga_screen_freeze
 * гасит стрелку мыши, выделение, листание колесом и запирает fb-слой
 * (см. fb_freeze), а на выходе перерисовывает вид из живого состояния.
 * Экран «живёт» под заморозкой: вывод из ядра и serial идут как шли.
 * Возвращает 0, или -EBUSY, если экран уже заморожен другой задачей.
 * vga_screen_unfreeze_pid — снять заморозку, если она принадлежит pid:
 * ею пользовится task_exit, чтобы смерть GUI не оставила чёрный экран. */
int  vga_screen_freeze(int on, int owner_pid);
int  vga_screen_frozen_by(int pid);
int  vga_screen_frozen(void);
void vga_screen_unfreeze_pid(int pid);

/* --- история прокрутки (docs §14) ---------------------------------------
 * Строки, уехавшие вверх при скролле экрана, vga.c складывает в кольцевой
 * буфер истории. Смотреть её можно PgUp/PgDn (см. kbd.c) и колесом мыши —
 * vga_scroll_view и есть «смотреть»: lines > 0 — вверх в историю,
 * lines < 0 — вниз к живому выводу. Возвращает новый отступ
 * (0 = снова живой вывод). Любая новая строка вывода сама возвращает вид
 * к живому экрану — как в обычном терминале. */
int  vga_scroll_view(int lines);

/* --- указатель мыши (docs §14) ------------------------------------------
 * x/y — пиксели экрана (в текстовом режиме клетка считается 8×16),
 * buttons — бит0 ЛКМ, бит1 ПКМ, бит2 СКМ (просто рисуется «нажатой»). */
void vga_pointer(int x, int y, int buttons);
void vga_screen_px(int *w, int *h);  /* размер экрана в пикселях           */

/* --- выключатель «cursor» (systemconf cursor, docs §14.8) -----------------
 * Одно состояние на два эффекта: показ стрелки указателя и листание
 * истории колесиком (mouse.c сверяет с этим флагом; PgUp/PgDn с
 * КЛАВИАТУРЫ флаг не касается). Включён по умолчанию; выключение
 * сразу гасит стрелку, если она сейчас на экране. */
void vga_cursor_enable(int on);
int  vga_cursor_enabled(void);

/* --- выделение текста мышью (docs §14.9) --------------------------------
 * begin ставит якорь по нажатию ЛКМ, drag тянет конец, end заканчивает —
 * выделение остаётся на экране. x/y — пиксели (как у vga_pointer); внутри
 * координаты хранятся абсолютными, поэтому выделение переживает прокрутку.
 * Ctrl+C (kbd.c): vga_sel_has() → vga_sel_copy() → vga_sel_clear(). */
void vga_sel_begin(int x, int y);
void vga_sel_drag(int x, int y);
void vga_sel_end(void);
void vga_sel_clear(void);
int  vga_sel_has(void);                  /* 1 = есть непустое выделение     */
int  vga_sel_copy(char *buf, int max);   /* текст выделенного, возврат длина*/

#endif /* REDCATOS_VGA_H */
