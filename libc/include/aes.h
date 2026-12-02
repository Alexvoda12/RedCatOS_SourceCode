/* aes.h — AES-128 (FIPS 197), только шифрование: AES-GCM (единственный
 * набор данных, который мы поддерживаем в TLS) использует ровно одну
 * операцию — CTR-режим поверх шифрования блока. Расшифрование блока
 * (для CBC) не нужно, а раунд-ключи расшифрования не нужны тем более.
 *
 * Использование:
 *     struct aes128 k;
 *     aes128_init(&k, key16);
 *     aes128_encrypt(&k, block_in, block_out);
 */
#ifndef EDU_AES_H
#define EDU_AES_H

#include "stdint.h"

/* 11 раунд-ключей × 4 слова (всего 44 слова = 176 байт). */
struct aes128 {
    uint32_t rk[44];
};

void aes128_init(struct aes128 *k, const uint8_t key[16]);
void aes128_encrypt(const struct aes128 *k, const uint8_t in[16],
                    uint8_t out[16]);

#endif /* EDU_AES_H */
