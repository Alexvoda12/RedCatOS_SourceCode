/* string.h — минимальные «libc-функции» для ядра.
 *
 * SIMPLIFIED: только то, что реально нужно на Этапах 3–6. Полноценная
 * libc появится в пользовательском пространстве на Этапе 8.
 *
 * Отдельно: gcc даже при -ffreestanding может сам порождать вызовы
 * memset/memcpy при инициализации больших структур — поэтому эти две
 * функции обязаны существовать в ядре в любом случае.
 */
#ifndef REDCATOS_STRING_H
#define REDCATOS_STRING_H

#include "types.h"

void  *memset(void *dst, int c, size_t n);
void  *memcpy(void *dst, const void *src, size_t n);
int    memcmp(const void *a, const void *b, size_t n);  /* Этап 13: MAC     */
void  *memmove(void *dst, const void *src, size_t n);  /* области могут пересекаться */
size_t strlen(const char *s);
int   strcmp(const char *a, const char *b);
int   strncmp(const char *a, const char *b, size_t n); /* Этап 11: /proc  */
char  *strcpy(char *dst, const char *src);  /* dst → dst (Этап 9: пути)   */
char  *strchr(const char *s, int c);        /* Этап 11: указатель или 0   */

#endif /* REDCATOS_STRING_H */
