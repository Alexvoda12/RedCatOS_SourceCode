/* x509.h — разбор X.509 и ПРОВЕРКА ЦЕПОЧКИ сертификатов (docs §13.15).
 *
 * ЗАЧЕМ РАСШИРИЛИ: раньше от сертификата TLS нужен был ОДИН ключ —
 * проверить подпись ServerKeyExchange (§13.14). Этого хватало, чтобы
 * выяснить «чьим ключом подписан ServerKeyExchange», но НЕ хватало, чтобы
 * выяснить, заслуживает ли этот ключ доверия: цепочка не верифицировалась
 * (постоянный `curl -k`). Теперь разбираем всё, что нужно для настоящей
 * проверки:
 *   · subjectPublicKeyInfo — открытый ключ (RSA или EC P-256);
 *   · subject и issuer ЦЕЛИКОМ (не только CN) — чтобы сверять
 *     «кто кем подписан» без догадок;
 *   · подпись самого сертификата (алгоритм + байты) и указатель на
 *     tbsCertificate — чтобы эту подпись проверять;
 *   · basicConstraints («я — CA») и subjectAltName (имена хостов).
 *
 * ЧЕГО НЕТ (честный SIMPLIFIED, docs §13.15): сроки действия НЕ
 * проверяются — в системе нет ни RTC, ни sys_time, сверять notBefore/
 * notAfter не с чем; CRL/OCSP — не реализованы; SHA-1 и RSA-PSS в
 * подписях не поддерживаются (SHA-1 отозван, PSS — отдельная большая
 * тема); ECDSA — только P-256, поэтому у корней P-384 (Google, SSL.com)
 * якорем доверия кладётся промежуточный P-256-сертификат — пиннинг,
 * см. шапку /etc/ssl/cert.pem.
 *
 * Вход — НЕ доверенные байты: каждый TLV проходит проверку границ.
 */
#ifndef EDU_X509_H
#define EDU_X509_H

#include "stdint.h"

#define X509_KEY_NONE 0
#define X509_KEY_RSA  1
#define X509_KEY_EC   2        /* только P-256 (prime256v1)              */

/* Хеши, которые мы понимаем в подписях сертификатов. SHA-1/PSS — нет:
 * если издатель подписал чем-то из этого, цепочка честно отвергается
 * с объяснением, а не «пропускается молча». */
#define X509_H_SHA256 256
#define X509_H_SHA384 384
#define X509_H_SHA512 512

#define X509_NAME_MAX 168      /* каноническая строка Name                */
#define X509_SAN_MAX  4        /* dNSName-записей subjectAltName          */
#define X509_IP_MAX   2        /* iPAddress-записей (IPv4)                */
#define X509_CHAIN_MAX 5       /* сертификатов в цепочке от сервера       */

/* Открытый ключ + CN'ы (как раньше: CN — для вывода -v). */
struct x509_pub {
    int type;                  /* X509_KEY_*                             */
    /* RSA: модуль и открытая экспонента (сырые байты BE)               */
    uint8_t n[512];
    int nlen;
    uint8_t e[8];
    int elen;
    /* EC: 04||X||Y (65 байт), если type == X509_KEY_EC                  */
    uint8_t ec[65];
    /* CN subject и CN issuer (для -v); пустые строки, если нет          */
    char cn[64];
    char issuer[64];
};

/* Полный разбор сертификата: всё, что нужно для проверки цепочки. */
struct x509_cert {
    struct x509_pub pub;       /* открытый ключ + CN'ы                     */
    /* Канонические имена — «C=..,O=..,CN=..», в нижнем регистре: сверка
     * issuer(child) == subject(parent) идёт по ним (RFC 4518 в грубом
     * приближении: регистр не важен, порядок RDN — важен). */
    char subject[X509_NAME_MAX];
    char issuer[X509_NAME_MAX];
    int  is_ca;                /* basicConstraints cA=TRUE                */
    char san[X509_SAN_MAX][64]; /* dNSName из subjectAltName              */
    int  nsan;
    uint8_t ip[X509_IP_MAX][4]; /* iPAddress (IPv4) из того же расширения */
    int  nip;
    int  sig_hash;             /* X509_H_*: чем подписан ЭТОТ сертификат  */
    uint8_t sig[512];          /* подпись (BIT STRING без unused bits)    */
    int  siglen;
    /* tbsCertificate (то, что подписано) — УКАЗАТЕЛЬ в DER-буфер
     * вызывающего: тот обязан жить до конца проверки (у нас так и есть:
     * цепочка от сервера — файловые static'и в tls.c). */
    const uint8_t *tbs;
    int  tbslen;
};

/* Разбор: 0 — ок, -1 — ошибка (тогда out не гарантирован).
 * x509_parse — «старый» интерфейс: только ключ + CN (нужен SKE).
 * x509_parse_cert — полный, для цепочки. */
int x509_parse(const uint8_t *der, int len, struct x509_pub *out);
int x509_parse_cert(const uint8_t *der, int len, struct x509_cert *out);

/* Открытое RSA-«шифрование»: out = in^e mod n (нужно kRSA-ветке TLS).
 * 0 — ок, -1 — отказ. out — ровно k->nlen байт. */
int x509_rsa_public(const struct x509_pub *k, const uint8_t *in, int inlen,
                    uint8_t *out);

/* Проверка подписи: подпись sig под hash (hash_id — X509_H_*, hashlen —
 * его длина) проверяется открытым ключом key. RSA — PKCS#1 v1.5 с
 * DigestInfo, EC — ECDSA-P-256 (хеш длиннее 32 байт обрезается слева).
 * 1 — верна, 0 — нет. */
int x509_verify_sig(const struct x509_pub *key, int hash_id,
                    const uint8_t *hash, int hashlen,
                    const uint8_t *sig, int siglen);

/* Хранилище корней по умолчанию (лежит в rootfs, docs §13.15). */
#define X509_CA_DEFAULT "\\etc\\ssl\\cert.pem"

/* Проверка цепочки, присланной сервером, против хранилища корней.
 *   certs/lens/n — DER-цепочка от сервера, certs[0] — leaf;
 *   name         — имя хоста из URL (сверяется с SAN/CN leaf'а);
 *   cafile       — PEM с доверенными сертификатами (NULL = по умолчанию);
 *   err/errmax   — сюда пишется объяснение отказа.
 * 0 — цепочке доверяем, -1 — отказ. Работа через файловые static'и,
 * один вызов за раз — как и весь TLS («один клиент на процесс»). */
int x509_verify_chain(const uint8_t *const *certs, const int *lens, int n,
                      const char *name, const char *cafile,
                      char *err, int errmax);

#endif /* EDU_X509_H */
