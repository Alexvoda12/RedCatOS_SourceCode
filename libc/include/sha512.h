/* sha512.h — SHA-512 и SHA-384 (FIPS 180-4) для проверки сертификатов.
 *
 * ЗАЧЕМ ВТОРОЙ ХЕШ: TLS 1.2 живёт на SHA-256 (все наши наборы — P_SHA256,
 * транскрипт, Finished), но у сертификатов СВОЯ алгебра подписей, и там
 * хеш выбирает издатель, а не клиент. Реальный пример, на котором этот
 * модуль и появился: цепочка opencode.ai (Google Trust Services) —
 * промежуточный сертификат WE1 подписан `ecdsa-with-SHA384`, и без
 * SHA-384 цепочку до корня не поднять ни при каких настройках. Плюс
 * `sha512WithRSAEncryption` у части корней (DigiCert и другие).
 *
 * SHA-384 — тот же алгоритм, что SHA-512: те же 80 раундов и те же
 * константы K, отличаются только IV (свои первые 8 простых) и длина
 * вывода (48 байт вместо 64). Поэтому обе вариации живут в одном .c и
 * используют общий контекст: инициализируй нужным IV, выведи нужное
 * число байт.
 *
 * Как и sha256.c: без malloc и без глобального состояния вне ctx.
 */
#ifndef EDU_SHA512_H
#define EDU_SHA512_H

#include "stdint.h"

/* Контекст наращиваемого хеша: h — 8 слов состояния по 64 бита,
 * buf — недокачанный блок в 128 байт. Прямое чтение полей не
 * предполагается — только init/update/final. */
struct sha512_ctx {
    uint64_t h[8];             /* 8 слов состояния (IV — в .c)              */
    uint64_t total;            /* всего байт во всех update'ах              */
    uint8_t  buf[128];         /* хвост < 128 байт                          */
    int      n;                /* сколько байт лежит в buf                  */
};

void sha512_init(struct sha512_ctx *c);   /* IV: квадратных корней 2..19    */
void sha384_init(struct sha512_ctx *c);   /* IV: квадратных корней 23..53   */
void sha512_update(struct sha512_ctx *c, const void *data, int len);
/* Вывод в 64 байта (SHA-512) либо в 48 (SHA-384: тот же контекст,
 * хеш обрезается слева — FIPS 180-4 §5.3.6). */
void sha512_final(struct sha512_ctx *c, uint8_t out[64]);
void sha384_final(struct sha512_ctx *c, uint8_t out[48]);

/* Однострочники: init+update+final. */
void sha512(const void *data, int len, uint8_t out[64]);
void sha384(const void *data, int len, uint8_t out[48]);

#endif /* EDU_SHA512_H */
