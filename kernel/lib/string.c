/* string.c — минимальные строковые функции ядра.
 *
 * SIMPLIFIED: только потребности Этапов 3–6. Полноценные версии — в libc
 * пользовательского пространства (Этап 8), туда добавятся snprintf, malloc
 * и всё остальное.
 *
 * Отметим реализацию memset «в лоб»: gcc при -ffreestanding умеет сам
 * ГЕНЕРИРОВАТЬ вызовы memset/memcpy (например, для обнуления больших
 * структур) — без этих функций ядро не соберётся на link-стадии.
 */
#include "string.h"

void *memset(void *dst, int c, size_t n)
{
    unsigned char *p = dst;
    while (n--)
        *p++ = (unsigned char)c;
    return dst;
}

void *memcpy(void *dst, const void *src, size_t n)
{
    unsigned char *d = dst;
    const unsigned char *s = src;

    /* Копируем побайтово: проще и всегда корректно.
     * TODO: dword-версия для скорости — на этапе, когда станет важно. */
    while (n--)
        *d++ = *s++;
    return dst;
}

void *memmove(void *dst, const void *src, size_t n)
{
    unsigned char *d = dst;
    const unsigned char *s = src;

    /* Отличие от memcpy: области МОГУТ пересекаться (скроллинг VGA-буфера
     * сдвигает строки вверх — как раз такой случай). Копируем в направлении,
     * которое не затирает ещё не прочитанные данные:
     *   dst < src  → вперёд;  dst > src → назад. */
    if (d < s) {
        while (n--)
            *d++ = *s++;
    } else if (d > s) {
        d += n;
        s += n;
        while (n--)
            *--d = *--s;
    }
    return dst;
}

/* memcmp — сравнение байтов (Этап 13: проверка MAC-адреса в кадре).
 * Возвращает как POSIX: <0 / 0 / >0. Как и strcmp, он сравнивает как
 * БАЙТЫ (знаковое расширение до int), а не как беззнаковые числа —
 * иначе 0xFF «побеждал бы» 0x01, а для адресов это несущественно. */
int memcmp(const void *a, const void *b, size_t n)
{
    const uint8_t *pa = a, *pb = b;

    for (; n--; pa++, pb++)
        if (*pa != *pb)
            return (int)*pa - (int)*pb;
    return 0;
}

size_t strlen(const char *s)
{
    const char *p = s;
    while (*p)
        p++;
    return (size_t)(p - s);
}

int strcmp(const char *a, const char *b)
{
    while (*a && *a == *b) {
        a++;
        b++;
    }
    return (unsigned char)*a - (unsigned char)*b;
}

char *strcpy(char *dst, const char *src)
{
    char *d = dst;
    while ((*d++ = *src++) != '\0')
        ;                          /* терминатор копируется «заодно» */
    return dst;
}

/* strncmp — нужен procfs (Этап 11): сравнение "/proc/" с началом пути.
 * Ровно strcmp, но с потолком: n байт сравнили — вернули 0, даже если
 * строки ещё длиннее и различаются дальше. */
int strncmp(const char *a, const char *b, size_t n)
{
    while (n && *a && *a == *b) {
        a++;
        b++;
        n--;
    }
    return n == 0 ? 0 : (unsigned char)*a - (unsigned char)*b;
}

/* strchr — нужен procfs: ищем '/' внутри имени "/proc/<имя>", чтобы
 * запретить вложенность. Возвращает УКАЗАТЕЛЬ на первый встретившийся
 * символ (в т.ч. на завершающий '\0', если символ нет) или NULL. */
char *strchr(const char *s, int c)
{
    char ch = (char)c;
    for (;; s++) {
        if (*s == ch)
            return (char *)s;
        if (!*s)
            return 0;
    }
}
