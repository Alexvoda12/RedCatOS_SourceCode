/* yes.c — бесконечно печатать строку (Этап 10).
 *
 * Классический «стресс-тест наоборот»: самая простая программа, которая
 * никогда не завершается сама. В наших тестах она пригодится для
 * проверки pipe'ов и для Ctrl+C — убить её может только сигнал или
 * остановка виртуальной машины.
 *
 * SIMPLIFIED: сигналов нет, так что остановить yes изнутри системы
 * пока нечем — рабочий сценарий: yes | head.
 */
#include "stdio.h"
#include "string.h"
#include "syscall.h"

int main(int argc, char **argv)
{
    char line[256];
    size_t len = 0;

    if (argc < 2) {
        strcpy(line, "y");               /* без аргументов — классическое «y» */
        len = 1;
    } else {
        /* Склеиваем argv в одну строку: «yes a b c» печатает «a b c». */
        for (int i = 1; i < argc && len + strlen(argv[i]) + 2 < sizeof(line); i++) {
            if (i > 1)
                line[len++] = ' ';
            strcpy(line + len, argv[i]);
            len += strlen(argv[i]);
        }
        line[len++] = '\n';
    }

    for (;;) {
        /* Как настоящий yes: умираем, когда пайп закрылся (readers == 0 →
         * ядро вернёт -EPIPE). Без этой проверки «yes | head» вис бы
         * вечно — никто ведь не отменяет бесконечный цикл сам по себе. */
        if (write(1, line, len) < 0)
            return 1;
    }
}
