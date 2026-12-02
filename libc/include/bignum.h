/* bignum.h — целые числа для RSA/ECDSA/P-256 (docs §13.14).
 *
 * КОНСТРУКЦИЯ: числа little-endian по 32-битным словам + явная длина
 * len (значащих слов; старшие нулевые слова не хранятся и НЕ читаются).
 * Потолок — BN_WORDS = 128 слов = 4096 бит: этого хватает на RSA-4096
 * и с запасом на любые промежуточные удвоения (полный результат
 * произведения — struct bn2, 256 слов).
 *
 * ГДЕ ЭТО НУЖНО:
 *   · RSA: проверка подписи ServerKeyExchange и «шифрование» premaster
 *     (kRSA) — это modexp с показателем e=65537;
 *   · ECDSA: обращение по модулю простого n кривой P-256 (через
 *     Fermat'а: a^(-1) = a^(n-2), n — простое);
 *   · полевая арифметика P-256 (mod p) — те же примитивы, но на 8
 *     словах: длиновые циклы делают «маленькие» операции быстрыми.
 *
 * СКОРОСТЬ: умножение — школьное (u64-аккулятор), свёртка по модулю —
 * битовая (сдвиг+сравнение+вычитание на каждый бит): медленно по
 * учебным меркам, зато без Монтгомери и деления Кнута — и для
 * однократной проверки подписи его хватает с большим запасом (см.
 * замеры в docs §13.14).
 *
 * ПРАВИЛА АЛИАСИНГА (нарушение = молчаливая порча):
 *   · bn_mul: выход r НЕ должен быть a или b (bn2 против bn — по
 *     размеру и так не совпадают);
 *   · bn_mod/bn_mod2: r может быть a, но НЕ m (модуль читается целиком);
 *   · bn_modexp: r не должен быть ни ex, ни m (base — можно: рабочая
 *     копия делается внутри).
 *
 * ПОТОКОБЕЗОПАСНОСТЬ: внутри bn_modexp — статические рабочие буферы
 * (как и во всей нашей libc: printf, sh — однопоточные). */
#ifndef EDU_BIGNUM_H
#define EDU_BIGNUM_H

#include "stdint.h"

#define BN_WORDS 128                 /* 4096 бит — максимум модуля      */

struct bn {
    uint32_t w[BN_WORDS];
    int      len;                    /* значащих слов (0..BN_WORDS)     */
};

struct bn2 {                         /* удвоенный результат произведения */
    uint32_t w[2 * BN_WORDS];
    int      len;
};

void bn_zero(struct bn *a);
void bn_setu32(struct bn *a, uint32_t v);
void bn_copy(struct bn *d, const struct bn *s);
int  bn_is_zero(const struct bn *a);

/* big-endian байты <-> число (n — байт; from_be принимает ровно n). */
void bn_from_be(struct bn *a, const uint8_t *p, int n);
int  bn_to_be(const struct bn *a, uint8_t *p, int n);   /* 0 ок, -1 не влезло */

int  bn_cmp(const struct bn *a, const struct bn *b);    /* -1, 0, +1      */
int  bn_bits(const struct bn *a);                       /* битов (0 если 0) */
int  bn_getbit(const struct bn *a, int i);

void bn_add(struct bn *r, const struct bn *a, const struct bn *b);
void bn_sub(struct bn *r, const struct bn *a, const struct bn *b); /* a >= b */
void bn_mul(struct bn2 *r, const struct bn *a, const struct bn *b);
void bn_mod(struct bn *r, const struct bn *a, const struct bn *m);
void bn_mod2(struct bn *r, const struct bn2 *a, const struct bn *m);
void bn_modmul(struct bn *r, const struct bn *a, const struct bn *b,
               const struct bn *m);
void bn_modexp(struct bn *r, const struct bn *base, const struct bn *ex,
               const struct bn *m);

#endif /* EDU_BIGNUM_H */
