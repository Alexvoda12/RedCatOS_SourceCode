/* sha512.c — SHA-512 и SHA-384 (FIPS 180-4).
 *
 * Та же классическая схема, что в sha256.c, только мир шире: блок 128
 * байт, слово 64 бита, 80 раундов. Функции семейства — Σ и σ (большие
 * через rotr 28/34/39, малые через 1/8/7), расширение W[16..79] живёт по
 * тому же правилу «малая сигма слева + малая сигма справа».
 *
 * Константы K — дробные части кубических корней первых 80 простых
 * (2..409), IV — квадратных: у SHA-512 первые восемь простых, у SHA-384
 * следующие восемь (23..53). Всё это вычислено целочисленным корнем и
 * сверено с эталонными значениями FIPS (K[0] = 0x428a2f98d728ae22).
 *
 * SHA-384 — НЕ отдельный алгоритм: тот же блок, тот же раунд, отличия —
 * IV и обрезка вывода до 48 байт слева. Поэтому sha384_final зовёт
 * общий финализатор и пишет первые 48 байт из 64.
 */
#include "sha512.h"
#include "string.h"

static const uint64_t K[80] = {
    0x428a2f98d728ae22ULL, 0x7137449123ef65cdULL,
    0xb5c0fbcfec4d3b2fULL, 0xe9b5dba58189dbbcULL,
    0x3956c25bf348b538ULL, 0x59f111f1b605d019ULL,
    0x923f82a4af194f9bULL, 0xab1c5ed5da6d8118ULL,
    0xd807aa98a3030242ULL, 0x12835b0145706fbeULL,
    0x243185be4ee4b28cULL, 0x550c7dc3d5ffb4e2ULL,
    0x72be5d74f27b896fULL, 0x80deb1fe3b1696b1ULL,
    0x9bdc06a725c71235ULL, 0xc19bf174cf692694ULL,
    0xe49b69c19ef14ad2ULL, 0xefbe4786384f25e3ULL,
    0x0fc19dc68b8cd5b5ULL, 0x240ca1cc77ac9c65ULL,
    0x2de92c6f592b0275ULL, 0x4a7484aa6ea6e483ULL,
    0x5cb0a9dcbd41fbd4ULL, 0x76f988da831153b5ULL,
    0x983e5152ee66dfabULL, 0xa831c66d2db43210ULL,
    0xb00327c898fb213fULL, 0xbf597fc7beef0ee4ULL,
    0xc6e00bf33da88fc2ULL, 0xd5a79147930aa725ULL,
    0x06ca6351e003826fULL, 0x142929670a0e6e70ULL,
    0x27b70a8546d22ffcULL, 0x2e1b21385c26c926ULL,
    0x4d2c6dfc5ac42aedULL, 0x53380d139d95b3dfULL,
    0x650a73548baf63deULL, 0x766a0abb3c77b2a8ULL,
    0x81c2c92e47edaee6ULL, 0x92722c851482353bULL,
    0xa2bfe8a14cf10364ULL, 0xa81a664bbc423001ULL,
    0xc24b8b70d0f89791ULL, 0xc76c51a30654be30ULL,
    0xd192e819d6ef5218ULL, 0xd69906245565a910ULL,
    0xf40e35855771202aULL, 0x106aa07032bbd1b8ULL,
    0x19a4c116b8d2d0c8ULL, 0x1e376c085141ab53ULL,
    0x2748774cdf8eeb99ULL, 0x34b0bcb5e19b48a8ULL,
    0x391c0cb3c5c95a63ULL, 0x4ed8aa4ae3418acbULL,
    0x5b9cca4f7763e373ULL, 0x682e6ff3d6b2b8a3ULL,
    0x748f82ee5defb2fcULL, 0x78a5636f43172f60ULL,
    0x84c87814a1f0ab72ULL, 0x8cc702081a6439ecULL,
    0x90befffa23631e28ULL, 0xa4506cebde82bde9ULL,
    0xbef9a3f7b2c67915ULL, 0xc67178f2e372532bULL,
    0xca273eceea26619cULL, 0xd186b8c721c0c207ULL,
    0xeada7dd6cde0eb1eULL, 0xf57d4f7fee6ed178ULL,
    0x06f067aa72176fbaULL, 0x0a637dc5a2c898a6ULL,
    0x113f9804bef90daeULL, 0x1b710b35131c471bULL,
    0x28db77f523047d84ULL, 0x32caab7b40c72493ULL,
    0x3c9ebe0a15c9bebcULL, 0x431d67c49c100d4cULL,
    0x4cc5d4becb3e42b6ULL, 0x597f299cfc657e2aULL,
    0x5fcb6fab3ad6faecULL, 0x6c44198c4a475817ULL,
};

static uint64_t rotr(uint64_t x, int n)
{
    return (x >> n) | (x << (64 - n));
}

static uint64_t be64(const uint8_t *p)
{
    return ((uint64_t)p[0] << 56) | ((uint64_t)p[1] << 48) |
           ((uint64_t)p[2] << 40) | ((uint64_t)p[3] << 32) |
           ((uint64_t)p[4] << 24) | ((uint64_t)p[5] << 16) |
           ((uint64_t)p[6] << 8)  | (uint64_t)p[7];
}

/* Один 1024-битный блок: расширение W[0..79] + 80 раундов + смешивание. */
static void block(struct sha512_ctx *c, const uint8_t *p)
{
    uint64_t w[80], a, b, cc, d, e, f, g, h;
    int i;

    for (i = 0; i < 16; i++)
        w[i] = be64(p + 8 * i);
    for (i = 16; i < 80; i++) {
        uint64_t s0 = rotr(w[i - 15], 1) ^ rotr(w[i - 15], 8) ^ (w[i - 15] >> 7);
        uint64_t s1 = rotr(w[i - 2], 19) ^ rotr(w[i - 2], 61) ^ (w[i - 2] >> 6);

        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }

    a = c->h[0]; b = c->h[1]; cc = c->h[2]; d = c->h[3];
    e = c->h[4]; f = c->h[5]; g = c->h[6]; h = c->h[7];

    for (i = 0; i < 80; i++) {
        uint64_t S1 = rotr(e, 14) ^ rotr(e, 18) ^ rotr(e, 41);
        uint64_t ch = (e & f) ^ (~e & g);
        uint64_t t1 = h + S1 + ch + K[i] + w[i];
        uint64_t S0 = rotr(a, 28) ^ rotr(a, 34) ^ rotr(a, 39);
        uint64_t maj = (a & b) ^ (a & cc) ^ (b & cc);
        uint64_t t2 = S0 + maj;

        h = g; g = f; f = e; e = d + t1;
        d = cc; cc = b; b = a; a = t1 + t2;
    }

    c->h[0] += a; c->h[1] += b; c->h[2] += cc; c->h[3] += d;
    c->h[4] += e; c->h[5] += f; c->h[6] += g; c->h[7] += h;
}

void sha512_init(struct sha512_ctx *c)
{
    c->h[0] = 0x6a09e667f3bcc908ULL; c->h[1] = 0xbb67ae8584caa73bULL;
    c->h[2] = 0x3c6ef372fe94f82bULL; c->h[3] = 0xa54ff53a5f1d36f1ULL;
    c->h[4] = 0x510e527fade682d1ULL; c->h[5] = 0x9b05688c2b3e6c1fULL;
    c->h[6] = 0x1f83d9abfb41bd6bULL; c->h[7] = 0x5be0cd19137e2179ULL;
    c->total = 0;
    c->n = 0;
}

void sha384_init(struct sha512_ctx *c)
{
    c->h[0] = 0xcbbb9d5dc1059ed8ULL; c->h[1] = 0x629a292a367cd507ULL;
    c->h[2] = 0x9159015a3070dd17ULL; c->h[3] = 0x152fecd8f70e5939ULL;
    c->h[4] = 0x67332667ffc00b31ULL; c->h[5] = 0x8eb44a8768581511ULL;
    c->h[6] = 0xdb0c2e0d64f98fa7ULL; c->h[7] = 0x47b5481dbefa4fa4ULL;
    c->total = 0;
    c->n = 0;
}

void sha512_update(struct sha512_ctx *c, const void *data, int len)
{
    const uint8_t *p = data;

    if (len <= 0)
        return;
    c->total += (uint64_t)len;

    /* Докидываем в хвост и выгружаем блоки, как только набралось 128. */
    if (c->n) {
        int take = 128 - c->n;

        if (take > len)
            take = len;
        memcpy(c->buf + c->n, p, (size_t)take);
        c->n += take;
        p += take;
        len -= take;
        if (c->n == 128) {
            block(c, c->buf);
            c->n = 0;
        }
    }
    while (len >= 128) {
        block(c, p);
        p += 128;
        len -= 128;
    }
    if (len) {
        memcpy(c->buf, p, (size_t)len);
        c->n = len;
    }
}

/* Общий финализатор: PKCS-дополнение (0x80, нули, длина в БИТАХ BE на
 * 128 байт блока) + вывод 64 байт состояния. Обрезка до 48 для SHA-384 —
 * забота вызывающего (sha384_final).
 *
 * ВАЖНО: у SHA-512 поле длины — 128 БИТ (16 байт), а не 8, как у
 * SHA-256. Поэтому «добивка» идёт до 112 mod 128 и хвост занимает 16
 * байт. Первая версия брала 8 байт по аналогии с sha256.c — тогда блок
 * не закрывался на 128-й байт и любые хеши выходили мусорными (поймал
 * KAT'ом «abc»). Старшие 64 бита длины всегда нули: наш total — int,
 * больше 2^61 байт не бывает. */
static void final_common(struct sha512_ctx *c, uint8_t *out)
{
    uint64_t bits = c->total * 8;
    uint8_t pad[144];
    int padlen = (c->n < 112) ? (112 - c->n) : (240 - c->n);
    int i;

    memset(pad, 0, sizeof(pad));
    pad[0] = 0x80;
    /* 16-байтное BE-поле: старшие 8 байт — нули, младшие — bits. */
    for (i = 0; i < 8; i++)
        pad[padlen + 8 + i] = (uint8_t)(bits >> (56 - 8 * i));
    sha512_update(c, pad, padlen + 16);

    for (i = 0; i < 8; i++) {
        uint8_t *o = out + 8 * i;

        o[0] = (uint8_t)(c->h[i] >> 56); o[1] = (uint8_t)(c->h[i] >> 48);
        o[2] = (uint8_t)(c->h[i] >> 40); o[3] = (uint8_t)(c->h[i] >> 32);
        o[4] = (uint8_t)(c->h[i] >> 24); o[5] = (uint8_t)(c->h[i] >> 16);
        o[6] = (uint8_t)(c->h[i] >> 8);  o[7] = (uint8_t)c->h[i];
    }
}

void sha512_final(struct sha512_ctx *c, uint8_t out[64])
{
    final_common(c, out);
}

void sha384_final(struct sha512_ctx *c, uint8_t out[48])
{
    uint8_t full[64];

    /* SHA-384 = SHA-512 с другим IV и обрезкой слева до 48 байт. */
    final_common(c, full);
    memcpy(out, full, 48);
}

void sha512(const void *data, int len, uint8_t out[64])
{
    struct sha512_ctx c;

    sha512_init(&c);
    sha512_update(&c, data, len);
    sha512_final(&c, out);
}

void sha384(const void *data, int len, uint8_t out[48])
{
    struct sha512_ctx c;

    sha384_init(&c);
    sha512_update(&c, data, len);
    sha384_final(&c, out);
}
