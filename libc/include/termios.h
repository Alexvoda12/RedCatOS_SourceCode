/* termios.h — состояние терминала для пользовательских программ.
 *
 * ЗЕРКАЛО kernel/include/tty.h (два места = ABI, как linux_dirent в
 * Этапе 8): структура 36 байт (4×tcflag_t + c_line + c_cc[19]), команды
 * TCGETS/TCSETS и флаги c_lflag — настоящие числа i386 Linux.
 *
 * Как переключить режим (так делает sh Этапа 9):
 *
 *     struct termios t;
 *     ioctl(0, TCGETS, &t);        // спросить текущий
 *     t.c_lflag = 0;               // выключить ICANON и ECHO
 *     ioctl(0, TCSETS, &t);        // переключиться в raw
 *
 * После этого read(0) отдаёт сырые байты (Enter — '\r', Backspace — 8,
 * стрелки — 0x80..0x83), а строку, её эхо и историю рисует сама
 * программа — ровно как bash поверх libreadline.
 *
 * SIMPLIFIED: ядро понимает только c_lflag.ICANON/ECHO; прочие поля
 * хранятся молча (VMIN/VTIME, брейки не реализованы).
 */
#ifndef EDU_TERMIOS_H
#define EDU_TERMIOS_H

#define NCCS 19
struct termios {
    unsigned int   c_iflag;
    unsigned int   c_oflag;
    unsigned int   c_cflag;
    unsigned int   c_lflag;
    unsigned char  c_line;
    unsigned char  c_cc[NCCS];
};                              /* 36 байт — как в kernel/include/tty.h */

#define TCGETS 0x5401
#define TCSETS 0x5402
#define ICANON 0x00000002u       /* 0000002: построчный ввод             */
#define ECHO   0x00000008u       /* 0000010: эхо ввода                   */
/* Этап 37: навигационные клавиши — приложению (см. kernel/include/tty.h).
 * Ставит только полноэкранный редактор vim; шелл этот бит не включает. */
#define IEDITKEYS 0x00010000u

/* Выключатель «cursor» (systemconf cursor): показ стрелки мыши и
 * листание истории колесиком — разом. СВОЙ номер (не Linux);
 * ЗЕРКАЛО kernel/include/tty.h — аргументы и число обязаны совпадать. */
#define KIOCCURSOR 0x4353
#define CURSOR_OFF 0
#define CURSOR_ON  1
#define CURSOR_GET 2

/* «Экран занят GUI» (Этап 27, /bin/gui): GUI_ON — заморозить консоль
 * (пиксельный слой + стрелка/выделение/колесо) под этой задачей, GUI_OFF —
 * вернуть, GUI_GET — спросить (возврат = 0/1). Заморозка «своего» pid
 * повторно — не ошибка; чужой уже заморожен → −EBUSY. СВОЙ номер (не
 * Linux); ЗЕРКАЛО kernel/include/tty.h — аргументы и число обязаны
 * совпадать. */
#define KIOCGUI 0x4354
#define GUI_OFF 0
#define GUI_ON  1
#define GUI_GET 2

#endif /* EDU_TERMIOS_H */
