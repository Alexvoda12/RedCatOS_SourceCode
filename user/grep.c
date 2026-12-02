/* grep.c — найти строки, содержащие подстроку (Этап 10).
 *
 * Это первый наш инструмент, который работает как фильтр в конвейере
 * (cmd | grep ...): читает stdin пачками, режет на строки и сравнивает
 * каждую строку с образцом. Код возврата честный: 0 — нашли хоть одну
 * строку, 1 — не нашли. Именно на нём держится shell-идиома
 * «grep ... && echo found».
 *
 * SIMPLIFIED (сознательно, это учебник):
 *   · только фиксированная подстрока — регулярных выражений нет;
 *   · регистр значим, опций -i/-v/-n/-c нет;
 *   · строка длиннее буфера (512 байт) обрезается — хвост не ищем.
 * Техническая база — две маленькие вещи: strstr из libc и нарезка
 * потока на строки прямо по мере чтения (буфер строки живёт отдельно
 * от буфера куска, поэтому файл любого размера ложится в статику).
 */
#include "stdio.h"
#include "string.h"
#include "syscall.h"

static char line[512];
static char chunk[256];

/* Напечатать строку: с префиксом «имя:», если читаем файл (как настоящий
 * grep при нескольких файлах), без него — если stdin. */
static int emit(const char *line, const char *prefix)
{
    if (prefix)
        printf("%s:%s\n", prefix, line);
    else
        printf("%s\n", line);
    return 1;
}

static int grep_fd(int fd, const char *pat, const char *prefix, int *any)
{
    int lnlen = 0;
    int n;

    while ((n = read(fd, chunk, sizeof(chunk))) > 0) {
        for (int i = 0; i < n; i++) {
            char ch = chunk[i];

            if (ch == '\n') {
                line[lnlen] = '\0';
                if (strstr(line, pat))
                    *any += emit(line, prefix);
                lnlen = 0;
            } else if (lnlen < (int)sizeof(line) - 1) {
                line[lnlen++] = ch;
            }
            /* переполнение буфера строки: символ молча теряем (см. шапку) */
        }
    }
    if (lnlen > 0) {                     /* последняя строка без '\n'      */
        line[lnlen] = '\0';
        if (strstr(line, pat))
            *any += emit(line, prefix);
    }
    return n < 0 ? -1 : 0;
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(2, "usage: grep PATTERN [FILE...]\n");
        return 2;                        /* код 2 — «мусорный аргумент», как у GNU grep */
    }
    const char *pat = argv[1];
    int any = 0;

    if (argc == 2) {
        if (grep_fd(0, pat, NULL, &any) < 0)
            return 2;
    } else {
        for (int i = 2; i < argc; i++) {
            int fd = open(argv[i], O_RDONLY, 0);
            if (fd < 0) {
                fprintf(2, "grep: %s: No such file or directory\n", argv[i]);
                return 2;
            }
            if (grep_fd(fd, pat, argv[i], &any) < 0) {
                close(fd);
                return 2;
            }
            close(fd);
        }
    }
    return any ? 0 : 1;
}
