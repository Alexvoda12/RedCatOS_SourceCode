/* kbd.h — драйвер PS/2 клавиатуры (IRQ1, скан-коды set 1).
 *
 * Назначение слоя: из сырых байтов контроллера (порт 0x60) получить
 * ASCII-символы в кольцевом буфере. Потребитель (TTY, Этап 5) вытягивает
 * их вызовом kbd_getc() — МОДЕЛЬ «ПУЛЛ», а не «пуш» через колбэки:
 *   · проще: нет реентерабельности и стека коллбеков;
 *   · на Этапе 7 планировщик сможет спокойно блокировать задачу,
 *     пока в буфере пусто (hlt или sleep-список).
 *
 * Скан-коды set 1 — то, что шлёт контроллер 8042/AT по умолчанию
 * (и QEMU). Код 0x80|make = «клавиша отпущена»; 0xE0 — префикс
 * расширенных клавиш (стрелки, правые Ctrl/Alt).
 *
 * Ctrl+Alt+D → kernel debugger (kdb_enter): обещание из ТЗ. Дамп
 * регистров делает KDB, драйвер лишь распознаёт комбинацию.
 */
#ifndef REDCATOS_KBD_H
#define REDCATOS_KBD_H

#include "types.h"

struct irq_frame;   /* fwd — полный кадр определён в irq.h (нужен KDB) */

#define KBD_BUF_SIZE 128   /* степень двойки — индексы (& (SIZE-1)) */

/* «Ключи» навигационных клавиш (Этап 9): выше ASCII, чтобы TTY и шелл
 * отличали их от символов, не вводя отдельный канал. Коды — ABI между
 * kbd.c и libc/include/kbd.h (два места!). Home/End в буфер не маппим
 * (SIMPLIFIED), а PageUp/PageDown ещё на уровне скан-кодов уходят в
 * прокрутку истории консоли — см. kbd.c и docs §14. */
#define KBD_KEY_UP    0x80
#define KBD_KEY_DOWN  0x81
#define KBD_KEY_LEFT  0x82
#define KBD_KEY_RIGHT 0x83
/* Этап 35: «оконные» клавиши GUI (kbd.c отдаёт их только при замороженном
 * экране, т.е. под /bin/gui). В текстовой консоли Alt+Tab/Ctrl+Esc не
 * перехватываются. Коды — ABI между kbd.c и libc/include/kbd.h. */
#define KBD_KEY_ALT_TAB  0x84
#define KBD_KEY_CTRL_ESC 0x85
/* Этап 36: клавиши «Блокнота». Тоже только под замороженным GUI: Home/
 * End/PgUp/PgDn/Delete и Shift+стрелки нужны текстовому редактору, а в
 * текстовой консоли их прежнее поведение не меняется (PgUp/PgDn листают
 * историю, остальные игнорируются). */
#define KBD_KEY_HOME       0x86
#define KBD_KEY_END        0x87
#define KBD_KEY_PGUP       0x88
#define KBD_KEY_PGDN       0x89
#define KBD_KEY_DEL        0x8A
#define KBD_KEY_SHIFT_UP   0x8B
#define KBD_KEY_SHIFT_DOWN 0x8C
#define KBD_KEY_SHIFT_LEFT 0x8D
#define KBD_KEY_SHIFT_RIGHT 0x8E
#define KBD_KEY_SHIFT_HOME 0x8F
#define KBD_KEY_SHIFT_END  0x90
#define KBD_KEY_CTRL_LEFT  0x91
#define KBD_KEY_CTRL_RIGHT 0x92
#define KBD_KEY_CTRL_HOME  0x93
#define KBD_KEY_CTRL_END   0x94

void kbd_init(void);       /* регистрация IRQ1 + снятие маски PIC      */
int  kbd_getc(void);       /* следующий ASCII-символ или -1 (неблок.)  */
int  kbd_pending(void);    /* сколько символов в буфере                 */

/* Сбросить Shift/Ctrl/Alt в «отпущено». Вызывает KDB после паузы: пока
 * отладчик стоял, байты отпусканий могли потеряться в буфере 8042 —
 * без сброса модификатор «залип» бы до перезагрузки. CapsLock не трогаем
 * (это lock-состояние, его потеря была бы заметна). */
void kbd_clear_mods(void);

/* Разбор одного скан-кода. Вызывается из IRQ1-обработчика, а в тестах —
 * напрямую (симуляция нажатий без реального железа; f = NULL). */
void kbd_handle_scancode(uint8_t sc, struct irq_frame *f);

#endif /* REDCATOS_KBD_H */
