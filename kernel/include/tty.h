/* tty.h — слой TTY (терминальный драйвер): строка ввода + вывод.
 *
 * TTY стоит МЕЖДУ клавиатурой и приложением (на Этапе 7+ — между
 * процессом и консолью) и решает типовые задачи терминала:
 *   · канонический режим: символы копятся до Enter, как в Linux
 *     "canonical mode" (/dev/ttyS0 до ICANON);
 *   · эхо: то, что печатаешь, тут же видно (TTY_ECHO);
 *   · редактирование: Backspace стирает последний символ и на экране;
 *   · вывод: единая точка, куда пишут и ядро, и (позже) пользователь.
 *
 * МОДЕЛЬ «ПУЛЛ»: tty сам вытаскивает символы из kbd-буфера в своём
 * цикле ожидания. Никаких колбэков из IRQ — поэтому тут можно спать
 * (hlt) и не бояться реентерабельности.
 *
 * SIMPLIFIED (TODO Этап 7): одна глобальная строка на всю систему —
 * очередь строк и привязка к процессу появятся с виртуальными консолями.
 */
#ifndef REDCATOS_TTY_H
#define REDCATOS_TTY_H

#include "types.h"

#define TTY_LINE_MAX 128

/* --- termios: состояние терминала (Этап 9, ioctl TCGETS/TCSETS) -----------
 *
 * Зеркало Linux i386 struct termios (4×tcflag_t + c_line + c_cc[19] = 36
 * байт): раскладка — ABI, копия лежит в libc/include/termios.h. Мы
 * честно храним все поля, но ПОНИМАЕМ только c_lflag.ICANON/ECHO —
 * остальное SIMPLIFIED (приняли — и молча игнорируем).
 *
 * ICANON включён (по умолчанию, как в Linux): ввод строками, редактирова-
 * ние в ядре. Шелл Этапа 9 выключает его через TCSETS — и с этого момента
 * read(0) отдаёт сырые байты, а эхо/история живут в пользовательском
 * пространстве (ровно как bash + libreadline). */
#define NCCS 19
struct termios {
    uint32_t c_iflag;
    uint32_t c_oflag;
    uint32_t c_cflag;
    uint32_t c_lflag;
    uint8_t  c_line;
    uint8_t  c_cc[NCCS];
};                              /* 36 байт, без выравнивающих полей */

/* Команды ioctl и флаги c_lflag — настоящие числа i386 Linux. */
#define TCGETS 0x5401
#define TCSETS 0x5402
#define ICANON 0x00000002u       /* 0000002: построчный режим              */
#define ECHO   0x00000008u       /* 0000010: эхо ввода                    */
/* Этап 37: «редактору нужны навигационные клавиши». СВОЙ бит (в Linux
 * такого нет): пока он включён, kbd.c отдаёт Home/End/Delete/PgUp/PgDn
 * и Shift/Ctrl-стрелки приложению, а не прокручивает консоль. Vim ставит
 * его вместе с raw-режимом и снимает при выходе; шелл и остальные
 * программы его не трогают — их поведение не меняется. */
#define IEDITKEYS 0x00010000u

/* Выключатель консольных фич «cursor» (systemconf cursor, docs §14.8):
 * показ стрелки мыши + листание истории колесиком — разом, одним
 * флагом. СВОЙ номер: Linux такого ioctl нет, в диапазон 0x54xx
 * (настоящие tty-числа) не заходим. Аргумент: CURSOR_OFF/CURSOR_ON —
 * переключить, CURSOR_GET — спросить (возврат = 0/1).
 * ЗЕРКАЛО: libc/include/termios.h. */
#define KIOCCURSOR 0x4353
#define CURSOR_OFF 0
#define CURSOR_ON  1
#define CURSOR_GET 2

/* «Экран занят GUI» (Этап 27, /bin/gui): GUI_ON — заморозить консоль
 * (пиксельный слой + стрелка/выделение/колесо) под этой задачей, GUI_OFF —
 * вернуть, GUI_GET — спросить (возврат = 0/1). Заморозка «своего» pid
 * идемпотентна; чужая → -EBUSY. Смерть владельца снимает её сама
 * (task_exit → vga_screen_unfreeze_pid). ЗЕРКАЛО: libc/include/termios.h. */
#define KIOCGUI  0x4354
#define GUI_OFF  0
#define GUI_ON   1
#define GUI_GET  2

void tty_init(void);

void tty_putc(char c);              /* вывод 1 символа (VGA + COM1)      */
void tty_write(const char *s);      /* вывод строки                      */

/* Блокирующее чтение строки без завершающего '\n' (как gets в обратку).
 * Спит через hlt, пока IRQ клавиатуры не наполнит строку Enter'ом.
 * Возвращает длину. buf заполняется всегда (можно вызывать в цикле). */
int  tty_readline(char *buf, size_t max);

/* --- режимы (Этап 9) ------------------------------------------------------ */
int  tty_canonical(void);           /* сейчас ICANON? (sys_read выбирает)  */
void tty_get_termios(struct termios *out);
void tty_set_termios(const struct termios *in);
int  tty_editkeys(void);            /* IEDITKEYS: навигация — приложению */

/* Сырое чтение ОДНОГО байта (raw-режим): без эха и монтажа строки.
 * Возвращает число прочитанных байт (0..1). Блокируется до ввода. */
int  tty_readc(char *buf, size_t max);

#endif /* REDCATOS_TTY_H */
