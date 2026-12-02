/* sleep.c — подождать N секунд (Этап 10).
 *
 * Здесь впервые видна настоящая многозадачность «без холостого хода»:
 * sleep НЕ крутит цикл, а уходит в ядро через nanosleep, ядро помечает
 * задачу BLOCKED с дедлайном в jiffies, и планировщик просто перестаёт
 * её выбирать до срабатывания IRQ0 (sched_wake_timers). То есть в
 * секунду «спящего» шелла процессор занимается другими задачами.
 */
#include "stdio.h"
#include "stdlib.h"
#include "syscall.h"

/* Разбор положительного числа руками: в libc нет atoi (см. stdlib.h —
 * лишних функций в библиотеке не заводим, пока они никому не нужны). */
static int parse_sec(const char *s, unsigned *out)
{
    unsigned v = 0;

    if (!*s)
        return -1;
    for (; *s; s++) {
        if (*s < '0' || *s > '9')
            return -1;
        v = v * 10u + (unsigned)(*s - '0');
        if (v > 86400u)                  /* сутки — разумный предел */
            return -1;
    }
    *out = v;
    return 0;
}

int main(int argc, char **argv)
{
    unsigned sec;

    if (argc < 2) {
        fprintf(2, "usage: sleep SECONDS\n");
        return 1;
    }
    if (parse_sec(argv[1], &sec) < 0) {
        fprintf(2, "sleep: invalid time interval '%s'\n", argv[1]);
        return 1;
    }

    /* Возврат 0 = доспали до конца; >0 = неисполненное время (Linux
     * делает так же; сигналов у нас нет, поэтому >0 не встречается). */
    return sleep(sec) != 0;
}
