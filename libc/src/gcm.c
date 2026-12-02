/* gcm.c — AES-128-GCM: GHASH (GF(2^128)) + CTR (SP 800-38D).
 *
 * Три «железные» детали, на которых всё держится:
 *
 *  1. Поле умножения: многочлены над GF(2), делитель
 *     x^128 + x^7 + x^2 + x + 1 → после сдвига вправо на один бит
 *     выставляем старший бит 0xe1, если сдвинулся младший 1. Битовый
 *     (не таблицный) вариант: 128 итераций на блок — для наших
 *     записей ≤ 16 КБ это миллионы операций, и они всё равно
 *     укладываются в миллисекунды даже на QEMU TCG.
 *
 *  2. J0 для 12-байтового nonce = nonce || 0x00000001 (SP 800-38D
 *     §7.1): из него берётся тег (E(K,J0)) и стартует счётчик CTR
 *     (шифруем с inc32(J0) — J0 сам по себе НЕ используется).
 *
 *  3. Длина в конце GHASH: 8 байт длины AAD в битах BE || 8 байт
 *     длины шифртекста в битах BE — единственный не-XOR-участок.
 *
 * SIMPLIFIED: сравнение тега обычным циклом (не constant-time) — для
 * учебной ОС с честной пометкой; настоящие библиотеки сравнивают
 * ветвлением-неветвлением. */
#include "gcm.h"
#include "aes.h"
#include "string.h"

/* J0 = nonce(12) || 0x00000001 — единая точка правды (SP 800-38D §7.1),
 * её же используют и gcm_tag, и gcm_ctr. */
static void make_j0(uint8_t j0[16], const uint8_t nonce[12])
{
    memcpy(j0, nonce, 12);
    j0[12] = 0;
    j0[13] = 0;
    j0[14] = 0;
    j0[15] = 1;
}

/* x *= h в GF(2^128) (bitwise, MSB-first — как в SP 800-38D). */
static void gf128_mul(uint8_t x[16], const uint8_t h[16])
{
    uint8_t z[16], v[16];
    int i, j;

    memset(z, 0, sizeof(z));
    memcpy(v, h, 16);
    for (i = 0; i < 128; i++) {
        if ((x[i >> 3] >> (7 - (i & 7))) & 1)
            for (j = 0; j < 16; j++)
                z[j] ^= v[j];
        {
            int lsb = v[15] & 1;

            for (j = 15; j > 0; j--)
                v[j] = (uint8_t)((v[j] >> 1) | (v[j - 1] << 7));
            v[0] >>= 1;
            if (lsb)
                v[0] ^= 0xe1;
        }
    }
    memcpy(x, z, 16);
}

/* Накопление GHASH: y = (y ^ block) * H для каждого 16-байтового блока;
 * последний неполный блок дополняется нулями. */
static void ghash_feed(uint8_t y[16], const uint8_t h[16],
                       const uint8_t *p, int len)
{
    while (len >= 16) {
        int j;

        for (j = 0; j < 16; j++)
            y[j] ^= p[j];
        gf128_mul(y, h);
        p += 16;
        len -= 16;
    }
    if (len > 0) {
        uint8_t blk[16];
        int j;

        memset(blk, 0, sizeof(blk));
        memcpy(blk, p, (size_t)len);
        for (j = 0; j < 16; j++)
            y[j] ^= blk[j];
        gf128_mul(y, h);
    }
}

/* Последний «блок длин» GHASH: aadlen и ctlen в БИТАХ, BE. */
static void ghash_lens(uint8_t y[16], const uint8_t h[16],
                       int aadlen, int ctlen)
{
    uint8_t blk[16];
    uint64_t a = (uint64_t)aadlen * 8, c = (uint64_t)ctlen * 8;
    int i;

    for (i = 0; i < 8; i++) {
        blk[i]     = (uint8_t)(a >> (56 - 8 * i));
        blk[8 + i] = (uint8_t)(c >> (56 - 8 * i));
    }
    for (i = 0; i < 16; i++)
        y[i] ^= blk[i];
    gf128_mul(y, h);
}

/* inc32: счётчик GCTR увеличивает ПОСЛЕДНИЕ 4 байта (BE). */
static void inc32(uint8_t ctr[16])
{
    int i;

    for (i = 15; i >= 12; i--)
        if (++ctr[i])
            return;
}

/* CTR-режим: keystream = E(K, inc32(J0)), E(K, inc32^2(J0)), ... */
static void gcm_ctr(const struct aes128 *k, const uint8_t j0[16],
                    const uint8_t *in, uint8_t *out, int len)
{
    uint8_t ctr[16], ks[16];

    memcpy(ctr, j0, 16);
    inc32(ctr);
    while (len > 0) {
        int n = len < 16 ? len : 16;
        int i;

        aes128_encrypt(k, ctr, ks);
        for (i = 0; i < n; i++)
            out[i] = in[i] ^ ks[i];
        inc32(ctr);
        in += n;
        out += n;
        len -= n;
    }
}

/* Общая сердцевина: считает тег по (aad, текст). textlen и буфер текста —
 * либо исходный PT (seal), либо CT (open): GHASH всегда по ШИФРТЕКСТУ. */
static void gcm_tag(const struct aes128 *k, const uint8_t nonce[12],
                    const uint8_t *aad, int aadlen,
                    const uint8_t *text, int textlen, uint8_t tag[16])
{
    uint8_t h[16], j0[16], y[16], zero[16], t[16];
    int i;

    memset(zero, 0, sizeof(zero));
    aes128_encrypt(k, zero, h);
    make_j0(j0, nonce);

    memset(y, 0, sizeof(y));
    ghash_feed(y, h, aad, aadlen);
    ghash_feed(y, h, text, textlen);
    ghash_lens(y, h, aadlen, textlen);

    aes128_encrypt(k, j0, t);
    for (i = 0; i < 16; i++)
        tag[i] = y[i] ^ t[i];
}

/* J0 (см. make_j0) вынесен из gcm_tag — gcm_ctr стартует с inc32(J0). */
int aes128_gcm_seal(const uint8_t key[16], const uint8_t nonce[12],
                    const uint8_t *aad, int aadlen,
                    const uint8_t *pt, int ptlen,
                    uint8_t *ct, uint8_t tag[16])
{
    struct aes128 k;
    uint8_t j0[16];

    aes128_init(&k, key);
    make_j0(j0, nonce);
    gcm_ctr(&k, j0, pt, ct, ptlen);
    gcm_tag(&k, nonce, aad, aadlen, ct, ptlen, tag);
    return 0;
}

int aes128_gcm_open(const uint8_t key[16], const uint8_t nonce[12],
                    const uint8_t *aad, int aadlen,
                    const uint8_t *ct, int ctlen,
                    uint8_t *pt, const uint8_t tag[16])
{
    struct aes128 k;
    uint8_t j0[16], want[16];
    int i, bad = 0;

    aes128_init(&k, key);
    gcm_tag(&k, nonce, aad, aadlen, ct, ctlen, want);
    for (i = 0; i < 16; i++)
        bad |= want[i] ^ tag[i];
    if (bad)
        return -1;
    make_j0(j0, nonce);
    gcm_ctr(&k, j0, ct, pt, ctlen);
    return 0;
}
