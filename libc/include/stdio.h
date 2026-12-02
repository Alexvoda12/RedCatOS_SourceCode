/* stdio.h — вывод/ввод пользовательских программ.
 *
 * Всё уходит через системные вызовы write/read (libc/src/stdio.c).
 * stdout буферизуется ПОСТРОЧНО (см. шапку src/stdio.c): символы
 * складываются и одной записью уходят в ядро по '\n'. Печать без '\n'
 * (например, приглашение шелла) остаётся в буфере до flush() — вызовите
 * его сразу после вывода, если дальше пойдут прямые write(). stderr
 * не буферизуется (как в POSIX).
 */
#ifndef EDU_STDIO_H
#define EDU_STDIO_H

/* Поддерживаемые спецификаторы — как в ядерном kprintf (см. его шапку):
 * %s %c %d/%i %u %x/%X %p %%, ширина и нулевой флаг (%08x).
 * SIMPLIFIED: без %f, без ширины из '*', без 'll' (user-коду не нужно). */
int printf(const char *fmt, ...);          /* → fd 1 (stdout)               */
int fprintf(int fd, const char *fmt, ...); /* stderr = fd 2 — для ошибок    */

int  putchar(int c);                       /* один символ в stdout          */
int  puts(const char *s);                  /* строка + '\n'                 */
int  getchar(void);                        /* символ из stdin (над TTY —      *
                                            *  см. буфер в src/stdio.c)       */
void flush(void);                          /* сбросить stdout в ядро         *
                                            * (аналог fflush(stdout))        */

#endif /* EDU_STDIO_H */
