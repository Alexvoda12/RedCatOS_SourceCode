/* gcm.h — AES-128-GCM (NIST SP 800-38D), AEAD для TLS records.
 *
 * GCM = CTR-шифрование + GHASH-контроль аутентичности. В TLS 1.2
 * (RFC 5246 §6.2.3.3) nonce записи = 4-байтовый «имплицитный» IV ключа
 * + 8-байтовый «эксплицитный» (= номер записи), а под AAD берётся
 * управляющая информация записи: seq(8) || type(1) || version(2) ||
 * length(2). Сборка этих кусков — забота tls.c, здесь чистая AEAD-
 * примитива: дай ключ, nonce, AAD и текст.
 *
 * Возврат: seal — всегда 0; open — 0 (тег сошёлся) или -1 (подделка
 * или порча: данные НЕ расшифровываются в out). */
#ifndef EDU_GCM_H
#define EDU_GCM_H

#include "stdint.h"

int aes128_gcm_seal(const uint8_t key[16], const uint8_t nonce[12],
                    const uint8_t *aad, int aadlen,
                    const uint8_t *pt, int ptlen,
                    uint8_t *ct, uint8_t tag[16]);

int aes128_gcm_open(const uint8_t key[16], const uint8_t nonce[12],
                    const uint8_t *aad, int aadlen,
                    const uint8_t *ct, int ctlen,
                    uint8_t *pt, const uint8_t tag[16]);

#endif /* EDU_GCM_H */
