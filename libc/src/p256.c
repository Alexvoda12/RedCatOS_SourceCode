/* p256.c — P-256: скалярное умножение точки, ECDH, ECDSA-проверка.
 *
 * КАК УСТРОЕНО:
 *   · точки хранятся в ЯКОБИЕВЫХ координатах (X, Y, Z) — x = X/Z^2,
 *     y = Y/Z^3: тогда «бесконечность» — это просто Z = 0, а инверсия
 *     поля нужна РОВНО ОДИН РАЗ — в конце, на переходе в аффинные;
 *   · формулы: двоение для a = -3 (альфа = 3(X-Z^2)(X+Z^2)) и общее
 *     прибавление по HAC 2.2.1 — 14/17 умножений в поле на операцию;
 *   · скалярное умножение — «двоение + прибавление» по битам ключа
 *     (без constant-time — SIMPLIFIED, см. предупреждение в p256.h);
 *   · обращения по модулю p и n — через Fermat (a^(m-2), модуль
 *     простой): битовый modexp из bignum.c, для 256 бит ~1 МОП.
 *
 * ПАМЯТЬ: ВСЕ рабочие точки и слова — файловые static'и (пул W[],
 * ACC1/ACC2/PT_IN/GJ): user-стек в нашей ОС всего 16 КиБ (task.h),
 * а рекурсивная сумма кадров jadd/jdouble (по 1.5 КиБ на точку) его
 * бы сломала. Цена — не thread-safe, как и вся libc. Пул W[] делят
 * jdouble и jadd ПОСЛЕДОВАТЕЛЬНО (вложенности нет: jadd в ветке
 * «одинаковые точки» делегирует в jdouble, но к тому моменту свои
 * значения из пула уже не использует — это отмечено в коде). */
#include "p256.h"
#include "bignum.h"
#include "string.h"

/* --- константы кривой (SEC 2, FIPS 186-4), 32 байта BE each ---------- */

static const uint8_t P_BYTES[32] = {
    0xff, 0xff, 0xff, 0xff, 0x00, 0x00, 0x00, 0x01,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0xff, 0xff, 0xff, 0xff,
    0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
};
static const uint8_t B_BYTES[32] = {
    0x5a, 0xc6, 0x35, 0xd8, 0xaa, 0x3a, 0x93, 0xe7,
    0xb3, 0xeb, 0xbd, 0x55, 0x76, 0x98, 0x86, 0xbc,
    0x65, 0x1d, 0x06, 0xb0, 0xcc, 0x53, 0xb0, 0xf6,
    0x3b, 0xce, 0x3c, 0x3e, 0x27, 0xd2, 0x60, 0x4b,
};
static const uint8_t GX_BYTES[32] = {
    0x6b, 0x17, 0xd1, 0xf2, 0xe1, 0x2c, 0x42, 0x47,
    0xf8, 0xbc, 0xe6, 0xe5, 0x63, 0xa4, 0x40, 0xf2,
    0x77, 0x03, 0x7d, 0x81, 0x2d, 0xeb, 0x33, 0xa0,
    0xf4, 0xa1, 0x39, 0x45, 0xd8, 0x98, 0xc2, 0x96,
};
static const uint8_t GY_BYTES[32] = {
    0x4f, 0xe3, 0x42, 0xe2, 0xfe, 0x1a, 0x7f, 0x9b,
    0x8e, 0xe7, 0xeb, 0x4a, 0x7c, 0x0f, 0x9e, 0x16,
    0x2b, 0xce, 0x33, 0x57, 0x6b, 0x31, 0x5e, 0xce,
    0xcb, 0xb6, 0x40, 0x68, 0x37, 0xbf, 0x51, 0xf5,
};
static const uint8_t N_BYTES[32] = {
    0xff, 0xff, 0xff, 0xff, 0x00, 0x00, 0x00, 0x00,
    0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
    0xbc, 0xe6, 0xfa, 0xad, 0xa7, 0x17, 0x9e, 0x84,
    0xf3, 0xb9, 0xca, 0xc2, 0xfc, 0x63, 0x25, 0x51,
};

static struct bn P, BV, N, GX, GY;    /* p, b, n, базовая точка          */
static struct bn P2, NM2, TWO;        /* p-2, n-2 (для Fermat), 2        */
static int inited;

struct jpoint {
    struct bn x, y, z;                /* z == 0 → точка на бесконечности */
};

/* Пул рабочей памяти (см. шапку файла). */
static struct bn W[16];               /* слоты jdouble/jadd              */
static struct bn FE_S;                /* временное в fe_sub               */
static struct bn2 FE_PROD;            /* удвоенное произведение          */
static struct jpoint ACC1, ACC2;      /* аккумуляторы публичных функций  */
static struct jpoint PT_IN, GJ;       /* входная точка и G в якобиевых   */

static void p256_init(void)
{
    if (inited)
        return;
    bn_from_be(&P, P_BYTES, 32);
    bn_from_be(&BV, B_BYTES, 32);
    bn_from_be(&N, N_BYTES, 32);
    bn_from_be(&GX, GX_BYTES, 32);
    bn_from_be(&GY, GY_BYTES, 32);
    bn_setu32(&TWO, 2);
    bn_sub(&P2, &P, &TWO);
    bn_sub(&NM2, &N, &TWO);
    bn_copy(&GJ.x, &GX);
    bn_copy(&GJ.y, &GY);
    bn_setu32(&GJ.z, 1);
    inited = 1;
}

/* --- полевая арифметика (mod p) ---------------------------------------- */

static void fe_mul(struct bn *r, const struct bn *a, const struct bn *b)
{
    bn_mul(&FE_PROD, a, b);
    bn_mod2(r, &FE_PROD, &P);
}

static void fe_sqr(struct bn *r, const struct bn *a)
{
    bn_mul(&FE_PROD, a, a);
    bn_mod2(r, &FE_PROD, &P);
}

static void fe_add(struct bn *r, const struct bn *a, const struct bn *b)
{
    bn_add(r, a, b);                  /* a,b < p → сумма < 2p, модуль ниже */
    bn_mod(r, r, &P);
}

static void fe_sub(struct bn *r, const struct bn *a, const struct bn *b)
{
    if (bn_cmp(a, b) < 0) {           /* a - b mod p = a + p - b           */
        bn_add(&FE_S, a, &P);
        bn_sub(r, &FE_S, b);
    } else {
        bn_sub(r, a, b);
    }
}

static int is_inf(const struct jpoint *p)
{
    return bn_is_zero(&p->z);
}

static void set_inf(struct jpoint *p)
{
    bn_zero(&p->x);
    bn_zero(&p->y);
    bn_zero(&p->z);
}

/* --- двоение и прибавление --------------------------------------------- */

/* r = 2p для a = -3. Все чтения p — ДО записей в r: r может быть p. */
static void jdouble(struct jpoint *r, const struct jpoint *p)
{
    if (is_inf(p) || bn_is_zero(&p->y)) {
        set_inf(r);
        return;
    }

    fe_sqr(&W[0], &p->z);                        /* delta = Z^2           */
    fe_sqr(&W[1], &p->y);                        /* gamma = Y^2           */
    fe_mul(&W[2], &p->x, &W[1]);                 /* beta = X*gamma        */
    fe_sub(&W[3], &p->x, &W[0]);                 /* X - delta             */
    fe_add(&W[4], &p->x, &W[0]);                 /* X + delta             */
    fe_mul(&W[5], &W[3], &W[4]);
    fe_add(&W[6], &W[5], &W[5]);
    fe_add(&W[6], &W[6], &W[5]);                 /* alpha = 3(X-d)(X+d)   */
    fe_sqr(&W[7], &W[6]);                        /* alpha^2               */
    fe_add(&W[8], &W[2], &W[2]);                 /* 2*beta                */
    fe_add(&W[8], &W[8], &W[8]);                 /* 4*beta                */
    fe_add(&W[8], &W[8], &W[8]);                 /* 8*beta                */
    fe_sub(&W[9], &W[7], &W[8]);                 /* X3 = alpha^2 - 8beta  */
    fe_add(&W[10], &p->y, &p->z);
    fe_sqr(&W[10], &W[10]);
    fe_sub(&W[10], &W[10], &W[1]);
    fe_sub(&W[11], &W[10], &W[0]);               /* Z3 = (Y+Z)^2-g-d      */
    fe_add(&W[12], &W[2], &W[2]);
    fe_add(&W[12], &W[12], &W[2]);
    fe_add(&W[12], &W[12], &W[2]);               /* 4*beta                */
    fe_sub(&W[13], &W[12], &W[9]);               /* 4*beta - X3           */
    fe_mul(&W[14], &W[6], &W[13]);               /* alpha*(4b - X3)       */
    fe_sqr(&W[15], &W[1]);                       /* gamma^2               */
    fe_add(&W[15], &W[15], &W[15]);
    fe_add(&W[15], &W[15], &W[15]);
    fe_add(&W[15], &W[15], &W[15]);              /* 8*gamma^2             */
    fe_sub(&W[14], &W[14], &W[15]);              /* Y3                    */

    /* p больше не нужен — записываем результат. */
    bn_copy(&r->x, &W[9]);
    bn_copy(&r->y, &W[14]);
    bn_copy(&r->z, &W[11]);
}

/* r = p + q (HAC 2.2.1, общий случай). Чтения p и q — до записей в r:
 * r может совпадать с p (jadd(&acc, &acc, base)). Пул W[] при ветке
 * «одинаковые точки» уже не нужен — jdouble переиспользует его целиком. */
static void jadd(struct jpoint *r, const struct jpoint *p,
                 const struct jpoint *q)
{
    if (is_inf(p)) {
        *r = *q;
        return;
    }
    if (is_inf(q)) {
        *r = *p;
        return;
    }

    fe_sqr(&W[0], &p->z);                        /* Z1Z1                  */
    fe_sqr(&W[1], &q->z);                        /* Z2Z2                  */
    fe_mul(&W[2], &q->x, &W[0]);                 /* U2 = X2*Z1Z1          */
    fe_mul(&W[3], &p->x, &W[1]);                 /* U1 = X1*Z2Z2          */
    fe_sub(&W[4], &W[2], &W[3]);                 /* H                     */
    fe_mul(&W[5], &q->y, &W[0]);
    fe_mul(&W[5], &W[5], &p->z);                 /* S2 = Y2*Z1*Z1Z1       */
    fe_mul(&W[6], &p->y, &W[1]);
    fe_mul(&W[6], &W[6], &q->z);                 /* S1 = Y1*Z2*Z2Z2       */

    if (bn_is_zero(&W[4])) {
        /* H == 0: p == q (двоение) либо p = -q (бесконечность).
         * Значения из пула выше больше не нужны — jdouble вправе
         * перезаписать W[]. */
        if (bn_cmp(&W[5], &W[6]) == 0)
            jdouble(r, p);
        else
            set_inf(r);
        return;
    }

    fe_sub(&W[7], &W[5], &W[6]);
    fe_add(&W[7], &W[7], &W[7]);                 /* rr = 2*(S2-S1)        */
    fe_add(&W[8], &W[4], &W[4]);
    fe_sqr(&W[8], &W[8]);                        /* I = (2H)^2            */
    fe_mul(&W[9], &W[4], &W[8]);                 /* J = H*I               */
    fe_mul(&W[10], &W[3], &W[8]);                /* V = U1*I              */
    fe_sqr(&W[11], &W[7]);                       /* rr^2                  */
    fe_add(&W[12], &W[10], &W[10]);              /* 2V                    */
    fe_sub(&W[11], &W[11], &W[9]);
    fe_sub(&W[11], &W[11], &W[12]);              /* X3 = rr^2 - J - 2V    */
    fe_sub(&W[12], &W[10], &W[11]);              /* V - X3                */
    fe_mul(&W[12], &W[7], &W[12]);               /* rr*(V - X3)           */
    fe_mul(&W[13], &W[6], &W[9]);                /* S1*J                  */
    fe_add(&W[13], &W[13], &W[13]);              /* 2*S1*J                */
    fe_sub(&W[12], &W[12], &W[13]);              /* Y3                    */
    fe_add(&W[13], &p->z, &q->z);                /* последнее чтение p,q  */
    fe_sqr(&W[13], &W[13]);
    fe_sub(&W[13], &W[13], &W[0]);
    fe_sub(&W[13], &W[13], &W[1]);
    fe_mul(&W[13], &W[13], &W[4]);               /* Z3                    */

    bn_copy(&r->x, &W[11]);
    bn_copy(&r->y, &W[12]);
    bn_copy(&r->z, &W[13]);
}

/* Якобиевы → аффинные: z^(p-2) — обращение через Fermat (p простое). */
static int jto_affine(const struct jpoint *p, struct bn *x, struct bn *y)
{
    static struct bn zi, zi2, zi3;

    if (is_inf(p))
        return -1;
    bn_modexp(&zi, &p->z, &P2, &P);
    fe_sqr(&zi2, &zi);
    fe_mul(&zi3, &zi2, &zi);
    fe_mul(x, &p->x, &zi2);
    fe_mul(y, &p->y, &zi3);
    return 0;
}

/* out = k * p (k — 32 байта BE). out может быть p: запись в конце. */
static void jmul(struct jpoint *out, const struct jpoint *p,
                 const uint8_t k[32])
{
    static struct jpoint acc;
    int i, b, started = 0;

    set_inf(&acc);
    for (i = 0; i < 32; i++) {
        for (b = 7; b >= 0; b--) {
            int bit = (k[i] >> b) & 1;

            if (!started) {                      /* старшие нули пропуск  */
                if (!bit)
                    continue;
                started = 1;
            }
            jdouble(&acc, &acc);
            if (bit)
                jadd(&acc, &acc, p);
        }
    }
    *out = acc;
}

/* --- публичный API ------------------------------------------------------ */

int p256_valid(const uint8_t pt[65])
{
    static struct bn x, y, l, r, t;

    p256_init();
    if (pt[0] != 0x04)
        return 0;                                /* только uncompressed   */
    bn_from_be(&x, pt + 1, 32);
    bn_from_be(&y, pt + 33, 32);
    if (bn_cmp(&x, &P) >= 0 || bn_cmp(&y, &P) >= 0)
        return 0;
    /* y^2 == x^3 - 3x + b (mod p) */
    fe_sqr(&l, &y);
    fe_sqr(&r, &x);
    fe_mul(&r, &r, &x);                          /* x^3                   */
    fe_add(&t, &x, &x);
    fe_add(&t, &t, &x);                          /* 3x                    */
    fe_sub(&r, &r, &t);                          /* x^3 - 3x              */
    fe_add(&r, &r, &BV);                         /* + b                   */
    return bn_cmp(&l, &r) == 0;
}

void p256_make_pub(const uint8_t priv[32], uint8_t pub[65])
{
    static struct bn k, kt, rx, ry;
    uint8_t kb[32];

    p256_init();
    bn_from_be(&k, priv, 32);
    if (bn_is_zero(&k))
        bn_setu32(&k, 1);                        /* SIMPLIFIED: шанс 0    */
    if (bn_cmp(&k, &N) >= 0) {                   /* приводим mod n        */
        bn_mod(&kt, &k, &N);
        if (bn_is_zero(&kt))
            bn_setu32(&kt, 1);
        bn_copy(&k, &kt);
    }
    if (bn_to_be(&k, kb, 32) != 0)
        memset(kb, 0, 32);
    jmul(&ACC1, &GJ, kb);
    pub[0] = 0x04;
    if (jto_affine(&ACC1, &rx, &ry) != 0) {      /* k>=1 → не бесконечность */
        memset(pub + 1, 0, 64);
        return;
    }
    bn_to_be(&rx, pub + 1, 32);
    bn_to_be(&ry, pub + 33, 32);
}

int p256_ecdh(const uint8_t priv[32], const uint8_t peer[65],
              uint8_t out[32])
{
    static struct bn k, kt, rx, ry, px, py;
    uint8_t kb[32];

    p256_init();
    if (!p256_valid(peer))
        return -1;
    bn_from_be(&k, priv, 32);
    if (bn_is_zero(&k))
        return -1;
    if (bn_cmp(&k, &N) >= 0) {
        bn_mod(&kt, &k, &N);
        if (bn_is_zero(&kt))
            return -1;
        bn_copy(&k, &kt);
    }
    if (bn_to_be(&k, kb, 32) != 0)
        return -1;

    bn_from_be(&px, peer + 1, 32);
    bn_from_be(&py, peer + 33, 32);
    bn_copy(&PT_IN.x, &px);
    bn_copy(&PT_IN.y, &py);
    bn_setu32(&PT_IN.z, 1);
    jmul(&ACC1, &PT_IN, kb);
    if (jto_affine(&ACC1, &rx, &ry) != 0)
        return -1;
    return bn_to_be(&rx, out, 32);
}

/* --- ECDSA -------------------------------------------------------------- */

/* DER INTEGER из *pp (с проверками границ: это НЕ доверенный вход). */
static int der_int(const uint8_t **pp, const uint8_t *end, struct bn *out)
{
    const uint8_t *p = *pp;
    int len = 0, n, i;

    if (p >= end || *p != 0x02)
        return -1;
    p++;
    if (p >= end)
        return -1;
    if (*p & 0x80) {                             /* длинная форма длины   */
        n = *p & 0x7f;
        p++;
        if (n < 1 || n > 4 || p + n > end)
            return -1;
        for (i = 0; i < n; i++)
            len = (len << 8) | *p++;
    } else {
        len = *p++;
    }
    if (len < 1 || len > 64 || p + len > end)
        return -1;
    bn_from_be(out, p, len);
    *pp = p + len;
    return 0;
}

int p256_ecdsa_verify(const uint8_t pub[65], const uint8_t *hash, int hashlen,
                      const uint8_t *der, int derlen)
{
    static struct bn rb, sb, wv, u1, u2, hb, xa, ya, xm;
    static struct bn px, py;
    const uint8_t *p = der, *end = der + derlen;
    uint8_t b1[32], b2[32], h32[32];
    int take;

    /* FIPS 186-4 §6.4: если хеш длиннее порядка кривой, берутся ЛЕВЫЕ
     * биты. У P-256 порядок 256 бит, поэтому SHA-384/SHA-512 обрезаются
     * слева до 32 байт, а более короткий хеш дополняется нулями СПРАВА
     * (bn_from_be читает big-endian, ведущие нули не значащи). */
    take = hashlen > 32 ? 32 : hashlen;
    memset(h32, 0, 32);
    if (take > 0)
        memcpy(h32, hash, (size_t)take);

    p256_init();

    /* SEQUENCE { INTEGER r, INTEGER s } — строго, с точным совпадением
     * длины: подпись приходит из TLS и лишние байты нас не радуют. */
    if (end - p < 2 || p[0] != 0x30)
        return 0;
    if (p[1] & 0x80)                            /* длинная форма: для    */
        return 0;                               /* P-256 сигнатуры (≤72) */
    if (p + 2 + p[1] != end || p[1] < 4)        /* не бывает              */
        return 0;
    p += 2;
    if (der_int(&p, end, &rb) != 0 ||
        der_int(&p, end, &sb) != 0 || p != end)
        return 0;
    if (bn_is_zero(&rb) || bn_is_zero(&sb))
        return 0;
    if (bn_cmp(&rb, &N) >= 0 || bn_cmp(&sb, &N) >= 0)
        return 0;
    if (!p256_valid(pub))
        return 0;

    /* w = s^(n-2) mod n (Fermat, n простое); u1 = hash*w, u2 = r*w */
    bn_modexp(&wv, &sb, &NM2, &N);
    bn_from_be(&hb, h32, 32);
    bn_modmul(&u1, &hb, &wv, &N);
    bn_modmul(&u2, &rb, &wv, &N);

    /* R = u1*G + u2*Q */
    if (bn_to_be(&u1, b1, 32) != 0 || bn_to_be(&u2, b2, 32) != 0)
        return 0;
    jmul(&ACC1, &GJ, b1);
    bn_from_be(&px, pub + 1, 32);
    bn_from_be(&py, pub + 33, 32);
    bn_copy(&PT_IN.x, &px);
    bn_copy(&PT_IN.y, &py);
    bn_setu32(&PT_IN.z, 1);
    jmul(&ACC2, &PT_IN, b2);
    jadd(&ACC1, &ACC1, &ACC2);
    if (jto_affine(&ACC1, &xa, &ya) != 0)       /* R = бесконечность → нет */
        return 0;

    /* признак успеха: x(R) mod n == r */
    bn_mod(&xm, &xa, &N);
    return bn_cmp(&xm, &rb) == 0 ? 1 : 0;
}
