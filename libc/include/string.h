/* string.h — строковые/копирующие функции (реализация: libc/src/string.c).
 *
 * Это ровно тот набор, который нужен echo/cat/ls и shell'у; функций
 * «на все случаи» (strcat, strncmp, strnlen...) добавим по мере вызова
 * — каждая лишняя здесь когда-нибудь станет хвостом в strace. */
#ifndef EDU_STRING_H
#define EDU_STRING_H

#include "stddef.h"

size_t      strlen(const char *s);
int         strcmp(const char *a, const char *b);
/* Этап 13: strncmp нужен curl — сравнивать «HTTP/», "nameserver" и имена
 * заголовков с ограничением длины. Ровно strcmp, но с потолком: n байт
 * сошлись — вернём 0, даже если дальше строки различаются. */
int         strncmp(const char *a, const char *b, size_t n);
char       *strcpy(char *dst, const char *src);
char       *strchr(const char *s, int c);
/* Последнее вхождение символа (Этап 11: basename в ls). NULL — не найден. */
char       *strrchr(const char *s, int c);
/* Этап 10: подстрока для grep. NULL — не найдена (пустой needle считается
 * найденным в начале — как в POSIX). */
char       *strstr(const char *hay, const char *needle);
void       *memcpy(void *dst, const void *src, size_t n);
void       *memmove(void *dst, const void *src, size_t n);
void       *memset(void *dst, int c, size_t n);
/* Этап 14: memcmp нужен TLS/мини-DER — сверять OID, подпись и шифры
 * без остановки на нулевой байте (в отличие от strcmp). Как в POSIX:
 * <0, 0, >0 по первому различию; сравнение БЕЗ знака, как size_t. */
int         memcmp(const void *a, const void *b, size_t n);

/* Текст ошибки по её коду (коды — ENOENT, EIO, ... из <syscall.h>).
 *
 * Зачем: утилиты раньше писали «cannot open (error -2)», и оператор
 * должен был знать таблицу errno в уме. Настоящий coreutils пишет
 * «No such file or directory» — понятно и без цифры.
 *
 * Аргумент — ПОЛОЖИТЕЛЬНЫЙ код, как в POSIX. Системные вызовы возвращают
 * отрицательное (open вернул -ENOENT), поэтому из переменной-результата
 * берут обратный знак: strerror(-fd).
 * Возвращает статическую строку, освобождать не нужно.
 * TODO: покрыть не все 40 кодов, а только те, что реально возвращает
 * наше ядро; неизвестный код → "Unknown error". */
const char *strerror(int err);

#endif /* EDU_STRING_H */
