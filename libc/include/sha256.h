/* sha256.h — SHA-256 и HMAC-SHA256 для TLS (docs §13.14).
 *
 * Зачем своя реализация: TLS без хеша не существует — это и транскрипт
 * рукопожатия, и Finished, и PRF ключевого расписания, и подписи
 * ServerKeyExchange. md5/sha1 в проекте не было, SHA-256 (FIPS 180-4)
 * — единственный хеш, который нужен для наших шифров (все три набора
 * ECDHE-RSA/ECDHE-ECDSA/RSA-AES128-GCM используют P_SHA256).
 *
 * Применение вне TLS тоже возможно (это чистый хеш без зависимостей),
 * но первым потребителем пока только libc/src/tls.c. */
#ifndef EDU_SHA256_H
#define EDU_SHA256_H

#include "stdint.h"

/* Контекст наращиваемого хеша: h — состояние, buf — недокачанный блок.
 * Прямое чтение полей не предполагается — только init/update/final. */
struct sha256_ctx {
    uint32_t h[8];             /* 8 слов состояния (IV — в .c)              */
    uint64_t total;            /* всего байт во всех update'ах              */
    uint8_t  buf[64];          /* хвост < 64 байт                           */
    int      n;                /* сколько байт лежит в buf                  */
};

void sha256_init(struct sha256_ctx *c);
void sha256_update(struct sha256_ctx *c, const void *data, int len);
void sha256_final(struct sha256_ctx *c, uint8_t out[32]);
/* Однострочник: init+update+final. */
void sha256(const void *data, int len, uint8_t out[32]);

/* HMAC-SHA256 (RFC 2104): ipad/opad, две проходки по хешу. */
void hmac_sha256(const void *key, int klen, const void *data, int len,
                 uint8_t out[32]);

#endif /* EDU_SHA256_H */
