/* tty.c — терминальный драйвер: строка ввода, эхо, вывод.
 *
 * ДВА режима (переключает ioctl TCSETS, см. termios ниже):
 *   · канонический (по умолчанию): символы копятся до Enter, Backspace
 *     стирает, эхо — тут же; ровно то, что делал TTY с Этапа 5;
 *   · сырой (raw): tty_readc отдаёт байты как есть — эхо, история и
 *     редактирование строки целиком уходят в пользовательское простран-
 *     ство (shell Этапа 9 играет роль libreadline).
 *
 * МОДЕЛЬ «ПУЛЛ»: tty сам вытаскивает символы из kbd-буфера в своём
 * цикле ожидания. Никаких колбэков из IRQ — поэтому тут можно спать
 * (hlt) и не бояться реентерабельности.
 *
 * SIMPLIFIED: одна глобальная строка и один termios на всю систему —
 * очередь строк и виртуальные консоли появятся с /proc (Этап 11).
 *
 * ЦВЕТ (RedCatOS): tty разбирает ещё и SGR-последовательности
 * ESC[...m и ведёт атрибут VGA — см. ansi_apply/sgr_apply ниже. Поэтому
 * в программе можно писать «\033[1;31mкрасный\033[0m», и это одинаково
 * отработает и на мониторе (VGA), и в серийном логе (COM1).
 */
#include "tty.h"
#include "kbd.h"
#include "kprintf.h"
#include "irq.h"
#include "task.h"
#include "vga.h"      /* vga_clear/vga_set_cursor/vga_erase_eol: ANSI (Этап 10) */
#include "serial.h"   /* serial_putc: escape уходят только в COM1            */

static char line[TTY_LINE_MAX];
static size_t line_len;
static int line_ready;          /* Enter получен → строка закончена */

/* Состояние разбора ANSI-escape (Этап 10, см. tty_putc ниже):
 * 0 — обычный вывод, 1 — увидели ESC, 2 — внутри CSI «ESC [ ...». */
static int esc;
static int esc_par;             /* накопленный числовой параметр         */
/* CSI допускает несколько параметров через «;» — для цвета это основа:
 * ESC [ 1 ; 31 m = «жирный красный». Храним до CSI_MAX_PAR штук. */
#define CSI_MAX_PAR 4
static int esc_pars[CSI_MAX_PAR];
static int esc_npar;

/* Цвет текста (ANSI SGR). Храним как атрибут VGA: fg — младшая тетрада,
 * bg — старшая (совпадение не случайно: VGA-цветы и ANSI заведены одни
 * и те же, см. enum vga_color). bold — отдельно: в текстовом режиме
 * «жирность» это просто +8 к цвету текста (7 → 15 и т.п.). */
static int sgr_fg = 7;          /* VGA_LIGHT_GREY — как в терминале       */
static int sgr_bg = 0;          /* VGA_BLACK                               */
static int sgr_bold;

/* Яркие (bright) ANSI-цвета 90..97 → их VGA-эквиваленты. Порядок НЕ
 * совпадает с «базовый + 8»: ANSI 91 = яркий красный, а VGA-9 — голубой,
 * настоящий яркий красный — VGA-12. Поэтому таблица, а не арифметика. */
static const uint8_t sgr_bright[8] = { 8, 12, 10, 14, 9, 13, 11, 15 };

/* Обычные ANSI-цвета 30..37 (и фоны 40..47) → номера VGA. Тут тоже нужна
 * таблица: ANSI идёт «чёрный, красный, зелёный, жёлтый, синий, ...», а
 * VGA — «чёрный, СИНИЙ, зелёный, циан, КРАСНЫЙ, ...», то есть позиции
 * не совпадают (красный: ANSI 31 — это VGA 4, а не 1). Жёлтый 33 уходит
 * в VGA-6 (brown) — в текстовом режиме VGA он отображается жёлтым. */
static const uint8_t sgr_base[8] = { 0, 4, 2, 6, 1, 5, 3, 7 };

/* Состояние терминала (Этап 9): по умолчанию — как в Linux, канонический
 * режим с эхом. Переключается шеллом через ioctl(TCSETS); хранится глобально
 * (один терминал на систему — SIMPLIFIED: виртуальные консоли появятся
 * вместе с /proc, Этап 11). */
static struct termios term = {
    .c_iflag = 0,
    .c_oflag = 0,
    .c_cflag = 0,
    .c_lflag = ICANON | ECHO,
    .c_line  = 0,
    .c_cc    = {0},
};

int  tty_canonical(void) { return (term.c_lflag & ICANON) != 0; }
int  tty_editkeys(void)  { return (term.c_lflag & IEDITKEYS) != 0; }

void tty_get_termios(struct termios *out) { *out = term; }

void tty_set_termios(const struct termios *in)
{
    /* SIMPLIFIED: берём только c_lflag.ICANON/ECHO/IEDITKEYS — единственные
     * биты, которые TTY реально умеет. VMIN/VTIME/брейки принимаем и
     * игнорим. IEDITKEYS (Этап 37) — не режим TTY, а просьба к kbd.c
     * отдавать навигационные клавиши читателю, а не прокручивать экран. */
    term.c_lflag = in->c_lflag & (ICANON | ECHO | IEDITKEYS);
}

void tty_init(void)
{
    line_len = 0;
    line_ready = 0;
    esc = 0;
    esc_par = 0;
    esc_npar = 0;
    sgr_fg = 7;                          /* как в настоящем терминале       */
    sgr_bg = 0;
    sgr_bold = 0;
    vga_set_attr(vga_attr(7, 0));        /* и синхронно — на стороне VGA     */
}

/* --- ANSI-последовательности (Этап 10; цвет — SGR) -------------------------
 *
 * Терминальный протокол — это ДОГОВОРЕННОСТЬ между программой и
 * отображающей стороной: ESC [ параметры буква. VGA-режим escape не
 * понимает (там просто клетки), поэтому разбираем их здесь сами и
 * сводим к двум действиям: «поменять курсор/экран» и «поменять цвет».
 *
 *   ESC [ 2 J   — стереть весь экран, курсор в угол   (команда «clear»)
 *   ESC [ H     — курсор в левый верний угол
 *   ESC [ K     — стереть от курсора до конца строки
 *   ESC [ ... m — SGR: цвет и «жирность» текста (список ниже)
 *
 * SGR-параметры (пары «1;31» — можно склеивать через «;»):
 *   0        сброс;  1 — bold;   22 — обычный вес
 *   30..37   цвет текста;  39 — цвет по умолчанию
 *   40..47   цвет фона;    49 — фон по умолчанию
 *   90..97   яркий текст;  100..107 — яркий фон
 * SIMPLIFIED: 256-цветной режим (38;5;n) не поддержан — у нас 16 цветов
 * и этого хватает; незнакомая команда просто игнорируется.
 *
 * Остальное не реализовано и проглатывается молча — иначе незнакомая
 * последовательность вывалилась бы на экран набором символов.
 * SIMPLIFIED: параметры позиции (ESC[<строка>;<столбец>H) игнорируются.
 *
 * В COM1 байты уходят ЦЕЛИКОМ: головной терминал в тестах — это
 * последовательный порт, и именно он должен увидеть escape как есть. */
static void sgr_apply(int p)
{
    if (p == 0) {                          /* полный сброс                   */
        sgr_fg = 7; sgr_bg = 0; sgr_bold = 0;
        return;
    }
    if (p == 1) { sgr_bold = 1; return; }  /* bold: на VGA = цвет текста + 8 */
    if (p == 22) { sgr_bold = 0; return; }
    if (p >= 30 && p <= 37) { sgr_fg = sgr_base[p - 30]; return; }
    if (p == 39) { sgr_fg = 7; return; }
    if (p >= 40 && p <= 47) { sgr_bg = sgr_base[p - 40]; return; }
    if (p == 49) { sgr_bg = 0; return; }
    if (p >= 90 && p <= 97) { sgr_fg = sgr_bright[p - 90]; return; }
    if (p >= 100 && p <= 107) { sgr_bg = sgr_bright[p - 100]; return; }
    /* прочее (в т.ч. 38/48) — молча пропускаем, как и неизвестные команды */
}

static void ansi_apply(char c, const int *par, int npar)
{
    switch (c) {
    case 'J':                            /* ED: стереть дисплей             */
        if (npar > 0 && par[0] == 2)
            vga_clear();                 /* vga_clear сам ставит курсор в 0 */
        return;
    case 'H':                            /* CUP: курсор в строку;столбец    */
    case 'f': {
        /* Эта правка — вся необходимая «графика» для экранного редактора
         * (Этап 17, /bin/vim): раньше параметры позиции ИГНОРИРОВАЛИСЬ и
         * курсор можно было увезти только в угол, то есть полноэкранных
         * программ в системе не могло существовать в принципе. CUP —
         * 1-based, как в ANSI; координаты ограничит сам vga_set_cursor. */
        int row = (npar > 0 && par[0] > 0) ? par[0] : 1;
        int col = (npar > 1 && par[1] > 0) ? par[1] : 1;

        vga_set_cursor(col - 1, row - 1);
        return;
    }
    case 'K':                            /* EL: стереть до конца строки     */
        vga_erase_eol();
        return;
    case 'm':                            /* SGR: цвет/вес текста            */
        for (int i = 0; i < npar; i++)
            sgr_apply(par[i]);
        /* Атрибут — глобальный для VGA: его же подхватит kputc (логи ядра).
         * Поэтому каждая строка с цветом обязана заканчиваться ESC[0m —
         * иначе покрасится всё, что напечатано после. */
        vga_set_attr(vga_attr((uint8_t)(sgr_fg | (sgr_bold ? 8 : 0)),
                              (uint8_t)sgr_bg));
        return;
    default:
        return;                          /* неизвестная команда — пропуск   */
    }
}

void tty_putc(char c)
{
    if (esc) {
        serial_putc(c);                  /* внутри escape — только в COM1   */
        if (esc == 1) {                  /* предыдущий байт был ESC         */
            if (c == '[') {
                esc = 2;
                esc_par = 0;
                esc_npar = 0;            /* новый CSI — список параметров пуст */
            } else {
                esc = 0;
                vga_putc(c);             /* не CSI — символ обычный         */
            }
            return;
        }
        if (c >= '0' && c <= '9') {      /* накопление текущего параметра   */
            esc_par = esc_par * 10 + (c - '0');
            return;
        }
        if (c == ';') {                  /* параметр закончен — в запас     */
            if (esc_npar < CSI_MAX_PAR)
                esc_pars[esc_npar++] = esc_par;
            esc_par = 0;
            return;
        }
        if (c == '?' || c == ' ')
            return;                      /* SIMPLIFIED: чужие байты — мимо  */
        esc = 0;
        /* Буква закрыла последовательность: дописываем текущий параметр,
         * чтобы ESC[2J дала 2, а ESC[m — ноль (= сброс цвета). */
        if (esc_npar < CSI_MAX_PAR)
            esc_pars[esc_npar++] = esc_par;
        ansi_apply(c, esc_pars, esc_npar);
        return;
    }

    if (c == 0x1B) {                     /* ESC: в VGA и так не попадёт     */
        esc = 1;
        kputc(c);
        return;
    }
    kputc(c);                           /* VGA + COM1 из kprintf.c */
}

void tty_write(const char *s)
{
    while (*s)
        tty_putc(*s++);
}

/* Обработка одного символа из клавиатуры (эхо + монтаж строки). */
static void tty_consume(char c)
{
    if (c == '\r') {                        /* Enter (контроллер шлёт \r) */
        if (term.c_lflag & ECHO)
            tty_putc('\n');                 /* перевод строки и на экран */
        line_ready = 1;
        return;
    }

    if (c == 8) {                           /* Backspace */
        if (line_len > 0) {
            line_len--;
            if (term.c_lflag & ECHO) {
                /* \b — шаг назад, пробел — затереть глиф, \b — вернуться:
                 * классическая «стирающая тройка» терминальных редакторов. */
                tty_putc('\b');
                tty_putc(' ');
                tty_putc('\b');
            }
        }
        return;
    }

    if (c < 32 || c > 126)
        return;                             /* управляющие/мусор: не печатаем */

    if (line_len >= TTY_LINE_MAX - 1)
        return;                             /* строка полна: дропаем (SIMPLIFIED
                                             * — в Linux здесь бип и игнор) */

    line[line_len++] = c;
    if (term.c_lflag & ECHO)
        tty_putc(c);
}

int tty_readline(char *buf, size_t max)
{
    line_len = 0;
    line_ready = 0;

    for (;;) {
        int c;
        while ((c = kbd_getc()) >= 0)       /* выкачиваем всё накопленное */
            tty_consume((char)c);

        if (line_ready)
            break;

        /* Прерван (Ctrl+C, §14.9)? Умираем, не дожидаясь ввода. */
        if (sched_active() && task_current()->killed)
            task_exit(TASK_EXIT_INTERRUPTED);

        /* Планировщик есть — уступаем очередь, пока ввода нет: задача,
         * сидящая в ожидании строки, не должна держать CPU (иначе готовые
         * процессы ждали бы, пока пользователь нажмёт Enter). До Этапа 7
         * sched_active() == 0, и код шёл привычным hlt-путём. */
        if (sched_active())
            sched_yield();
        __asm__ volatile("hlt");            /* спим до любого IRQ */
    }

    /* Копируем в буфер вызывающего, гарантируя завершающий нуль. */
    size_t n = line_len;
    if (n >= max)
        n = max > 0 ? max - 1 : 0;
    for (size_t i = 0; i < n; i++)
        buf[i] = line[i];
    if (max > 0)
        buf[n] = '\0';
    return (int)n;
}

/* Сырое чтение (raw-режим, Этап 9): один байт как есть — без эха, без
 * монтажа строки, без фильтрации (стрелки сюда приходят кодами 0x80+,
 * и шелл различает их сам). Ожидание — тот же hlt/yield, что в readline. */
int tty_readc(char *buf, size_t max)
{
    if (max == 0)
        return 0;
    for (;;) {
        int c = kbd_getc();
        if (c >= 0) {
            buf[0] = (char)c;
            return 1;
        }
        /* Прерван (Ctrl+C, §14.9)? Умираем, не дожидаясь ввода. */
        if (sched_active() && task_current()->killed)
            task_exit(TASK_EXIT_INTERRUPTED);
        if (sched_active())
            sched_yield();
        __asm__ volatile("hlt");
    }
}
