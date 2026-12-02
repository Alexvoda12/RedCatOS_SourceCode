/* string.c — минимальная строковая библиотека.
 *
 * Пишем предельно простыми циклами: здесь нет ни одного места, где
 * «хитрая» версия дала бы заметный выигрыш, а ошибка в оптимизированном
 * memcpy — один из самых трудоёмких багов в осном коде. gcc сам
 * подставляет эти функции при копировании структур (libcall'ы), так что
 * линковка с ними обязательна даже при -fno-builtin.
 */
#include "string.h"
#include "syscall.h"                /* коды ошибок: ENOENT, EIO, ...        */

/* Текст ошибки. См. объявление в string.h: аргумент — положительный код. */
const char *strerror(int err)
{
    switch (err) {
    case 0:             return "Success";
    case EPERM:         return "Operation not permitted";
    case ENOENT:        return "No such file or directory";
    case EIO:           return "Input/output error";
    case EBADF:         return "Bad file descriptor";
    case ECHILD:        return "No child processes";
    case EAGAIN:        return "Resource temporarily unavailable";
    case ENOMEM:        return "Cannot allocate memory";
    case EACCES:        return "Permission denied";
    case EFAULT:        return "Bad address";
    case EBUSY:         return "Device or resource busy";
    case EEXIST:        return "File exists";
    case ENODEV:        return "No such device";
    case ENOTDIR:       return "Not a directory";
    case EISDIR:        return "Is a directory";
    case EINVAL:        return "Invalid argument";
    case ENFILE:        return "Too many open files in system";
    case ENOTTY:        return "Inappropriate ioctl for device";
    case ENOSPC:        return "No space left on device";
    case EROFS:         return "Read-only file system";
    case EPIPE:         return "Broken pipe";
    case ERANGE:        return "Result too large";
    case ENAMETOOLONG:  return "File name too long";
    case ENOSYS:        return "Function not implemented";
    case ENOTEMPTY:     return "Directory not empty";
    /* Этап 13: сетевые ошибки (те же числа, что в Linux errno). */
    case ENOTSOCK:      return "Socket operation on non-socket";
    case EADDRINUSE:    return "Address already in use";
    case EAFNOSUPPORT:  return "Address family not supported";
    case ENETDOWN:      return "Network is down";
    case ENETUNREACH:   return "Network is unreachable";
    case ECONNRESET:    return "Connection reset by peer";
    case EISCONN:       return "Transport endpoint is already connected";
    case ENOTCONN:      return "Transport endpoint is not connected";
    case ETIMEDOUT:     return "Connection timed out";
    case ECONNREFUSED:  return "Connection refused";
    case EHOSTUNREACH:  return "No route to host";
    default:            return "Unknown error";
    }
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
    /* Сравнение через unsigned char: иначе байт > 127 превратится в
     * отрицательный char и «кодировка знаков» подскажет неверный порядок. */
}

/* strncmp — как strcmp, но не дальше n символов (Этап 13: curl и его
 * «начинается ли строка с HTTP/»). Потолок достигнут — вернём 0, даже если
 * строки на самом деле ещё длиннее и различаются. */
int strncmp(const char *a, const char *b, size_t n)
{
    while (n && *a && *a == *b) {
        a++;
        b++;
        n--;
    }
    return n == 0 ? 0 : (unsigned char)*a - (unsigned char)*b;
}

char *strcpy(char *dst, const char *src)
{
    char *d = dst;
    while ((*d++ = *src++) != '\0')
        ;
    return dst;
}

char *strchr(const char *s, int c)
{
    for (;; s++) {
        if (*s == (char)c)
            return (char *)s;
        if (*s == '\0')
            return NULL;               /* не нашли (и NUL тоже ищем: c==0) */
    }
}

/* Последнее вхождение — Этап 11: ls берёт basename аргумента как
 * «имя файла», а он отделён именно ПОСЛЕДНИМ слэшем (/usr/bin/ls → ls). */
char *strrchr(const char *s, int c)
{
    const char *last = NULL;
    for (;; s++) {
        if (*s == (char)c)
            last = s;
        if (*s == '\0')
            return (char *)last;
    }
}

/* Этап 10 (нужен grep'у): первое вхождение needle в hay.
 * Простейший «наивный» поиск — O(n·m): наш haystack всегда маленьский
 * (строка файла), и честный Boyer-Moore здесь был бы только шумом. */
char *strstr(const char *hay, const char *needle)
{
    if (!*needle)
        return (char *)hay;              /* пустая подстрока — «найдена»    */

    for (; *hay; hay++) {
        const char *h = hay, *n = needle;
        while (*h && *n && *h == *n) {
            h++;
            n++;
        }
        if (!*n)
            return (char *)hay;          /* дошли до конца needle           */
    }
    return NULL;
}

void *memset(void *dst, int c, size_t n)
{
    unsigned char *d = (unsigned char *)dst;
    unsigned int v = (unsigned char)c;

    v |= v << 8;
    v |= v << 16;
    while (n && ((unsigned long)d & 3u)) {
        *d++ = (unsigned char)c;
        n--;
    }
    {
        unsigned int *d4 = (unsigned int *)d;

        while (n >= 4) {
            *d4++ = v;
            n -= 4;
        }
        d = (unsigned char *)d4;
    }
    while (n--)
        *d++ = (unsigned char)c;
    return dst;
}

void *memcpy(void *dst, const void *src, size_t n)
{
    unsigned char *d = (unsigned char *)dst;
    const unsigned char *s = (const unsigned char *)src;

    if ((((unsigned long)d | (unsigned long)s) & 3u) == 0) {
        unsigned int *d4 = (unsigned int *)d;
        const unsigned int *s4 = (const unsigned int *)s;

        while (n >= 4) {
            *d4++ = *s4++;
            n -= 4;
        }
        d = (unsigned char *)d4;
        s = (const unsigned char *)s4;
    }
    while (n--)
        *d++ = *s++;
    return dst;
}

int memcmp(const void *a, const void *b, size_t n)
{
    const unsigned char *pa = (const unsigned char *)a;
    const unsigned char *pb = (const unsigned char *)b;

    while (n--) {
        if (*pa != *pb)
            return *pa < *pb ? -1 : 1;      /* без знака: 0x00 < 0x80     */
        pa++;
        pb++;
    }
    return 0;
}

void *memmove(void *dst, const void *src, size_t n)
{
    unsigned char *d = (unsigned char *)dst;
    const unsigned char *s = (const unsigned char *)src;

    if (d == s || n == 0)
        return dst;
    if (d < s)                          /* буферы внахлёст: идём вперёд  */
        while (n--)
            *d++ = *s++;
    else                                /* dst выше src: идём с хвоста,   */
        while (n--)                     /* чтобы не затереть ещё не       */
            d[n] = s[n];                /* прочитанные байты              */
    return dst;
}
