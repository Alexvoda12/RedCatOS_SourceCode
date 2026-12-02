/* net.c — порядок байт и разбор IP-адресов (libc, Этап 13).
 *
 * Здесь нет ни одного syscall'а: это чистая арифметика над байтами, а
 * адреса — те, что принято в сети (RFC 791): 10.0.2.15 в памяти лежит
 * последовательностью 10, 0, 2, 15 и нигде «не переворачивается», пока
 * мы сами этого не захотим (htons/htonl).
 *
 * Разбор адреса сделан руками, без sscanf (его в нашей libc нет — см.
 * шапку stdio.h) и без malloc: функция просто заполняет входное число.
 */
#include "net.h"

uint16_t htons(uint16_t v)
{
    return (uint16_t)((v << 8) | (v >> 8));
}

uint32_t htonl(uint32_t v)
{
    return (v << 24) | ((v & 0x0000FF00u) << 8) |
           ((v >> 8) & 0x0000FF00u) | (v >> 24);
}

int inet_aton(const char *cp, uint32_t *out)
{
    uint32_t b[4];

    if (!cp)
        return 0;
    for (int i = 0; i < 4; i++) {
        uint32_t v = 0;
        int digits = 0;

        if (*cp < '0' || *cp > '9')
            return 0;                      /* нет цифры — не адрес         */
        while (*cp >= '0' && *cp <= '9') {
            v = v * 10u + (uint32_t)(*cp - '0');
            if (v > 255 || ++digits > 3)   /* октет > 255 или 4 цифры      */
                return 0;
            cp++;
        }
        b[i] = v;
        if (i < 3) {
            if (*cp != '.')
                return 0;                  /* точки должно быть ровно три   */
            cp++;
        }
    }
    if (*cp != 0)
        return 0;                          /* хвост вроде "10.0.2.15abc"   */

    /* Складываем так, чтобы в памяти получились те же байты, что на входе:
     * на little-endian это «наоборот» от привычного числового вида. */
    *out = b[0] | (b[1] << 8) | (b[2] << 16) | (b[3] << 24);
    return 1;
}

uint32_t inet_addr(const char *cp)
{
    uint32_t v;

    if (!inet_aton(cp, &v))
        return INADDR_NONE;
    return v;
}

char *inet_ntoa(uint32_t addr, char *buf)
{
    /* Побайтово: addr лежит в сетевом порядке, то есть байт 0 — самый
     * младший. Собираем "a.b.c.d" без malloc — вызывающий дал буфер. */
    static const char hex[] = "0123456789";
    char *p = buf;

    for (int i = 0; i < 4; i++) {
        unsigned v = (addr >> (8 * i)) & 0xFFu;
        char tmp[3];
        int n = 0;

        if (v >= 100)
            tmp[n++] = hex[v / 100];
        if (v >= 10)
            tmp[n++] = hex[(v / 10) % 10];
        tmp[n++] = hex[v % 10];
        for (int k = 0; k < n; k++)
            *p++ = tmp[k];
        if (i < 3)
            *p++ = '.';
    }
    *p = 0;
    return buf;
}
