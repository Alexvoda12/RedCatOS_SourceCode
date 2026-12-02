/* kbd.h — «ключи» навигационных клавиш для пользовательских программ.
 *
 * ЗЕРКАЛО kernel/include/kbd.h (два места = ABI): драйвер клавиатуры
 * кладёт в буфер коды 0x80..0x85 для стрелок и оконных сочетаний — выше
 * ASCII, чтобы сырой TTY и программа легко отличили их от символов.
 *
 * SIMPLIFIED: Home/End/PageUp не маппятся — их нет в шелле (нет курсора).
 */
#ifndef EDU_KBD_H
#define EDU_KBD_H

#define KBD_KEY_UP    0x80
#define KBD_KEY_DOWN  0x81
#define KBD_KEY_LEFT  0x82
#define KBD_KEY_RIGHT 0x83
#define KBD_KEY_ALT_TAB  0x84   /* Alt+Tab под GUI (Этап 35)               */
#define KBD_KEY_CTRL_ESC 0x85   /* Ctrl+Esc под GUI (Этап 35)              */
/* Этап 36: клавиши блокнота (только под замороженным GUI). */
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

#endif /* EDU_KBD_H */
