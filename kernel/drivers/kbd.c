/* kbd.c — PS/2 клавиатура: IRQ1 → скан-коды set 1 → ASCII → кольцевой буфер.
 *
 * Путь одного нажатия:
 *   нажатие → контроллер поднимает IRQ1 → PIC → вектор 33 → isr.asm
 *   → irq_dispatch → kbd_irq(): читаем байт из порта 0x60 (это И есть
 *   «подтверждение» для контроллера — пока не прочитан, новых IRQ не будет)
 *   → kbd_handle_scancode(): состояние модификаторов + декодирование
 *   → кладём ASCII в кольцевой буфер → потребитель (TTY) заберёт пуллом.
 *
 * Кольцевой буфер — классический SPSC (single-producer/single-consumer):
 *   · производитель (IRQ1) меняет только `head`;
 *   · потребитель (поток ядра) — только `tail`;
 *   · на x86 запись байта атомарна, поэтому без cli обойдёмся;
 *   volatile обязателен, чтобы компилятор не «свёртывал» чтения индексов
 *   в цикле ожидания.
 *
 * Двухтабличная декодировка (base/shift) выбрана вместо вычислений:
 * в таблице видно каждую клавишу — учиться по коду проще, чем по формулам.
 *
 * Сочетания ядра (docs §14.9): Ctrl+C и Ctrl+V сюда, в TTY, не попадают.
 * Ctrl+C — копирование выделенного мышью, а если выделения нет —
 * прерывание foreground job; Ctrl+V — вставка буфера обмена в кольцевой
 * буфер (эквивалент набора руками). Остальные Ctrl+коды идут в TTY
 * штатно: канонический режим их отбрасывает, а шелл в raw игнорирует.
 */
#include "kbd.h"
#include "mouse.h"    /* мышиный байт из общего 8042 (бит 5 статуса) */
#include "vga.h"      /* PgUp/PgDn, выделение текста (§14, §14.9)     */
#include "tty.h"      /* IEDITKEYS: навигация — редактору (Этап 37) */
#include "task.h"     /* task_interrupt_job: Ctrl+C без выделения      */
#include "irq.h"
#include "pic.h"
#include "port.h"
#include "kprintf.h"
#include "kdb.h"

#define KBD_DATA_PORT 0x60
#define KBD_STAT_PORT 0x64
#define IRQ_KBD       1
#define VEC_KBD       (PIC_MASTER_OFFSET + IRQ_KBD)   /* 33 */

/* --- таблицы декодирования (скан-код set 1: make-коды 0x00..0x39) ---------- */
/* 0 — модификатор/клавиша без ASCII; значение читаем только при нажатии. */
static const char keymap[0x3A] = {
    0,   27,  '1', '2', '3', '4', '5', '6',   /* 00..07: ESC, цифры...      */
    '7', '8', '9', '0', '-', '=',  8,   9,     /* 08..0F: BS=8, TAB=9        */
    'q', 'w', 'e', 'r', 't', 'y', 'u', 'i',    /* 10..17                    */
    'o', 'p', '[', ']', 13,  0,  'a', 's',     /* 18..1F: ENTER=13, LCTRL=0  */
    'd', 'f', 'g', 'h', 'j', 'k', 'l', ';',    /* 20..27                    */
    '\'', '`', 0,  '\\', 'z', 'x', 'c', 'v',   /* 28..2F: LSHIFT=0           */
    'b', 'n', 'm', ',', '.', '/',  0,  '*',    /* 30..37: RSHIFT=0           */
    0,   ' ',                                  /* 38..39: LALT=0, SPACE      */
};

static const char shift_keymap[0x3A] = {
    0,   27,  '!', '@', '#', '$', '%', '^',
    '&', '*', '(', ')', '_', '+',  8,   9,
    'Q', 'W', 'E', 'R', 'T', 'Y', 'U', 'I',
    'O', 'P', '{', '}', 13,  0,  'A', 'S',
    'D', 'F', 'G', 'H', 'J', 'K', 'L', ':',
    '"', '~',  0,  '|', 'Z', 'X', 'C', 'V',
    'B', 'N', 'M', '<', '>', '?',  0,  '*',
    0,   ' ',
};

/* Make-коды модификаторов (release = 0x80 | code). */
#define SC_LCTRL  0x1D
#define SC_LSHIFT 0x2A
#define SC_RSHIFT 0x36
#define SC_LALT   0x38
#define SC_CAPS   0x3A
#define SC_EXTENDED 0xE0

/* --- состояние ------------------------------------------------------------ */
static volatile uint8_t ring[KBD_BUF_SIZE];
static volatile uint8_t head, tail;        /* head — IRQ, tail — поток */

static uint8_t mod_shift, mod_ctrl, mod_alt;
static uint8_t mod_win;
static uint8_t mod_caps;
static uint8_t lang_ru;
static uint8_t lang_latch_alt;
static uint8_t lang_latch_win;                   /* lock: переключается по нажатию */
static uint8_t e0_pending;                 /* ждём байт после 0xE0           */

/* --- IRQ1 (forward: нужен kbd_init, определён ниже) ------------------------ */
static void kbd_irq(struct irq_frame *f);

void kbd_clear_mods(void)
{
    mod_shift = mod_ctrl = mod_alt = 0;
    e0_pending = 0;
}

void kbd_init(void)
{
    irq_register(VEC_KBD, kbd_irq);
    pic_unmask(IRQ_KBD);        /* снимаем маску только после готовности
                                 * обработчика — иначе IRQ уйдёт в «пустоту» */
}

/* --- буфер --------------------------------------------------------------- */
int kbd_pending(void)
{
    return (int)((uint8_t)(head - tail) & (KBD_BUF_SIZE - 1));
}

int kbd_getc(void)
{
    if (head == tail)
        return -1;
    uint8_t c = ring[tail];
    tail = (uint8_t)((tail + 1) & (KBD_BUF_SIZE - 1));
    return c;
}

static void ring_put(uint8_t c)
{
    uint8_t next = (uint8_t)((head + 1) & (KBD_BUF_SIZE - 1));
    if (next == tail)
        return;                 /* переполнение: старые символы ценнее? Нет:
                                 * SIMPLIFIED: просто дропаем новый символ. */
    ring[head] = c;
    head = next;
}

/* --- буфер обмена консоли (Ctrl+C/Ctrl+V, docs §14.9) ---------------------
 * Один буфер на всю консоль: Ctrl+C (с выделением) кладёт сюда текст,
 * Ctrl+V раскладывает его обратно в кольцевой буфер — TTY и шелл получают
 * байты, как будто их набрали руками. Размер = буферу клавиатуры: вставка
 * обязана целиком поместиться в кольцо, иначе хвост потерялся бы. */
static char    clip[KBD_BUF_SIZE];
static int     clip_len;

/* --- модификаторы --------------------------------------------------------- */
static const uint16_t ru_map[0x3A] = {
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0x0439, 0x0446, 0x0443, 0x043A, 0x0435, 0x043D, 0x0433, 0x0448,
    0x0449, 0x0437, 0x0445, 0x044A, 0, 0, 0x0444, 0x044B,
    0x0432, 0x0430, 0x043F, 0x0440, 0x043E, 0x043B, 0x0434, 0x0436,
    0x044D, 0x0451, 0, 0x005C, 0x044F, 0x0447, 0x0441, 0x043C,
    0x0438, 0x0442, 0x044C, 0x0431, 0x044E, 0x002E, 0, 0, 0, 0x0020
};

static void ring_put_utf8(uint32_t cp)
{
    if (cp < 0x80) {
        ring_put((uint8_t)cp);
    } else if (cp < 0x800) {
        ring_put((uint8_t)(0xC0 | (cp >> 6)));
        ring_put((uint8_t)(0x80 | (cp & 0x3F)));
    } else {
        ring_put((uint8_t)(0xE0 | (cp >> 12)));
        ring_put((uint8_t)(0x80 | ((cp >> 6) & 0x3F)));
        ring_put((uint8_t)(0x80 | (cp & 0x3F)));
    }
}

static void mod_set(uint8_t code, int down)
{
    switch (code) {
    case SC_LCTRL:  mod_ctrl  = (uint8_t)down; break;
    case SC_LSHIFT:
    case SC_RSHIFT: mod_shift = (uint8_t)down; break;
    case SC_LALT:   mod_alt   = (uint8_t)down; break;
    case 0x5B:
    case 0x5C:      mod_win   = (uint8_t)down; break;
    case SC_CAPS:
        if (down)
            mod_caps ^= 1;      /* CapsLock переключается ТОЛЬКО по нажатию,
                                 * по отпусканию — никак (иначе щелчки). */
        break;
    default: break;
    }
}

/* --- декодирование -------------------------------------------------------- */
static char decode(uint8_t code)
{
    if (code >= sizeof(keymap))
        return 0;               /* цифровой блок/NumLock и прочее: SIMPLIFIED
                                 * не поддерживаем (ввод в TTY — основная
                                 * раскладка, это учебный проект). */

    char ch = mod_shift ? shift_keymap[code] : keymap[code];
    if (!ch)
        return 0;

    /* Регистр букв: CapsLock «переворачивает» только буквы и только когда
     * Shift НЕ зажат (shift XOR caps — ровно как в Windows/Linux). */
    int letter = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z');
    if (letter) {
        int upper = mod_caps ^ mod_shift;
        if (upper && ch >= 'a' && ch <= 'z') ch = (char)(ch - 'a' + 'A');
        if (!upper && ch >= 'A' && ch <= 'Z') ch = (char)(ch - 'A' + 'a');
    }

    /* Ctrl+буква → управляющий код 1..26 (Ctrl+C = 3, Ctrl+D = 4...).
     * От casing не зависит: нормализуем к нижнему регистру. */
    if (mod_ctrl && ch >= 'A' && ch <= 'Z') ch = (char)(ch - 'A' + 'a');
    if (mod_ctrl && ch >= 'a' && ch <= 'z') ch = (char)(ch - 'a' + 1);

    return ch;
}

/* --- разбор одного байта --------------------------------------------------- */
void kbd_handle_scancode(uint8_t sc, struct irq_frame *f)
{
    /* Префикс 0xE0: следующий байт — «расширенный» код (стрелки = E0 xx,
     * правые Ctrl/Alt = E0 1D / E0 38). Правые модификаторы складываем с
     * левыми (комбинации работают с любой стороны), а стрелки получают
     * ключи KBD_KEY_* — см. обработку `extended` ниже (Этап 9). */
    if (sc == SC_EXTENDED) {
        e0_pending = 1;
        return;
    }
    int extended = e0_pending;
    e0_pending = 0;

    uint8_t code = (uint8_t)(sc & 0x7F);
    int down = !(sc & 0x80);

    mod_set(code, down);
    if (!down) {
        if (!mod_shift || !mod_alt) lang_latch_alt = 0;
        if (!mod_win) lang_latch_win = 0;
        return;
    }

    if (vga_screen_frozen() && !mod_ctrl) {
        if (!mod_shift || !mod_alt) lang_latch_alt = 0;
        if (!mod_win) lang_latch_win = 0;
        int alt_toggle = 0;
        int win_toggle = 0;
        if (!lang_latch_alt && ((code == 0x38 && mod_shift) || ((code == 0x2A || code == 0x36) && mod_alt)))
            alt_toggle = 1;
        if (!lang_latch_win && code == 0x39 && mod_win)
            win_toggle = 1;
        if (alt_toggle || win_toggle) {
            lang_ru ^= 1;
            if (alt_toggle) lang_latch_alt = 1;
            if (win_toggle) lang_latch_win = 1;
            return;
        }
    }
     /* на отпускании символов не рождается */

    /* Ctrl+Alt+D — kernel debugger. Ловим ДО декодирования: с зажатым Ctrl
     * буква d превратилась бы в управляющий символ 4, и в буфер упал бы мусор.
     * f = NULL бывает в тестах — тогда просто дампим без кадра. */
    if (code == 0x20 /* 'd' */ && mod_ctrl && mod_alt) {
        kdb_enter(f, "Ctrl+Alt+D pressed");
        return;
    }

    /* Этап 35: оконные сочетания GUI. TTY не передаёт модификаторы, и
     * Alt+Tab не отличался бы от обычного Tab. Пока экран заморожен под
     * /bin/gui, кодируем их «ключами» выше ASCII (как стрелки): GUI
     * распознаёт их как переключатель окон и меню «Пуск». В ТЕКСТОВОЙ
     * консоли поведение прежнее — Tab и Esc как были. */
    if (vga_screen_frozen()) {
        if (code == 0x0F && mod_alt) {    /* Alt+Tab                        */
            ring_put(KBD_KEY_ALT_TAB);
            return;
        }
        if (code == 0x01 && mod_ctrl) {   /* Ctrl+Esc                       */
            ring_put(KBD_KEY_CTRL_ESC);
            return;
        }
    }

    /* Расширенные клавиши-навигация (Этап 9): E0 48/50/4B/4D → ключи
     * KBD_KEY_* (коды 0x80+). Стрелки нужны шеллу: вверх/вниз — история,
     * влево/вправо шелл пока игнорирует (курсора нет, SIMPLIFIED).
     * PgUp/PgDn (E0 49/51) шеллу не нужны, а вот консоли очень — они
     * прокручивают историю вывода (docs §14), поэтому клавиша уходит
     * прямо в экран и в буфер не попадает. Обрабатываем ТОЛЬКО нажатие:
     * отпускание E0 C9 и т.п. молчим.
     *
     * Этап 36: под замороженным GUI те же клавиши (и Home/End/Delete)
     * уходят в редактор; Shift-стрелки дают выделение, Ctrl-стрелки —
     * прыжок по словам. В текстовой консоли всё по-прежнему. */
    if (extended && down) {
        int key = -1;
        int gui = vga_screen_frozen();
        /* Этап 37: vim в текстовой консоли тоже получает Home/End/
         * PgUp/PgDn/Delete/Shift- и Ctrl-стрелки. Бит IEDITKEYS ставит
         * только он; шелл и остальные видят прежнюю консоль. */
        int special = gui || tty_editkeys();

        switch (code) {
        case 0x48:
            key = special && mod_shift ? KBD_KEY_SHIFT_UP : KBD_KEY_UP;
            break;
        case 0x50:
            key = special && mod_shift ? KBD_KEY_SHIFT_DOWN : KBD_KEY_DOWN;
            break;
        case 0x4B:
            if (special && mod_shift)
                key = KBD_KEY_SHIFT_LEFT;
            else if (special && mod_ctrl)
                key = KBD_KEY_CTRL_LEFT;
            else
                key = KBD_KEY_LEFT;
            break;
        case 0x4D:
            if (special && mod_shift)
                key = KBD_KEY_SHIFT_RIGHT;
            else if (special && mod_ctrl)
                key = KBD_KEY_CTRL_RIGHT;
            else
                key = KBD_KEY_RIGHT;
            break;
        case 0x47:                        /* Home                            */
            if (special) {
                if (mod_shift)
                    key = KBD_KEY_SHIFT_HOME;
                else if (mod_ctrl)
                    key = KBD_KEY_CTRL_HOME;
                else
                    key = KBD_KEY_HOME;
            }
            break;
        case 0x4F:                        /* End                             */
            if (special) {
                if (mod_shift)
                    key = KBD_KEY_SHIFT_END;
                else if (mod_ctrl)
                    key = KBD_KEY_CTRL_END;
                else
                    key = KBD_KEY_END;
            }
            break;
        case 0x53:                        /* Delete                          */
            if (special)
                key = KBD_KEY_DEL;
            break;
        case 0x49:                        /* Page Up                         */
            if (special) {
                key = KBD_KEY_PGUP;
                break;
            }
            vga_scroll_view(+vga_rows());
            return;
        case 0x51:                        /* Page Down                       */
            if (special) {
                key = KBD_KEY_PGDN;
                break;
            }
            vga_scroll_view(-vga_rows());
            return;
        default: break;
        }
        if (key >= 0) {
            ring_put((uint8_t)key);
            return;
        }
    }
    (void)extended;             /* правый Ctrl/Alt уже учтены в mod_set */

    if (vga_screen_frozen() && lang_ru && !mod_ctrl && code < 0x3A) {
        uint16_t cp = ru_map[code];
        if (cp) {
            if ((mod_shift ^ mod_caps) && cp >= 0x0430 && cp <= 0x044F)
                cp = (uint16_t)(cp - 0x0020);
            else if ((mod_shift ^ mod_caps) && cp == 0x0451)
                cp = 0x0401;
            ring_put_utf8(cp);
            return;
        }
    }

    char ch = decode(code);

    /* Сочетания ядра (§14.9) — дальше в TTY НЕ идут:
     *   Ctrl+C (код 3): есть выделение → копируем его в буфер обмена и
     *      снимаем выделение; выделения нет → прерываем foreground job
     *      (детей задачи, ждущей в waitpid — всю дочернюю команду);
     *   Ctrl+V (код 22): вставляем буфер обмена в кольцевой буфер,
     *      переводя '\n' в '\r' (так Enter понимают и канонический TTY,
     *      и raw-редактор шелла).
     *
     * ИСКЛЮЧЕНИЕ (Этап 32, GUI): пока экран заморожен /bin/gui
     * (vga_screen_freeze, Этап 27), консоли нет — и её сочетания не
     * наше дело: байты 3/22 кладём в кольцо как обычные данные. Их
     * единственный здесь читатель — сам gui (консольный sh стоит в
     * waitpid), у которого выделение живёт ПО ОКНАМ терминалов; gui сам
     * решает: непустое выделение окна → копирование, иначе байт уйдёт
     * в sh этого окна (прерывание по-прежнему на совести ядра — оно
     * теперь в цепочке кружком через gui). Консольный путь наверху
     * остаётся в точности прежним — тесты mouse-test/test-login не
     * должны заметить соседа. */
    if (mod_ctrl && ch == 3) {
        if (vga_screen_frozen() || tty_editkeys()) {
            ring_put((uint8_t)3);
            return;
        }
        if (vga_sel_has()) {
            clip_len = vga_sel_copy(clip, (int)sizeof(clip));
            vga_sel_clear();
        } else {
            task_interrupt_job();
        }
        return;
    }
    if (mod_ctrl && ch == 22) {
        if (vga_screen_frozen() || tty_editkeys()) {
            ring_put((uint8_t)22);
            return;
        }
        for (int i = 0; i < clip_len; i++) {
            char c = clip[i];
            ring_put((uint8_t)(c == '\n' ? '\r' : c));
        }
        return;
    }

    if (ch)
        ring_put((uint8_t)ch);
}

/* --- IRQ1 ------------------------------------------------------------------ */
static void kbd_irq(struct irq_frame *f)
{
    /* Порт 0x60 читаем ПЕРВЫМ действием: это ack для контроллера, иначе
     * он не поднимет следующее прерывание.
     *
     * Проверка 0x64 («байт есть») нужна против СПУРИКОВ: пока CPU стоял
     * в KDB (EOI не отправлен), PIC успел «запомнить» крайний фронт IRQ1.
     * После EOI придёт прерывание, а буфера уже нет — чтение 0x60 вернуло
     * бы ПРЕДЫДУЩИЙ байт (регистр данных 8042 его сохраняет), и скан-код
     * обработался бы во второй раз. С битом 0 статуса это исключено.
     *
     * Бит 5 статуса — «байт от мыши»: 8042 общий, и IRQ1 может прийти,
     * когда в буфере лежит мышиный байт (IRQ12 как раз выключен — см.
     * mouse.c). Без этой проверки 0x03/0xFB уехали бы в декодер как
     * скан-коды и «нажимали» бы несуществующие клавиши. */
    uint8_t st = inb(KBD_STAT_PORT);

    if (!(st & 0x01))
        return;
    uint8_t b = inb(KBD_DATA_PORT);

    if (st & 0x20) {
        mouse_handle_byte(b);
        return;
    }
    kbd_handle_scancode(b, f);
}
