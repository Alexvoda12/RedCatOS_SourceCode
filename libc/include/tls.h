/* tls.h — клиент TLS 1.2 для https:// (docs §13.14).
 *
 * ЗАЧЕМ: RedCatOS умеет http, но мир переходит на https; curl должен
 * уметь открывать https://portal.itgen.io без какой-либо поддержки со
 * стороны ядра — весь TLS живёт в userland (libc), поверх обычных
 * send/recv. Реализован ровно тот профиль, который нужен для выхода
 * в интернет «своими руками»:
 *
 *   · TLS 1.2, без TLS 1.3 (сервер честно получает alert при попытке);
 *   · три набора: ECDHE-RSA-AES128-GCM-SHA256 (0xC02F — основной),
 *     ECDHE-ECDSA-AES128-GCM-SHA256 (0xC02B), AES128-GCM-SHA256 (0x009C,
 *     kRSA — запасной, нужен тесту openssl s_server);
 *   · кривая только secp256r1 (P-256); подписи — rsa_pkcs1_sha256 и
 *     ecdsa_secp256r1_sha256 (без PSS — не реализован, и сервер не
 *     обязан его выбирать, если мы его не offer'им);
 *   · PRF — P_SHA256 (единственный для этих наборов).
 *
 * ЧЕГО СОЗНАТЕЛЬНО НЕТ (SIMPLIFIED, честно записано в docs §13.14/§13.15):
 *   · проверки СРОКОВ действия сертификатов и отзыва (CRL/OCSP) — в
 *     системе нет часов, сверять notBefore/notAfter не с чем; цепочка,
 *     имя хоста и подписи при этом проверяются (§13.15, x509.c);
 *   · session tickets, renegotiation, SNI-переиспользования, ALPN;
 *   · non-constant-time эллиптических операций (см. p256.h);
 *   · записи больше 16 КиБ и фрагментация application data (лимит
 *     RFC — 2^14, ровно наш потолок).
 *
 * ПОТОКОБЕЗОПАСНОСТЬ: как вся libc — нет (все рабочие буферы
 * файловые static'и: user-стек всего 16 КиБ, а рекурсивных кадров
 * bignum/P-256 хватило бы, чтобы его сломать). Один TLS-клиент на
 * процесс — и всё будет работать.
 *
 * ПАМЯТЬ (все буферы — static в tls.c):
 *   rx 16 КиБ + hs 16 КиБ + app 16 КиБ + tx 4 КиБ ≈ 55 КиБ BSS,
 *  привязываются только к бинарнику curl (спец-правило в Makefile).
 */
#ifndef EDU_TLS_H
#define EDU_TLS_H

#include "stdint.h"
#include "x509.h"

/* --- наборы шифров (коды CipherSuite из IANA registry) ------------------- */
#define TLS_C_ECDHE_RSA   0xC02F  /* ECDHE-RSA-AES128-GCM-SHA256         */
#define TLS_C_ECDHE_ECDSA 0xC02B  /* ECDHE-ECDSA-AES128-GCM-SHA256       */
#define TLS_C_RSA         0x009C  /* AES128-GCM-SHA256 (kRSA)            */

/* --- состояния конечного автомата рукопожатия --------------------------- */
#define TLS_ST_INIT     0          /* отправили ClientHello               */
#define TLS_ST_WAIT_SH  1          /* ждём ServerHello                    */
#define TLS_ST_WAIT_CERT 2         /* ждём Certificate                    */
#define TLS_ST_WAIT_SKE 3          /* ждём ServerKeyExchange (только ECDHE) */
#define TLS_ST_WAIT_SHD 4          /* ждём ServerHelloDone (и CertificateRequest) */
#define TLS_ST_WAIT_CCS 5          /* отправили свой полёт, ждём CCS      */
#define TLS_ST_WAIT_FIN 6          /* ждём Finished                       */
#define TLS_ST_OK       7          /* рукопожатие завершено               */
#define TLS_ST_ERROR    (-1)

/* --- состояние соединения ------------------------------------------------
 * Открытая память целиком здесь; буферы (rx/hs/app/tx) — файловые
 * static'и в tls.c, по одному набору на процесс (см. шапку tls.h).
 * peer — разобранный leaf-сертификат (для проверки SKE и вывода -v). */
struct tls {
    int   fd;
    int   state;                    /* TLS_ST_*                            */
    int   cipher;                   /* выбранный набор (0 — ещё не выбран) */
    int   ccs_sent;                 /* после своего CCS записи шифруются   */
    int   rx_enc;                   /* после серверного CCS — принимаем AEAD */
    int   need_cert;                /* сервер просил Certificate (клиентский) */
    uint8_t crand[32], srand[32];   /* client/server random                 */
    uint8_t pms[48];                /* premaster: 32 (ECDHE) или 48 (kRSA) */
    int    pmslen;
    uint8_t ms[48];                 /* master secret                        */
    uint8_t ckey[16], skey[16];     /* ключи записи (AES-128)               */
    uint8_t civ[4], siv[4];         /* имплицитные nonce (IV)               */
    uint64_t wseq, rseq;            /* № записи исходящей/входящей          */
    uint8_t eph_priv[32];           /* наш эфемерный ECDHE-ключ             */
    uint8_t eph_pub[65];            /* наша открытая точка                  */
    uint8_t srv_eph[65];            /* серверная эфемерная точка из SKE     */
    struct x509_pub peer;           /* leaf-сертификат сервера              */
    char   err[128];                /* текст ошибки (curl показывает в (35)) */
    char   cipher_name[40];         /* имя набора для -v                   */
    /* --- проверка сертификатов (§13.15) --------------------------------- */
    int   insecure;                 /* -k: проверку цепочки пропустить     */
    const char *cafile;             /* --cacert: своя пачка корней          */
    int   verify_failed;            /* отказ при проверке (curl → код 60)  */
    char  verify_err[96];           /* объяснение отказа                    */
    char  verify_msg[48];           /* статус для -v                       */
    char  sni[128];                 /* SNI: имя хоста и для проверки тоже  */
};

/* Полное рукопожатие поверх уже установленного TCP-соединения fd.
 * sni — имя сервера (SNI; может быть NULL, но тогда часть сайтов
 * ответит чужим сертификатом). 0 — готовы, -1 — ошибка (t->err). */
int tls_handshake(struct tls *t, int fd, const char *sni);

/* Прочитать расшифрованные данные: >0 — байт, 0 — EOF (close_notify
 * или обрыв на границе записи), -1 — ошибка (подделка, обрыв внутри
 * записи; текст в t->err). Аналог recv. */
int tls_read(struct tls *t, void *buf, int len);

/* Отправить данные (кусок ≤ 4 КиБ на запись): отправлено, либо -1. */
int tls_write(struct tls *t, const void *buf, int len);

const char *tls_error(const struct tls *t);   /* текст ошибки              */
const char *tls_cipher(const struct tls *t);  /* "ECDHE-RSA-AES128-GCM..." */
const char *tls_subject(const struct tls *t); /* CN сертификата сервера    */
const char *tls_issuer(const struct tls *t);  /* CN издателя               */

/* Проверка цепочки сертификатов (§13.15): по умолчанию ВКЛЮЧЕНА.
 * tls_set_insecure(t, 1) — «как curl -k»: рукопожатие идёт, а цепочка и
 * имя хоста не проверяются (только ServerKeyExchange — как раньше —
 * проверяется всегда: без него нет защиты от подмены ключа). Вызывать
 * ДО tls_handshake (флаги переживают memset внутри handshake). */
void tls_set_insecure(struct tls *t, int on);
/* Своя пачка сертификатов вместо /etc/ssl/cert.pem (как curl --cacert);
 * NULL — снова по умолчанию. Строка должна жить до конца рукопожатия. */
void tls_set_cafile(struct tls *t, const char *path);
/* Статус проверки для -v: "SSL certificate verify ok" либо
 * "certificate not verified (-k given)". */
const char *tls_verify_msg(const struct tls *t);

/* Автономная самопроверка крипты по контрольным векторам (SHA-256,
 * HMAC, AES, GCM, bignum, P-256, ECDSA, ECDH, RSA, X.509) — печатает
 * результат и возвращает число провалов (0 = всё сошлось).
 * Запускается из curl --selftest; сеть НЕ нужна. */
int tls_selftest(void);

#endif /* EDU_TLS_H */
