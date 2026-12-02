/* sha256.c — SHA-256 (FIPS 180-4) и HMAC-SHA256 (RFC 2104).
 *
 * классическая реализация «по спецификации»: 64-итерационный раунд на
 * 512-битный блок, расширение сообщения W[16..63] — сдвигово-суммовые
 * функции sigma/sigma' из стандарта. Скругления — константы K: дробные
 * части кубических корней первых 64 простых чисел; IV — квадратных.
 *
 * Здесь НЕТ ни malloc, ни глобального состояния вне struct sha256_ctx:
 * TLS зовёт hmac десятки раз за рукопожатие, и каждый вызов работает
 * со своими буферами. Единственное упрощение — размер len передаётся
 * int (записи TLS ≤ 16 КБ, 2^31 байт нам и не снились). */
#include "sha256.h"
#include "string.h"

static const uint32_t K[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5,
    0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3,
    0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc,
    0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7,
    0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13,
    0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3,
    0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5,
    0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208,
    0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
};

static uint32_t rotr(uint32_t x, int n)
{
    return (x >> n) | (x << (32 - n));
}

static uint32_t be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8)  | (uint32_t)p[3];
}

/* Один 512-битный блок: расширение W[0..63] + 64 раунда + смешивание. */
static void block(struct sha256_ctx *c, const uint8_t *p)
{
    uint32_t w[64], a, b, cc, d, e, f, g, h;
    int i;

    for (i = 0; i < 16; i++)
        w[i] = be32(p + 4 * i);
    for (i = 16; i < 64; i++) {
        uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);

        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }

    a = c->h[0]; b = c->h[1]; cc = c->h[2]; d = c->h[3];
    e = c->h[4]; f = c->h[5]; g = c->h[6]; h = c->h[7];

    for (i = 0; i < 64; i++) {
        uint32_t S1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
        uint32_t ch = (e & f) ^ (~e & g);
        uint32_t t1 = h + S1 + ch + K[i] + w[i];
        uint32_t S0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
        uint32_t maj = (a & b) ^ (a & cc) ^ (b & cc);
        uint32_t t2 = S0 + maj;

        h = g; g = f; f = e; e = d + t1;
        d = cc; cc = b; b = a; a = t1 + t2;
    }

    c->h[0] += a; c->h[1] += b; c->h[2] += cc; c->h[3] += d;
    c->h[4] += e; c->h[5] += f; c->h[6] += g; c->h[7] += h;
}

void sha256_init(struct sha256_ctx *c)
{
    c->h[0] = 0x6a09e667; c->h[1] = 0xbb67ae85;
    c->h[2] = 0x3c6ef372; c->h[3] = 0xa54ff53a;
    c->h[4] = 0x510e527f; c->h[5] = 0x9b05688c;
    c->h[6] = 0x1f83d9ab; c->h[7] = 0x5be0cd19;
    c->total = 0;
    c->n = 0;
}

void sha256_update(struct sha256_ctx *c, const void *data, int len)
{
    const uint8_t *p = data;

    if (len <= 0)
        return;
    c->total += (uint64_t)len;

    /* Докидываем в хвост и выгружаем блоки, как только набралось 64. */
    if (c->n) {
        int take = 64 - c->n;

        if (take > len)
            take = len;
        memcpy(c->buf + c->n, p, (size_t)take);
        c->n += take;
        p += take;
        len -= take;
        if (c->n == 64) {
            block(c, c->buf);
            c->n = 0;
        }
    }
    while (len >= 64) {
        block(c, p);
        p += 64;
        len -= 64;
    }
    if (len) {
        memcpy(c->buf, p, (size_t)len);
        c->n = len;
    }
}

void sha256_final(struct sha256_ctx *c, uint8_t out[32])
{
    uint64_t bits = c->total * 8;
    uint8_t pad[72];
    int padlen = (c->n < 56) ? (56 - c->n) : (120 - c->n);
    int i;

    /* PKCS-дополнение: 0x80, нули до 56 байт блока, длина в БИТАХ BE. */
    memset(pad, 0, sizeof(pad));
    pad[0] = 0x80;
    for (i = 0; i < 8; i++)
        pad[padlen + i] = (uint8_t)(bits >> (56 - 8 * i));
    sha256_update(c, pad, padlen + 8);

    for (i = 0; i < 8; i++) {
        out[4 * i]     = (uint8_t)(c->h[i] >> 24);
        out[4 * i + 1] = (uint8_t)(c->h[i] >> 16);
        out[4 * i + 2] = (uint8_t)(c->h[i] >> 8);
        out[4 * i + 3] = (uint8_t)c->h[i];
    }
}

void sha256(const void *data, int len, uint8_t out[32])
{
    struct sha256_ctx c;

    sha256_init(&c);
    sha256_update(&c, data, len);
    sha256_final(&c, out);
}

void hmac_sha256(const void *key, int klen, const void *data, int len,
                 uint8_t out[32])
{
    uint8_t k[64], inner[32], opad[64];
    struct sha256_ctx c;
    int i;

    /* Ключ длиннее блока — сначала хешируем; короткий — нулями справа. */
    memset(k, 0, sizeof(k));
    if (klen > 64)
        sha256(key, klen, k);
    else
        memcpy(k, key, (size_t)klen);

    memset(opad, 0, sizeof(opad));
    for (i = 0; i < 64; i++) {
        opad[i] = (uint8_t)(k[i] ^ 0x5c);   /* опад на своём месте        */
        k[i]    = (uint8_t)(k[i] ^ 0x36);   /* и ipad — тоже на месте      */
    }

    sha256_init(&c);
    sha256_update(&c, k, 64);
    sha256_update(&c, data, len);
    sha256_final(&c, inner);

    sha256_init(&c);
    sha256_update(&c, opad, 64);
    sha256_update(&c, inner, 32);
    sha256_final(&c, out);
}
