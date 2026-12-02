/* bignum.c — школьная арифметика больших чисел (см. bignum.h).
 *
 * Три «инженерных» решения, на которых держится весь модуль:
 *
 *  1. Свёртка по модулю — БИТАЯ: r = 0; на каждый бит делимого
 *     сдвигаем r влево, приписываем бит и, если r >= m, вычитаем m.
 *     Инвариант r < m делает сдвиг «безопасным» (r*2+1 < 2m, одной
 *     вычитки хватает). Никакого деления Кнута — цена за простоту:
 *     4096 итераций на каждую свёртку RSA-2048, из них ядро — цикл на
 *     64 слова. Итог ~0.5 с на QEMU TCG для проверки подписи — см.
 *     docs §13.14.
 *
 *  2. Рабочий буфер bn_mod — статический (копии a и m): это разрешает
 *     «выход = вход» (r == a) без чтения перезаписанных данных и не
 *     раздувает стек на i386. Цена — не thread-safe (как и вся libc).
 *
 *  3. Только 64-битные умножения/сдвиги, НИКАКИХ 64-битных делений:
 *     user-программы линкуются без libgcc (см. Makefile), а деление
 *     на i386 — это вызов __udivdi3. Нам его и не нужно.
 *
 * Все вызывающие гарантируют длины из договорённостей bignum.h; при
 * превышении BN_WORDS байты старше молча отбрасываются (у нас таких
 * входов нет: сертификаты ≤ 4096 бит, подписи ровно по модулю). */
#include "bignum.h"
#include "string.h"

static int top_bit(uint32_t v)
{
    int i = 31;

    while (i > 0 && !(v >> i))
        i--;
    return i;
}

void bn_zero(struct bn *a)
{
    a->len = 0;
}

void bn_setu32(struct bn *a, uint32_t v)
{
    a->w[0] = v;
    a->len = v ? 1 : 0;
}

void bn_copy(struct bn *d, const struct bn *s)
{
    int i;

    d->len = s->len;
    for (i = 0; i < s->len; i++)
        d->w[i] = s->w[i];
}

int bn_is_zero(const struct bn *a)
{
    return a->len == 0;
}

void bn_from_be(struct bn *a, const uint8_t *p, int n)
{
    int nw = (n + 3) / 4;
    int i, k;

    if (nw > BN_WORDS)
        nw = BN_WORDS;
    for (i = 0; i < nw; i++) {
        int base = n - 4 * (i + 1);        /* начало слова с конца числа  */
        uint32_t v = 0;

        for (k = 0; k < 4; k++) {
            v <<= 8;
            if (base + k >= 0)
                v |= p[base + k];
        }
        a->w[i] = v;
    }
    a->len = nw;
    while (a->len > 0 && a->w[a->len - 1] == 0)
        a->len--;
}

int bn_to_be(const struct bn *a, uint8_t *p, int n)
{
    int i;

    if (bn_bits(a) > n * 8)
        return -1;
    for (i = 0; i < n; i++) {
        int bp = n - 1 - i;                /* позиция байта с конца      */
        int limb = bp >> 2, sh = (bp & 3) * 8;

        p[i] = (limb < a->len) ? (uint8_t)(a->w[limb] >> sh) : 0;
    }
    return 0;
}

int bn_cmp(const struct bn *a, const struct bn *b)
{
    int i;

    if (a->len != b->len)
        return a->len < b->len ? -1 : 1;
    for (i = a->len - 1; i >= 0; i--)
        if (a->w[i] != b->w[i])
            return a->w[i] < b->w[i] ? -1 : 1;
    return 0;
}

int bn_bits(const struct bn *a)
{
    if (a->len == 0)
        return 0;
    return (a->len - 1) * 32 + top_bit(a->w[a->len - 1]) + 1;
}

int bn_getbit(const struct bn *a, int i)
{
    if ((i >> 5) >= a->len)
        return 0;
    return (int)((a->w[i >> 5] >> (i & 31)) & 1u);
}

/* Сумма: r может совпадать с a или b (читаем слово до его записи).
 * Перенос за BN_WORDS слов (сумма > 4096 бит) отбрасывается — таких
 * пар у нас нет: складываем только числа < 257 бит (поле P-256). */
void bn_add(struct bn *r, const struct bn *a, const struct bn *b)
{
    int n = a->len > b->len ? a->len : b->len;
    uint32_t carry = 0;
    int i;

    for (i = 0; i < n; i++) {
        uint32_t av = i < a->len ? a->w[i] : 0;
        uint32_t bv = i < b->len ? b->w[i] : 0;
        uint64_t s = (uint64_t)av + bv + carry;

        r->w[i] = (uint32_t)s;
        carry = (uint32_t)(s >> 32);
    }
    if (carry && n < BN_WORDS)
        r->w[n++] = carry;
    r->len = n;
    while (r->len > 0 && r->w[r->len - 1] == 0)
        r->len--;
}

void bn_sub(struct bn *r, const struct bn *a, const struct bn *b)
{
    uint32_t borrow = 0;
    int i;

    for (i = 0; i < a->len; i++) {
        uint32_t bv = i < b->len ? b->w[i] : 0;
        uint64_t d = (uint64_t)a->w[i] - bv - borrow;

        r->w[i] = (uint32_t)d;
        borrow = (d >> 32) ? 1u : 0u;
    }
    r->len = a->len;
    while (r->len > 0 && r->w[r->len - 1] == 0)
        r->len--;
}

/* Школьное умножение с 64-битным аккумулятором: r (bn2) не должен
 * быть ни a, ни b — смотрите правила алиасинга в bignum.h. */
void bn_mul(struct bn2 *r, const struct bn *a, const struct bn *b)
{
    int i, j;

    memset(r->w, 0, sizeof(r->w));
    for (i = 0; i < a->len; i++) {
        uint64_t carry = 0;

        for (j = 0; j < b->len; j++) {
            uint64_t t = (uint64_t)a->w[i] * b->w[j] + r->w[i + j] + carry;

            r->w[i + j] = (uint32_t)t;
            carry = t >> 32;
        }
        j = i + b->len;
        while (carry && j < 2 * BN_WORDS) {
            uint64_t t = (uint64_t)r->w[j] + carry;

            r->w[j++] = (uint32_t)t;
            carry = t >> 32;
        }
    }
    r->len = a->len + b->len;
    while (r->len > 0 && r->w[r->len - 1] == 0)
        r->len--;
}

/* --- свёртка по модулю ---------------------------------------------------- */

/* r (массив с местом под BN_WORDS+1 слово) против модуля. */
static int cmp_rm(const uint32_t *r, int rlen, const struct bn *m)
{
    int i;

    if (rlen != m->len)
        return rlen < m->len ? -1 : 1;
    for (i = rlen - 1; i >= 0; i--)
        if (r[i] != m->w[i])
            return r[i] < m->w[i] ? -1 : 1;
    return 0;
}

static void norm(uint32_t *r, int *rlen)
{
    while (*rlen > 0 && r[*rlen - 1] == 0)
        (*rlen)--;
}

/* r -= m (r >= m как целые; перенос добирается и по словам выше модуля). */
static void sub_m(uint32_t *r, int *rlen, const struct bn *m)
{
    uint32_t borrow = 0;
    int i;

    for (i = 0; i < m->len; i++) {
        uint64_t d = (uint64_t)r[i] - m->w[i] - borrow;

        r[i] = (uint32_t)d;
        borrow = (d >> 32) ? 1u : 0u;
    }
    for (i = m->len; borrow && i < *rlen; i++) {
        uint32_t v = r[i];

        r[i] = v - borrow;
        borrow = v < borrow ? 1u : 0u;
    }
    norm(r, rlen);
}

/* x (xwords слов, BE-порядок не важен — слова little-endian) mod m. */
static void reduce_bits(const uint32_t *x, int xwords, const struct bn *m,
                        struct bn *out)
{
    uint32_t r[BN_WORDS + 1];
    int rlen = 0;
    int top = xwords - 1;
    int hi, i;

    while (top >= 0 && x[top] == 0)
        top--;
    if (top < 0 || m->len == 0) {
        bn_zero(out);
        return;
    }
    memset(r, 0, sizeof(r));
    hi = top * 32 + top_bit(x[top]);

    for (i = hi; i >= 0; i--) {
        uint32_t carry = (x[i >> 5] >> (i & 31)) & 1u;
        int j;

        for (j = 0; j < rlen; j++) {
            uint32_t nc = r[j] >> 31;

            r[j] = (r[j] << 1) | carry;
            carry = nc;
        }
        if (carry)
            r[rlen++] = 1;             /* новый старший бит             */
        if (cmp_rm(r, rlen, m) >= 0)
            sub_m(r, &rlen, m);
    }
    out->len = rlen;
    for (i = 0; i < rlen; i++)
        out->w[i] = r[i];
}

void bn_mod(struct bn *r, const struct bn *a, const struct bn *m)
{
    static struct bn src, mc;

    /* Копии спасают и r == a (иначе reduce читал бы перезаписанные
     * слова), и r == m (иначе модуль портился бы посреди свёртки). */
    src = *a;
    mc = *m;
    reduce_bits(src.w, src.len, &mc, r);
}

void bn_mod2(struct bn *r, const struct bn2 *a, const struct bn *m)
{
    static struct bn2 src;
    static struct bn mc;

    src = *a;
    mc = *m;
    reduce_bits(src.w, src.len, &mc, r);
}

void bn_modmul(struct bn *r, const struct bn *a, const struct bn *b,
               const struct bn *m)
{
    static struct bn2 prod;

    bn_mul(&prod, a, b);
    bn_mod2(r, &prod, m);
}

void bn_modexp(struct bn *r, const struct bn *base, const struct bn *ex,
               const struct bn *m)
{
    static struct bn bc, mc, t;
    static struct bn2 prod;
    int i;

    /* Рабочие копии: r не должен быть ни ex, ни m, а base фиксируем
     * здесь — чтобы r мог быть base (частый вызов sig^e mod n). */
    bc = *base;
    mc = *m;

    bn_mod(&t, &bc, &mc);                    /* base < m — сразу режем    */
    bn_setu32(r, 1);
    if (mc.len)                              /* m == 1 → 0 (не бывает)    */
        bn_mod(r, r, &mc);

    for (i = bn_bits(ex) - 1; i >= 0; i--) {
        bn_mul(&prod, r, r);
        bn_mod2(r, &prod, &mc);
        if (bn_getbit(ex, i)) {
            bn_mul(&prod, r, &t);
            bn_mod2(r, &prod, &mc);
        }
    }
}
