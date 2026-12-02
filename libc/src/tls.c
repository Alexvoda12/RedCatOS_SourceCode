/* tls.c — рукопожатие TLS 1.2: полный клиент поверх обычных send/recv
 * (docs §13.14). Реализация полностью userland'овая: ядро про TLS не
 * знает ничего, curl просто подключает TCP и передаёт fd сюда.
 *
 * ЧТО РЕАЛИЗОВАНО (профиль под реальные сайты, см. шапку tls.h):
 *   ClientHello → ServerHello → [CertificateRequest] Certificate →
 *   [ServerKeyExchange] ServerHelloDone → ClientKeyExchange → CCS →
 *   Finished → CCS → Finished → {application data}
 *
 * КАК УСТРОЕНО (по RFC 5246 + 4492 + 5289):
 *   · транскрипт — SHA-256 всех handshake-сообщений; Finished =
 *     PRF(master_secret, "client/server finished", Hash(транскрипт))[0..12];
 *   · ключи — PRF(pms, "master secret", crand||srand), затем
 *     PRF(ms, "key expansion", srand||crand) → AES-128 ключи + 4-байтные
 *     имплицитные nonce для GCM (nonce = iv || be64(seq), AAD = запись);
 *   · premaster: ECDHE — X-координата общего секрета, 32 байта
 *     фиксированной длины (RFC 4492 §5.10); kRSA — 03 03 || 46 rand,
 *     зашифрованный открытым ключом сертификата (PKCS#1 v1.5 type 2);
 *   · подпись ServerKeyExchange обязана сойтись: RSA — PKCS#1 v1.5 с
 *     DigestInfo(SHA-256), ECDSA — через P-256 (p256_ecdsa_verify).
 *
 * ЧЕГО НЕТ И ПОЧЕМУ (SIMPLIFIED, подробно — docs §13.14):
 *   · цепочка сертификатов НЕ верифицируется («как curl -k»): наша
 *     защита — проверка подписи SKE свежим leaf-ключом, этого довольно,
 *     чтобы подмена ключа на пути требовала взлома самой подписи;
 *   · session tickets / renegotiation / TLS 1.3 — не offer'им и ошибку
 *     объясняем словами, а не номером;
 *   · энтропия — RDRAND, если CPU его умеет, иначе джиттер rdtsc
 *     (см. tls_rand): для учебной ОС достаточно, но не криптографично;
 *   · constant-time нет (см. p256.h).
 *
 * ПАМЯТЬ: все буферы — файловые static'и (rx/hs/app/tx ≈ 55 КиБ BSS):
 * user-стек 16 КиБ не пережил бы даже одного кадра bn_modexp с
 * рекурсией, не говоря о jadd/jdouble с точками по 1.5 КиБ.
 *
 * ПОТОКОБЕЗОПАСНОСТЬ: нет (один статический транскрипт, один набор
 * буферов) — как и во всей libc. Один TLS-клиент на процесс.
 */
#include "tls.h"
#include "sha256.h"
#include "sha512.h"
#include "aes.h"
#include "gcm.h"
#include "bignum.h"
#include "p256.h"
#include "x509.h"
#include "string.h"
#include "stdio.h"      /* printf — только в tls_selftest                  */
#include "net.h"        /* send/recv                                      */
#include "syscall.h"    /* close                                          */

/* --- протокольные константы ---------------------------------------------- */

#define REC_CCS     20
#define REC_ALERT   21
#define REC_HS      22
#define REC_APP     23

#define REC_MAX     16416   /* тело записи: 2^14 + nonce_exp(8) + tag(16) */
#define HS_MAX      16384   /* накопление handshake-сообщений             */
#define APP_MAX     16384   /* расшифрованные данные приложения           */
#define TX_MAX      4096    /* максимум plaintext за раз (HTTP ≤ 2048)     */

/* --- файловые буферы (см. шапку) ----------------------------------------- */

static uint8_t rx_buf[REC_MAX];          /* тело принятой записи          */
static uint8_t hs_buf[HS_MAX];           /* handshake, накопленный         */
static int     hs_len;                   /* сколько лежит в hs_buf         */
static uint8_t app_buf[APP_MAX];         /* расшифрованные данные          */
static int     app_len, app_pos;
static uint8_t tx_enc[5 + 8 + TX_MAX + 16];  /* запись на отправку         */
static uint8_t hs_msg[4 + 600];          /* собираемое handshake-сообщение */
static uint8_t rsa_pad[512];             /* PKCS#1 блок (kRSA)             */
static struct sha256_ctx hs_tr;          /* транскрипт рукопожатия         */
static int     rx_eof;                   /* close_notify или EOF           */
/* Цепочка сертификатов сервера (DER): лежит файловым static'ом, а не в
 * struct tls — её читает проверка цепочки (x509_verify_chain, §13.15).
 * 3 КиБ на сертификат: реальные leaf/промежуточные — 1..2,5 КиБ. */
static uint8_t g_certs[X509_CHAIN_MAX][3072];
static int     g_certlen[X509_CHAIN_MAX];

/* Трассировка протокола — только хост-отладка (tools/tls_hosttest.c
 * собирается с -DTLS_HOSTTRACE): в госте макрос превращается в пустоту,
 * ноль байт в образе. Печатает всё, что ходит по проводу. */
#ifdef TLS_HOSTTRACE
extern int printf(const char *fmt, ...);
static void txdump(const char *dir, int type, int ver, const uint8_t *p, int n)
{
    int i;

    printf("%s type=%d ver=%02x%02x len=%d", dir, type,
           ver >> 8, ver & 0xff, n);
    if (n > 0 && type == 22)                  /* handshake: первый байт — msg */
        printf(" hs=%d", p[0]);
    printf("  ");
    for (i = 0; i < n && i < 256; i++)
        printf("%02x", p[i]);
    printf("\n");
}
#define TRACE_DIR(tx, ty, ve, p, n) txdump((tx), (ty), (ve), (p), (n))
#else
#define TRACE_DIR(tx, ty, ve, p, n) ((void)0)
#endif

/* --- текст ошибок ---------------------------------------------------------
 * snprintf в libc нет, поэтому ошибки собираются вручную (важно для
 * диагностики из curl (35): «что именно не сошлось»). */

static int eput(char *dst, int cap, int pos, const char *s)
{
    while (*s && pos < cap - 1)
        dst[pos++] = *s++;
    dst[pos] = 0;
    return pos;
}

static int eputn(char *dst, int cap, int pos, int v)
{
    char tmp[12];
    int n = 0;

    if (v == 0)
        tmp[n++] = '0';
    while (v > 0 && n < (int)sizeof(tmp))
        tmp[n++] = (char)('0' + v % 10), v /= 10;
    while (n > 0 && pos < cap - 1)
        dst[pos++] = tmp[--n];
    dst[pos] = 0;
    return pos;
}

static int tfail(struct tls *t, const char *msg)
{
    eput(t->err, (int)sizeof(t->err), 0, msg);
    t->state = TLS_ST_ERROR;
    return -1;
}

static const char *alert_name(int d)
{
    switch (d) {
    case 0:   return "close_notify";
    case 10:  return "unexpected_message";
    case 20:  return "bad_record_mac";
    case 40:  return "handshake_failure";
    case 42:  return "bad_certificate";
    case 46:  return "certificate_unknown";
    case 47:  return "illegal_parameter";
    case 48:  return "unknown_ca";
    case 49:  return "access_denied";
    case 50:  return "decode_error";
    case 51:  return "decrypt_error";
    case 70:  return "protocol_version";
    case 80:  return "internal_error";
    case 100: return "no_renegotiation";
    case 110: return "unrecognized_name";
    default:  return "unknown_alert";
    }
}

static int tfail_alert(struct tls *t, int desc)
{
    int pos = 0;

    pos = eput(t->err, (int)sizeof(t->err), pos, "TLS alert ");
    pos = eputn(t->err, (int)sizeof(t->err), pos, desc);
    pos = eput(t->err, (int)sizeof(t->err), pos, " (");
    pos = eput(t->err, (int)sizeof(t->err), pos, alert_name(desc));
    eput(t->err, (int)sizeof(t->err), pos, ")");
    t->state = TLS_ST_ERROR;
    return -1;
}

static int unexpected(struct tls *t, int got, const char *want)
{
    int pos = 0;

    pos = eput(t->err, (int)sizeof(t->err), pos,
               "unexpected handshake message ");
    pos = eputn(t->err, (int)sizeof(t->err), pos, got);
    pos = eput(t->err, (int)sizeof(t->err), pos, " (want ");
    pos = eput(t->err, (int)sizeof(t->err), pos, want);
    eput(t->err, (int)sizeof(t->err), pos, ")");
    t->state = TLS_ST_ERROR;
    return -1;
}

/* --- энтропия --------------------------------------------------------------
 * Порядок: RDRAND (если CPU умеет; проверяется по CPUID, потому что на
 * QEMU по умолчанию инструкции нет, а её исполнение = #UD и падение).
 * Иначе — xorshift64*, заправленный джиттером rdtsc: 32 замера времени
 * кольца разной длины + адрес статики. SIMPLIFIED: под нагрузкой QEMU
 * дёргание таймера реально меняется от запуска к запуску, поэтому
 * nonces/premaster не повторяются, но для настоящей криптографии такая
 * энтропия НЕ годится (честно записано в docs §13.14). */

static uint64_t tick(void)
{
    uint32_t lo, hi;

    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | lo;
}

static int cpu_has_rdrand(void)
{
    uint32_t a, b, c, d;

    /* CPUID.1:ECX[30]. ebx здесь свободен: user-код собирается с -fno-pic
     * (см. Makefile), иначе PIC-глоб переспорил бы регистр. */
    __asm__ volatile("cpuid"
                     : "=a"(a), "=b"(b), "=c"(c), "=d"(d)
                     : "a"(1), "c"(0));
    return (c >> 30) & 1;
}

static uint64_t rng_s;
static int rng_rd;             /* 1 — CPU умеет RDRAND (проверено один раз) */

static void rng_stir(void)
{
    uint64_t x = tick() ^ ((uint64_t)(size_t)&rng_s * 0x9E3779B97F4A7C15ull);
    int k;

    for (k = 0; k < 32; k++) {
        uint64_t t0 = tick();
        volatile int spin = 61 + k * 977;      /* кольцо разной длины     */
        uint64_t dt;

        while (spin--) { }
        dt = tick() - t0;
        x ^= (dt + 1) * 0x2545F4914F6CDD1Dull;
        x += (uint64_t)k * 0x9E3779B97F4A7C15ull;
        x ^= x >> (11 + (k & 15));
        x *= 0x2545F4914F6CDD1Dull;
    }
    rng_s = x ? x : 0x1234567890ABCDEFull;
    rng_rd = cpu_has_rdrand();
}

static void tls_rand(uint8_t *out, int len)
{
    if (!rng_s)
        rng_stir();
    while (len > 0) {
        uint64_t v = 0;
        int n = 0, i;

        if (rng_rd) {
            /* rdrand берём 32-битным операндом: в -m32 шестидесятичетвёрка
             * даёт warning «unsupported size», а энтропии на 4 байта за
             * шаг тут более чем достаточно (см. шапку tls.c). */
            uint32_t w = 0;
            unsigned char ok = 0;

            __asm__ volatile("rdrand %0; setc %1"
                             : "=r"(w), "=qm"(ok) :: "cc");
            if (ok) {
                v = w;
                n = 4;
            }
        }
        if (n == 0) {
            uint64_t x = rng_s;

            x ^= x >> 12;
            x ^= x << 25;
            x ^= x >> 27;
            rng_s = x ? x : 0x9E3779B97F4A7C15ull;
            v = rng_s * 0x2545F4914F6CDD1Dull;
            n = 8;
        }
        for (i = 0; i < n && len > 0; i++) {
            *out++ = (uint8_t)(v >> (8 * i));
            len--;
        }
    }
}

/* --- PRF: P_SHA256 (RFC 5246 §5) ------------------------------------------ */

static void prf(const uint8_t *sec, int slen, const char *label,
                const uint8_t *seed, int seedlen, uint8_t *out, int outlen)
{
    uint8_t ls[96], a[32], blk[32], tmp[128];
    int ll = (int)strlen(label);
    int l;

    /* Наши метки ≤ 15 символов: cap 32 защищает буферы от барахла. */
    if (ll > 32)
        ll = 32;
    memcpy(ls, label, (size_t)ll);
    memcpy(ls + ll, seed, (size_t)seedlen);
    l = ll + seedlen;                       /* seed для P_hash            */
    hmac_sha256(sec, slen, ls, l, a);       /* A(1) = HMAC(secret, seed)  */
    while (outlen > 0) {
        int n = outlen > 32 ? 32 : outlen;

        memcpy(tmp, a, 32);
        memcpy(tmp + 32, ls, (size_t)l);
        hmac_sha256(sec, slen, tmp, 32 + l, blk);
        memcpy(out, blk, (size_t)n);
        out += n;
        outlen -= n;
        if (outlen > 0) {                   /* A(i+1) = HMAC(secret, A(i)) */
            hmac_sha256(sec, slen, a, 32, blk);
            memcpy(a, blk, 32);
        }
    }
}

/* Ключи записи из master secret (AES-128-GCM: 16+16+4+4 = 40 байт). */
static void key_schedule(struct tls *t)
{
    uint8_t seed[64], kb[40];

    memcpy(seed, t->crand, 32);
    memcpy(seed + 32, t->srand, 32);
    prf(t->pms, t->pmslen, "master secret", seed, 64, t->ms, 48);
    memcpy(seed, t->srand, 32);
    memcpy(seed + 32, t->crand, 32);
    prf(t->ms, 48, "key expansion", seed, 64, kb, 40);
    memcpy(t->ckey, kb, 16);
    memcpy(t->skey, kb + 16, 16);
    memcpy(t->civ, kb + 32, 4);
    memcpy(t->siv, kb + 36, 4);
    t->wseq = 0;
    t->rseq = 0;
}

/* --- RSA: открытое «шифрование» и проверка подписи -------------------------
 * Всё RSA переехало в x509.c (x509_rsa_public / x509_verify_sig): одна
 * реализация modexp на bignum и одна таблица DigestInfo — вместо копий
 * в tls.c и x509.c. Здесь остаётся только вызов из kRSA-ветки CKE. */

/* --- ввод-вывод ----------------------------------------------------------- */

/* Ровно n байт. 0 — EOF на границе записи, -1 — обрыв/ошибка. */
static int io_recv(struct tls *t, void *buf, int n)
{
    uint8_t *p = buf;
    int got = 0;

    while (got < n) {
        int r = recv(t->fd, p + got, (size_t)(n - got), 0);

        if (r == 0)
            return got == 0 ? 0 : -1;
        if (r < 0)
            return -1;
        got += r;
    }
    return got;
}

static int io_send(struct tls *t, const void *buf, int n)
{
    const uint8_t *p = buf;
    int sent = 0;

    while (sent < n) {
        int w = send(t->fd, p + sent, (size_t)(n - sent), 0);

        if (w <= 0)
            return -1;
        sent += w;
    }
    return sent;
}

/* --- отправка записи ------------------------------------------------------
 * До своего CCS — открытым текстом, после — AES-128-GCM:
 *   nonce = civ(4) || be64(wseq), AAD = be64(wseq)||type||0303||len,
 *   в записи — nonce_exp(8) || ciphertext || tag(16). */

static void put64(uint8_t *p, uint64_t v)
{
    int i;

    for (i = 0; i < 8; i++)
        p[i] = (uint8_t)(v >> (56 - 8 * i));
}

static int rec_send(struct tls *t, int type, const uint8_t *pt, int ptlen)
{
    if (!t->ccs_sent) {
        tx_enc[0] = (uint8_t)type;
        tx_enc[1] = 3;
        tx_enc[2] = 3;
        tx_enc[3] = (uint8_t)(ptlen >> 8);
        tx_enc[4] = (uint8_t)ptlen;
        memcpy(tx_enc + 5, pt, (size_t)ptlen);
        TRACE_DIR("TX", type, 0x0303, pt, ptlen);
        if (io_send(t, tx_enc, 5 + ptlen) < 0)
            return tfail(t, "send failed (TLS record)");
        return 0;
    }
    {
        uint8_t nonce[12], aad[13], tag[16];
        int i, len = 8 + ptlen + 16;

        for (i = 0; i < 4; i++)
            nonce[i] = t->civ[i];
        for (i = 0; i < 8; i++)
            nonce[4 + i] = (uint8_t)(t->wseq >> (56 - 8 * i));
        put64(aad, t->wseq);
        aad[8] = (uint8_t)type;
        aad[9] = 3;
        aad[10] = 3;
        aad[11] = (uint8_t)(ptlen >> 8);
        aad[12] = (uint8_t)ptlen;

        tx_enc[0] = (uint8_t)type;
        tx_enc[1] = 3;
        tx_enc[2] = 3;
        tx_enc[3] = (uint8_t)(len >> 8);
        tx_enc[4] = (uint8_t)len;
        put64(tx_enc + 5, t->wseq);         /* nonce_exp = be64(seq)      */
        aes128_gcm_seal(t->ckey, nonce, aad, 13, pt, ptlen,
                        tx_enc + 13, tag);
        memcpy(tx_enc + 13 + ptlen, tag, 16);
        TRACE_DIR("TX-enc", type, 0x0303, pt, ptlen);
        if (io_send(t, tx_enc, 5 + len) < 0)
            return tfail(t, "send failed (TLS record)");
        t->wseq++;
        return 0;
    }
}

/* Отправить handshake-сообщение: type||24-bit len||body, добавить в
 * транскрипт (до отправки — порядок транскрипта = порядок на проводе). */
static int send_hs(struct tls *t, int type, const uint8_t *body, int blen)
{
    hs_msg[0] = (uint8_t)type;
    hs_msg[1] = (uint8_t)(blen >> 16);
    hs_msg[2] = (uint8_t)(blen >> 8);
    hs_msg[3] = (uint8_t)blen;
    memcpy(hs_msg + 4, body, (size_t)blen);
    sha256_update(&hs_tr, hs_msg, 4 + blen);
    return rec_send(t, REC_HS, hs_msg, 4 + blen);
}

/* --- разбор входящих handshake-сообщений ---------------------------------- */

static int on_sh(struct tls *t, const uint8_t *b, int len)
{
    int pos, sidlen, extpos;

    if (len < 2 + 32 + 1 + 2 + 1)
        return tfail(t, "truncated ServerHello");
    if (((b[0] << 8) | b[1]) != 0x0303)
        return tfail(t, "server speaks not TLS 1.2 (no TLS 1.3 support)");
    memcpy(t->srand, b + 2, 32);
    pos = 2 + 32;
    sidlen = b[pos];
    pos++;
    if (pos + sidlen + 3 > len)
        return tfail(t, "truncated ServerHello (session id)");
    pos += sidlen;
    t->cipher = (b[pos] << 8) | b[pos + 1];
    pos += 2;
    if (t->cipher != TLS_C_ECDHE_RSA && t->cipher != TLS_C_ECDHE_ECDSA &&
        t->cipher != TLS_C_RSA)
        return tfail(t, "server chose a cipher we did not offer");
    if (b[pos] != 0)
        return tfail(t, "server wants compression (we only do null)");
    pos++;

    /* расширения: смотрим только supported_versions (защита от TLS 1.3) */
    extpos = pos;
    if (extpos == len)
        goto named;                         /* расширений нет — допустимо */
    if (extpos + 2 > len)
        return tfail(t, "truncated extensions in ServerHello");
    {
        int extlen = (b[extpos] << 8) | b[extpos + 1];
        int e;

        extpos += 2;
        if (extpos + extlen != len)
            return tfail(t, "bad extensions length in ServerHello");
        e = extpos;
        while (e < extpos + extlen) {
            int et, el;

            if (e + 4 > extpos + extlen)
                return tfail(t, "truncated extension in ServerHello");
            et = (b[e] << 8) | b[e + 1];
            el = (b[e + 2] << 8) | b[e + 3];
            e += 4;
            if (e + el > extpos + extlen)
                return tfail(t, "truncated extension body in ServerHello");
            if (et == 0x002b)
                return tfail(t, "server proposed TLS 1.3 (not supported)");
            e += el;
        }
    }
named:
    strcpy(t->cipher_name,
           t->cipher == TLS_C_ECDHE_RSA ? "ECDHE-RSA-AES128-GCM-SHA256" :
           t->cipher == TLS_C_ECDHE_ECDSA ? "ECDHE-ECDSA-AES128-GCM-SHA256" :
           "AES128-GCM-SHA256");
    t->state = TLS_ST_WAIT_CERT;
    return 0;
}

static int on_cert(struct tls *t, const uint8_t *b, int len)
{
    int listlen, pos, clen, n = 0;

    if (len < 6)
        return tfail(t, "truncated Certificate");
    listlen = (b[0] << 16) | (b[1] << 8) | b[2];
    if (listlen + 3 != len)
        return tfail(t, "bad certificate list length");
    if (listlen < 3)
        return tfail(t, "server sent empty certificate list");

    /* Разбираем ВСЮ цепочку, а не только leaf: проверка цепочки (§13.15)
     * идёт по сертификатам «кто кем подписан», и промежуточные для неё
     * обязательны. DER копируем в файловые static'ы — там они живут до
     * конца проверки. */
    pos = 3;
    while (pos + 3 <= len) {
        clen = (b[pos] << 16) | (b[pos + 1] << 8) | b[pos + 2];
        pos += 3;
        if (clen < 1 || pos + clen > len)
            return tfail(t, "truncated certificate in chain");
        if (n >= X509_CHAIN_MAX)
            return tfail(t, "certificate chain is too long");
        if (clen > (int)sizeof(g_certs[0]))
            return tfail(t, "server certificate is too large");
        memcpy(g_certs[n], b + pos, (size_t)clen);
        g_certlen[n] = clen;
        n++;
        pos += clen;
    }

    if (x509_parse(g_certs[0], g_certlen[0], &t->peer) != 0)
        return tfail(t, "cannot parse server certificate");
    if (t->cipher == TLS_C_ECDHE_ECDSA && t->peer.type != X509_KEY_EC)
        return tfail(t, "ECDHE-ECDSA chosen but certificate is not EC");
    if (t->cipher != TLS_C_ECDHE_ECDSA && t->peer.type != X509_KEY_RSA)
        return tfail(t, "RSA cipher chosen but certificate is not RSA");

    /* Проверка цепочки и имени хоста (§13.15): свернуть «каждый подписан
     * ключом следующего», найти якорь в /etc/ssl/cert.pem, сверить SAN/CN
     * с SNI. Результат НЕ обрывает рукопожатие: TLS-слой лишь СООБЩАЕТ
     * исход (verify_failed), а решение — за приложением. Так же устроен
     * OpenSSL: SSL_get_verify_result читает вызывающий. curl увидит отказ
     * сразу после рукопожатия и уйдёт с кодом 60, не отправив ни байта
     * запроса. С `-k` (t->insecure) проверка пропускается — но
     * ServerKeyExchange проверяется всегда: без него нет защиты от
     * подмены эфемерного ключа на пути. */
    if (!t->insecure) {
        const uint8_t *ptrs[X509_CHAIN_MAX];
        int i;

        for (i = 0; i < n; i++)
            ptrs[i] = g_certs[i];
        t->verify_err[0] = 0;
        if (x509_verify_chain(ptrs, g_certlen, n, t->sni, t->cafile,
                              t->verify_err,
                              (int)sizeof(t->verify_err)) != 0) {
            t->verify_failed = 1;
            strcpy(t->verify_msg, "SSL certificate verify failed");
        } else {
            strcpy(t->verify_msg, "SSL certificate verify ok");
        }
    } else {
        strcpy(t->verify_msg, "certificate not verified (-k given)");
    }

    /* kRSA: ServerKeyExchange не будет, дальше ServerHelloDone */
    t->state = t->cipher == TLS_C_RSA ? TLS_ST_WAIT_SHD : TLS_ST_WAIT_SKE;
    return 0;
}

static int on_ske(struct tls *t, const uint8_t *b, int len)
{
    uint8_t cat[64 + 69], hash[32];
    int pos, siglen, sig_hash, sig_alg;

    /* struct { ECParameters(3) ServerECDHParams(69) Signature } */
    if (len < 69 + 4 + 8)
        return tfail(t, "truncated ServerKeyExchange");
    if (b[0] != 3)
        return tfail(t, "SKE: need named_curve (got other curve type)");
    if (((b[1] << 8) | b[2]) != 0x0017)
        return tfail(t, "SKE: only secp256r1 is supported");
    if (b[3] != 65)
        return tfail(t, "SKE: bad ephemeral key length");
    memcpy(t->srv_eph, b + 4, 65);
    if (!p256_valid(t->srv_eph))
        return tfail(t, "SKE: server ephemeral key is not on the curve");
    pos = 4 + 65;                           /* конец ServerECDHParams     */
    sig_hash = b[pos];
    sig_alg = b[pos + 1];
    pos += 2;
    if (sig_hash != 4)                      /* SHA-256 — единственный      */
        return tfail(t, "SKE: only SHA-256 signatures supported");
    siglen = (b[pos] << 8) | b[pos + 1];
    pos += 2;
    if (pos + siglen != len || siglen < 8)
        return tfail(t, "SKE: bad signature length");

    /* hash = SHA256(client_random || server_random || ServerECDHParams) */
    memcpy(cat, t->crand, 32);
    memcpy(cat + 32, t->srand, 32);
    memcpy(cat + 64, b, 69);
    sha256(cat, 64 + 69, hash);

    if (sig_alg == 1) {                     /* rsa_pkcs1_sha256           */
        if (t->peer.type != X509_KEY_RSA)
            return tfail(t, "SKE signed with RSA but cert is EC");
        if (x509_verify_sig(&t->peer, X509_H_SHA256, hash, 32,
                            b + pos, siglen) != 1)
            return tfail(t, "SKE: RSA signature verification failed");
    } else if (sig_alg == 3) {              /* ecdsa_secp256r1_sha256     */
        if (t->peer.type != X509_KEY_EC)
            return tfail(t, "SKE signed with ECDSA but cert is RSA");
        if (p256_ecdsa_verify(t->peer.ec, hash, 32, b + pos,
                              siglen) != 1)
            return tfail(t, "SKE: ECDSA signature verification failed");
    } else {
        return tfail(t, "SKE: unsupported signature algorithm");
    }
    t->state = TLS_ST_WAIT_SHD;
    return 0;
}

static int on_fin(struct tls *t, const uint8_t *b, int len,
                  const uint8_t hv[32])
{
    uint8_t want[12];

    if (len != 12)
        return tfail(t, "bad Finished length (want 12)");
    /* hv — транскрипт БЕЗ этого сообщения (см. hs_feed) */
    prf(t->ms, 48, "server finished", hv, 32, want, 12);
    if (memcmp(b, want, 12) != 0)
        return tfail(t, "Finished verify_data mismatch (bad keys?)");
    t->state = TLS_ST_OK;
    return 0;
}

/* --- клиентский полёт после ServerHelloDone -------------------------------- */

static int send_flight(struct tls *t)
{
    uint8_t cke[600];
    int ckelen;

    /* 1. Certificate — пустой (нам его не просили, если не было SKE) */
    if (t->need_cert) {
        static const uint8_t empty_cert[3] = { 0, 0, 0 };

        if (send_hs(t, 0x0b, empty_cert, 3) != 0)
            return -1;
    }

    /* 2. ClientKeyExchange */
    if (t->cipher == TLS_C_RSA) {
        int ps, i;

        if (t->peer.nlen < 62 || t->peer.nlen > (int)sizeof(rsa_pad))
            return tfail(t, "RSA key size unsupported");
        /* premaster = версия клиента (03 03) || 46 случайных байт */
        t->pms[0] = 3;
        t->pms[1] = 3;
        tls_rand(t->pms + 2, 46);
        t->pmslen = 48;
        /* блок PKCS#1 v1.5 type 2: 00 02 PS(nonzero) 00 premaster */
        rsa_pad[0] = 0;
        rsa_pad[1] = 2;
        ps = t->peer.nlen - 3 - 48;
        tls_rand(rsa_pad + 2, ps);
        for (i = 0; i < ps; i++)
            if (rsa_pad[2 + i] == 0)
                rsa_pad[2 + i] = 1;        /* SIMPLIFIED: зануляем рандомом */
        rsa_pad[2 + ps] = 0;
        memcpy(rsa_pad + 3 + ps, t->pms, 48);
        if (x509_rsa_public(&t->peer, rsa_pad, t->peer.nlen, cke + 2) != 0)
            return tfail(t, "RSA encryption with server key failed");
        cke[0] = (uint8_t)(t->peer.nlen >> 8);
        cke[1] = (uint8_t)t->peer.nlen;
        ckelen = 2 + t->peer.nlen;
    } else {
        /* ECDHE: своя пара ключей, обмен точками, PMS = X(общ. секрет) */
        tls_rand(t->eph_priv, 32);
        p256_make_pub(t->eph_priv, t->eph_pub);
        if (p256_ecdh(t->eph_priv, t->srv_eph, t->pms) != 0)
            return tfail(t, "ECDH shared secret failed");
        t->pmslen = 32;                     /* фиксированные 32 байта      */
        /* ClientECDiffieHellmanPublic = opaque point <1..2^8-1>:
         * длина ОДНОМ байтом (RFC 5246 §7.4.7.2), не u16! OpenSSL у нас
         * ругался length mismatch, пока стоял двухбайтовый префикс. */
        cke[0] = 65;
        memcpy(cke + 1, t->eph_pub, 65);
        ckelen = 66;
    }
    /* Типы handshake (RFC 5246 §7.4): Certificate=11, ServerKeyExchange=12,
     * ServerHelloDone=14, ClientKeyExchange=16, Finished=20.
     * ClientKeyExchange НЕ равен ServerKeyExchange (0x0c) — сервер отвечал
     * на наш «CKE» alert 10 unexpected_message (поймано на openssl s_server). */
    if (send_hs(t, 0x10, cke, ckelen) != 0)
        return -1;

    /* 3. Ключи записи — до Finished, чтобы шифровать сразу после CCS */
    key_schedule(t);

    /* 4. change_cipher_spec: тело — ровно один байт 0x01 (RFC 5246 §7.1),
     * пустое тело OpenSSL отвергает как decode_error */
    {
        static const uint8_t ccs_ok = 1;

        if (rec_send(t, REC_CCS, &ccs_ok, 1) != 0)
            return -1;
    }
    t->ccs_sent = 1;

    /* 5. Finished: verify_data = PRF(ms, "client finished",
     *    Hash(транскрипт до Finished)) — считаем ДО включения в него */
    {
        uint8_t hv[32], vd[12];
        struct sha256_ctx c2 = hs_tr;

        sha256_final(&c2, hv);
        prf(t->ms, 48, "client finished", hv, 32, vd, 12);
        if (send_hs(t, 0x14, vd, 12) != 0)     /* Finished = 20 (0x14)     */
            return -1;
    }
    return 0;
}

static int on_hs(struct tls *t, int type, const uint8_t *b, int len)
{
    switch (t->state) {
    case TLS_ST_WAIT_SH:
        if (type != 0x02)
            return unexpected(t, type, "ServerHello");
        return on_sh(t, b, len);
    case TLS_ST_WAIT_CERT:
        if (type == 0x0d) {                 /* CertificateRequest          */
            t->need_cert = 1;
            return 0;
        }
        if (type != 0x0b)
            return unexpected(t, type, "Certificate");
        return on_cert(t, b, len);
    case TLS_ST_WAIT_SKE:
        if (type == 0x0d) {
            t->need_cert = 1;
            return 0;
        }
        if (type != 0x0c)
            return unexpected(t, type, "ServerKeyExchange");
        return on_ske(t, b, len);
    case TLS_ST_WAIT_SHD:
        if (type == 0x0d) {
            t->need_cert = 1;
            return 0;
        }
        if (type == 0x04)
            return tfail(t, "server sent NewSessionTicket (not offered)");
        if (type != 0x0e)
            return unexpected(t, type, "ServerHelloDone");
        if (send_flight(t) != 0)
            return -1;
        t->state = TLS_ST_WAIT_CCS;
        return 0;
    case TLS_ST_WAIT_CCS:
        if (type == 0x04)
            return tfail(t, "server sent NewSessionTicket (not offered)");
        return unexpected(t, type, "nothing (waiting for CCS)");
    case TLS_ST_WAIT_FIN:
        /* Finished перехватывает hs_feed (там свой hash); дошли сюда —
         * значит, пришло что-то ещё. */
        return unexpected(t, type, "Finished");
    default:
        return unexpected(t, type, "handshake progression");
    }
}

/* Накопление handshake-сообщений: они могут приходить кусками и пачками.
 * Finished (0x14 = 20) в состоянии WAIT_FIN проверяется по транскрипту ДО
 * добавления самого сообщения — иначе hash захватил бы verify_data. */
static int hs_feed(struct tls *t, const uint8_t *data, int len)
{
    while (len > 0) {
        int space = HS_MAX - hs_len;
        int rc;

        if (space > len)
            space = len;
        if (space <= 0)
            return tfail(t, "TLS handshake exceeds 16 KiB buffer");
        memcpy(hs_buf + hs_len, data, (size_t)space);
        hs_len += space;
        data += space;
        len -= space;

        while (hs_len >= 4) {
            int mlen = (hs_buf[1] << 16) | (hs_buf[2] << 8) | hs_buf[3];
            int mtype = hs_buf[0];

            if (4 + mlen > HS_MAX)
                return tfail(t, "TLS handshake message exceeds 16 KiB");
            if (hs_len < 4 + mlen)
                break;

            if (mtype == 0x14 && t->state == TLS_ST_WAIT_FIN) {
                struct sha256_ctx c2 = hs_tr;
                uint8_t hv[32];

                sha256_final(&c2, hv);
                rc = on_fin(t, hs_buf + 4, mlen, hv);
                sha256_update(&hs_tr, hs_buf, 4 + mlen);
            } else {
                sha256_update(&hs_tr, hs_buf, 4 + mlen);
                rc = on_hs(t, mtype, hs_buf + 4, mlen);
            }
            memmove(hs_buf, hs_buf + 4 + mlen,
                    (size_t)(hs_len - 4 - mlen));
            hs_len -= 4 + mlen;
            if (rc != 0)
                return rc;
        }
    }
    return 0;
}

/* --- уровня записи: маршрутизация ----------------------------------------- */

static int dispatch_record(struct tls *t, int type, const uint8_t *body,
                           int len)
{
    switch (type) {
    case REC_HS:
        if (t->state == TLS_ST_OK) {
            /* HelloRequest (4 байта, type 0) = просьба о renegotiation:
             * глотаем, остальное — ошибка (SIMPLIFIED: не поддерживаем) */
            if (len == 4 && body[0] == 0x00)
                return 0;
            return tfail(t, "unexpected handshake message after connect");
        }
        return hs_feed(t, body, len);
    case REC_CCS:
        if (t->state != TLS_ST_WAIT_CCS)
            return tfail(t, "unexpected change_cipher_spec");
        if (len != 1 || body[0] != 1)
            return tfail(t, "malformed change_cipher_spec");
        t->state = TLS_ST_WAIT_FIN;
        t->rx_enc = 1;                      /* дальше сервер шифрует      */
        return 0;
    case REC_ALERT: {
        int level = len >= 1 ? body[0] : 2;
        int desc = len >= 2 ? body[1] : 80;

        if (desc == 0) {                    /* close_notify = чистый EOF  */
            rx_eof = 1;
            return 0;
        }
        if (level == 1)
            return 0;                       /* warning глотаем            */
        return tfail_alert(t, desc);
    }
    case REC_APP:
        if (t->state != TLS_ST_OK)
            return tfail(t, "application data before handshake finished");
        if (len > APP_MAX)
            return tfail(t, "application data record too large");
        memcpy(app_buf, body, (size_t)len);
        app_len = len;
        app_pos = 0;
        return 0;
    default:
        return tfail(t, "unknown TLS record type");
    }
}

/* Прочитать ровно одну запись и обработать. 0 — ок, -1 — ошибка (в t->err);
 * признак EOF (close_notify/обрыв) выставляется в rx_eof. */
static int read_record(struct tls *t)
{
    uint8_t hdr[5];
    int r, type, ver, len;

    r = io_recv(t, hdr, 5);
    if (r == 0) {
        rx_eof = 1;                         /* SIMPLIFIED: EOF на границе */
        return 0;
    }
    if (r < 0)
        return tfail(t, "connection lost while reading TLS record");
    type = hdr[0];
    ver = (hdr[1] << 8) | hdr[2];
    len = (hdr[3] << 8) | hdr[4];
    /* record-слой: на ClientHello серверы отвечают 0x0301 (как рекомендует
     * RFC 5246 §5.1 для первых records) или 0x0303 — оба допустимы */
    if (ver != 0x0303 && ver != 0x0301)
        return tfail(t, "bad TLS record version");
    if (len > REC_MAX)
        return tfail(t, "TLS record too large");

    if (!t->rx_enc) {
        if (io_recv(t, rx_buf, len) != len)
            return tfail(t, "truncated TLS record");
        TRACE_DIR("RX", type, ver, rx_buf, len);
        return dispatch_record(t, type, rx_buf, len);
    }
    /* AEAD: nonce_exp(8) || ciphertext || tag(16) */
    if (len < 24)
        return tfail(t, "encrypted TLS record too short");
    if (io_recv(t, rx_buf, len) != len)
        return tfail(t, "truncated TLS record");
    {
        uint64_t seq = 0;
        uint8_t nonce[12], aad[13];
        int i, ctlen = len - 24;

        /* nonce = implicit(4 из key block) || nonce_explicit(8 ИЗ ЗАПИСИ):
         * RFC 5288 разрешает отправителю выбирать nonce_explicit (OpenSSL
         * шлёт случайный, а не be64(seq)) — равенство счётчику НЕ
         * проверяем, счётчик rseq живёт отдельно и нужен для AAD. */
        for (i = 0; i < 8; i++)
            nonce[4 + i] = rx_buf[i];
        for (i = 0; i < 4; i++)
            nonce[i] = t->siv[i];
        put64(aad, t->rseq);
        aad[8] = (uint8_t)type;
        aad[9] = 3;
        aad[10] = 3;
        aad[11] = (uint8_t)(ctlen >> 8);
        aad[12] = (uint8_t)ctlen;
        (void)seq;
        /* gcm: тег считается ПО ct, затем CTR пишет pt поверх ct —
         * ин-плейс безопасен (см. gcm.c aes128_gcm_open) */
        if (aes128_gcm_open(t->skey, nonce, aad, 13, rx_buf + 8, ctlen,
                            rx_buf + 8, rx_buf + 8 + ctlen) != 0)
            return tfail(t, "TLS record authentication failed (bad MAC)");
        t->rseq++;
        TRACE_DIR("RX-enc", type, ver, rx_buf + 8, ctlen);
        return dispatch_record(t, type, rx_buf + 8, ctlen);
    }
}

/* --- ClientHello ----------------------------------------------------------- */

static int send_client_hello(struct tls *t, const char *sni)
{
    uint8_t b[400];
    int n = 0, sn = sni ? (int)strlen(sni) : 0;
    int extlen_at, ext0;

    if (sn > 253)                           /* домен длиннее лимита DNS    */
        sn = 253;
    b[n++] = 3;                             /* legacy_version = TLS 1.2    */
    b[n++] = 3;
    memcpy(b + n, t->crand, 32);            /* random                      */
    n += 32;
    b[n++] = 0;                             /* session_id = <пусто>        */
    /* cipher_suites — в порядке нашего предпочтения (см. шапку tls.h) */
    b[n++] = 0;
    b[n++] = 6;
    b[n++] = 0xC0; b[n++] = 0x2F;           /* ECDHE-RSA-AES128-GCM-SHA256 */
    b[n++] = 0xC0; b[n++] = 0x2B;           /* ECDHE-ECDSA-AES128-GCM...   */
    b[n++] = 0x00; b[n++] = 0x9C;           /* AES128-GCM-SHA256 (kRSA)    */
    /* compression_methods: null */
    b[n++] = 1;
    b[n++] = 0;
    /* extensions */
    extlen_at = n;
    n += 2;
    ext0 = n;

    if (sn > 0) {                           /* server_name (SNI)           */
        b[n++] = 0; b[n++] = 0;
        b[n++] = (uint8_t)((5 + sn) >> 8);
        b[n++] = (uint8_t)(5 + sn);
        b[n++] = (uint8_t)((3 + sn) >> 8);
        b[n++] = (uint8_t)(3 + sn);
        b[n++] = 0;                         /* type = host_name            */
        b[n++] = (uint8_t)(sn >> 8);
        b[n++] = (uint8_t)sn;
        memcpy(b + n, sni, (size_t)sn);
        n += sn;
    }
    /* supported_groups: только secp256r1 */
    b[n++] = 0x00; b[n++] = 0x0a;
    b[n++] = 0; b[n++] = 4;
    b[n++] = 0; b[n++] = 2;
    b[n++] = 0x00; b[n++] = 0x17;
    /* ec_point_formats: uncompressed — данные «длина(1) || формат(1)» = 2 */
    b[n++] = 0x00; b[n++] = 0x0b;
    b[n++] = 0; b[n++] = 2;
    b[n++] = 1;
    b[n++] = 0;
    /* signature_algorithms: ecdsa_secp256r1_sha256, rsa_pkcs1_sha256 —
     * ровно те, что умеет проверять (PSS не offer'им и не принимаем) */
    b[n++] = 0x00; b[n++] = 0x0d;
    b[n++] = 0; b[n++] = 6;
    b[n++] = 0; b[n++] = 4;
    b[n++] = 0x04; b[n++] = 0x03;
    b[n++] = 0x04; b[n++] = 0x01;

    b[extlen_at] = (uint8_t)((n - ext0) >> 8);
    b[extlen_at + 1] = (uint8_t)(n - ext0);
    return send_hs(t, 0x01, b, n);             /* ClientHello = 0x01        */
}

/* --- публичный API ---------------------------------------------------------- */

int tls_handshake(struct tls *t, int fd, const char *sni)
{
    /* Флаги проверки (§13.15) выставляются ДО рукопожатия и обязаны
     * пережить memset: curl зовёт tls_set_insecure/tls_set_cafile один
     * раз, а при редиректе (-L) тут же идёт второе рукопожатие. */
    int keep_insecure = t->insecure;
    const char *keep_cafile = t->cafile;

    memset(t, 0, sizeof(*t));
    t->insecure = keep_insecure;
    t->cafile = keep_cafile;
    t->fd = fd;
    t->state = TLS_ST_INIT;
    /* SNI запоминаем в себе: имя хоста понадобится ещё и при проверке
     * сертификата (SAN/CN), а строка вызывающего жить дольше не обязана. */
    if (sni != NULL) {
        int i;

        for (i = 0; i < (int)sizeof(t->sni) - 1 && sni[i]; i++)
            t->sni[i] = sni[i];
        t->sni[i] = 0;
    }
    hs_len = 0;
    app_len = 0;
    app_pos = 0;
    rx_eof = 0;
    sha256_init(&hs_tr);

    /* Энтропию мешаем ПОСЛЕ connect: сюда уже примешан тайминг сети. */
    rng_s ^= tick();
    if (!rng_s)
        rng_stir();
    tls_rand(t->crand, 32);

    if (send_client_hello(t, sni) != 0)
        return -1;
    t->state = TLS_ST_WAIT_SH;
    while (t->state != TLS_ST_OK) {
        if (read_record(t) != 0)
            return -1;
        if (rx_eof)
            return tfail(t, "connection closed during TLS handshake");
    }
    return 0;
}

int tls_read(struct tls *t, void *buf, int len)
{
    int n;

    while (app_pos >= app_len) {
        if (rx_eof)
            return 0;
        if (read_record(t) != 0)
            return -1;
    }
    n = app_len - app_pos;
    if (n > len)
        n = len;
    memcpy(buf, app_buf + app_pos, (size_t)n);
    app_pos += n;
    if (app_pos >= app_len) {
        app_len = 0;
        app_pos = 0;
    }
    return n;
}

int tls_write(struct tls *t, const void *buf, int len)
{
    const uint8_t *p = buf;
    int sent = 0;

    while (sent < len) {
        int n = len - sent;

        if (n > TX_MAX)
            n = TX_MAX;
        if (rec_send(t, REC_APP, p + sent, n) != 0)
            return -1;
        sent += n;
    }
    return sent;
}

const char *tls_error(const struct tls *t)
{
    return t->err;
}

const char *tls_cipher(const struct tls *t)
{
    return t->cipher_name;
}

const char *tls_subject(const struct tls *t)
{
    return t->peer.cn;
}

const char *tls_issuer(const struct tls *t)
{
    return t->peer.issuer;
}

void tls_set_insecure(struct tls *t, int on)
{
    t->insecure = on ? 1 : 0;
}

void tls_set_cafile(struct tls *t, const char *path)
{
    t->cafile = path;
}

const char *tls_verify_msg(const struct tls *t)
{
    return t->verify_msg;
}

/* ======================== самопроверка (curl --selftest) ====================
 * Контрольные векторы (KAT) покрывают КАЖДЫЙ примитив, на котором стоит
 * https: хеш, MAC, блочный шифр, AEAD, большие числа, кривая P-256, обе
 * подписи (ECDSA/RSA) и разбор X.509. Сгенерированы tools/gen_tls_kat.py
 * (python-cryptography/openssl) и закреплены здесь навсегда: пересчёт
 * векторов не нужен, важна только сверка ЛОГИКИ при рефакторинге.
 *
 * Сеть не нужна. Возвращает число провалов (0 = всё сошлось); печатает
 * либо «OK» со списком покрытых модулей, либо строку на каждую неудачу.
 * Вызывается из curl --selftest; grep его ловит в make test (§13.14). */

/* sha256("abc") — FIPS 180-4, пример A.1 */
static const uint8_t kat_sha_abc[32] = {
    0xba, 0x78, 0x16, 0xbf, 0x8f, 0x01, 0xcf, 0xea, 0x41, 0x41, 0x40, 0xde, 0x5d, 0xae, 0x22, 0x23,
    0xb0, 0x03, 0x61, 0xa3, 0x96, 0x17, 0x7a, 0x9c, 0xb4, 0x10, 0xff, 0x61, 0xf2, 0x00, 0x15, 0xad
};

/* sha384("abc") — FIPS 180-4, пример A.2 */
static const uint8_t kat_sha384_abc[48] = {
    0xcb, 0x00, 0x75, 0x3f, 0x45, 0xa3, 0x5e, 0x8b, 0xb5, 0xa0, 0x3d, 0x69,
    0x9a, 0xc6, 0x50, 0x07, 0x27, 0x2c, 0x32, 0xab, 0x0e, 0xde, 0xd1, 0x63,
    0x1a, 0x8b, 0x60, 0x5a, 0x43, 0xff, 0x5b, 0xed, 0x80, 0x86, 0x07, 0x2b,
    0xa1, 0xe7, 0xcc, 0x23, 0x58, 0xba, 0xec, 0xa1, 0x34, 0xc8, 0x25, 0xa7
};

/* sha512("abc") и sha512("") — FIPS 180-4, примеры A.1 и A.2 */
static const uint8_t kat_sha512_abc[64] = {
    0xdd, 0xaf, 0x35, 0xa1, 0x93, 0x61, 0x7a, 0xba, 0xcc, 0x41, 0x73, 0x49,
    0xae, 0x20, 0x41, 0x31, 0x12, 0xe6, 0xfa, 0x4e, 0x89, 0xa9, 0x7e, 0xa2,
    0x0a, 0x9e, 0xee, 0xe6, 0x4b, 0x55, 0xd3, 0x9a, 0x21, 0x92, 0x99, 0x2a,
    0x27, 0x4f, 0xc1, 0xa8, 0x36, 0xba, 0x3c, 0x23, 0xa3, 0xfe, 0xeb, 0xbd,
    0x45, 0x4d, 0x44, 0x23, 0x64, 0x3c, 0xe8, 0x0e, 0x2a, 0x9a, 0xc9, 0x4f,
    0xa5, 0x4c, 0xa4, 0x9f
};
static const uint8_t kat_sha512_empty[64] = {
    0xcf, 0x83, 0xe1, 0x35, 0x7e, 0xef, 0xb8, 0xbd, 0xf1, 0x54, 0x28, 0x50,
    0xd6, 0x6d, 0x80, 0x07, 0xd6, 0x20, 0xe4, 0x05, 0x0b, 0x57, 0x15, 0xdc,
    0x83, 0xf4, 0xa9, 0x21, 0xd3, 0x6c, 0xe9, 0xce, 0x47, 0xd0, 0xd1, 0x3c,
    0x5d, 0x85, 0xf2, 0xb0, 0xff, 0x83, 0x18, 0xd2, 0x87, 0x7e, 0xec, 0x2f,
    0x63, 0xb9, 0x31, 0xbd, 0x47, 0x41, 0x7a, 0x81, 0xa5, 0x38, 0x32, 0x7a,
    0xf9, 0x27, 0xda, 0x3e
};

/* HMAC-SHA256 RFC 4231 TC1: key = 0b*20, data = "Hi There" */
static const uint8_t kat_hmac_1[32] = {
    0xb0, 0x34, 0x4c, 0x61, 0xd8, 0xdb, 0x38, 0x53, 0x5c, 0xa8, 0xaf, 0xce, 0xaf, 0x0b, 0xf1, 0x2b,
    0x88, 0x1d, 0xc2, 0x00, 0xc9, 0x83, 0x3d, 0xa7, 0x26, 0xe9, 0x37, 0x6c, 0x2e, 0x32, 0xcf, 0xf7
};

/* AES-128 FIPS-197 appendix B: key = 00..0f, pt = 0011..eeff */
static const uint8_t kat_aes_fips[16] = {
    0x69, 0xc4, 0xe0, 0xd8, 0x6a, 0x7b, 0x04, 0x30, 0xd8, 0xcd, 0xb7, 0x80, 0x70, 0xb4, 0xc5, 0x5a
};

/* AES-128-GCM NIST gcmEncryptExtIV256 TC4:
 * key = 0*16, iv = 0*12, pt = 0*16, aad = "" */
static const uint8_t kat_gcm_ct[16] = {
    0x03, 0x88, 0xda, 0xce, 0x60, 0xb6, 0xa3, 0x92, 0xf3, 0x28, 0xc2, 0xb9, 0x71, 0xb2, 0xfe, 0x78
};

static const uint8_t kat_gcm_tag[16] = {
    0xab, 0x6e, 0x47, 0xd4, 0x2c, 0xec, 0x13, 0xbd, 0xf5, 0x3a, 0x67, 0xb2, 0x12, 0x57, 0xbd, 0xdf
};

/* 2G и 5G (аффинные X||Y без 04): p256_make_pub(2)/(5) обязаны совпасть */
static const uint8_t kat_2G[64] = {
    0x7c, 0xf2, 0x7b, 0x18, 0x8d, 0x03, 0x4f, 0x7e, 0x8a, 0x52, 0x38, 0x03, 0x04, 0xb5, 0x1a, 0xc3,
    0xc0, 0x89, 0x69, 0xe2, 0x77, 0xf2, 0x1b, 0x35, 0xa6, 0x0b, 0x48, 0xfc, 0x47, 0x66, 0x99, 0x78,
    0x07, 0x77, 0x55, 0x10, 0xdb, 0x8e, 0xd0, 0x40, 0x29, 0x3d, 0x9a, 0xc6, 0x9f, 0x74, 0x30, 0xdb,
    0xba, 0x7d, 0xad, 0xe6, 0x3c, 0xe9, 0x82, 0x29, 0x9e, 0x04, 0xb7, 0x9d, 0x22, 0x78, 0x73, 0xd1
};

static const uint8_t kat_5G[64] = {
    0x51, 0x59, 0x0b, 0x7a, 0x51, 0x51, 0x40, 0xd2, 0xd7, 0x84, 0xc8, 0x56, 0x08, 0x66, 0x8f, 0xdf,
    0xef, 0x8c, 0x82, 0xfd, 0x1f, 0x5b, 0xe5, 0x24, 0x21, 0x55, 0x4a, 0x0d, 0xc3, 0xd0, 0x33, 0xed,
    0xe0, 0xc1, 0x7d, 0xa8, 0x90, 0x4a, 0x72, 0x7d, 0x8a, 0xe1, 0xbf, 0x36, 0xbf, 0x8a, 0x79, 0x26,
    0x0d, 0x01, 0x2f, 0x00, 0xd4, 0xd8, 0x08, 0x88, 0xd1, 0xd0, 0xbb, 0x44, 0xfd, 0xa1, 0x6d, 0xa4
};

/* ECDSA KAT: приватный ключ 0x1234...cdef (P-256),
 * hash = sha256("RedCatOS TLS ECDSA test vector"), подпись в DER */
static const uint8_t kat_ecdsa_pub[65] = {
    0x04, 0x47, 0x1c, 0x3e, 0x75, 0x8c, 0x49, 0x04, 0x28, 0x5b, 0xba, 0x7e, 0x53, 0x11, 0x8e, 0xd0,
    0xf5, 0x24, 0xad, 0xeb, 0x07, 0x57, 0xd2, 0x5b, 0xd2, 0xf8, 0xe7, 0xb0, 0xd7, 0x6d, 0xfa, 0x71,
    0x4c, 0xdd, 0x52, 0x0f, 0x7a, 0xca, 0x8a, 0x8b, 0x91, 0x7a, 0xcc, 0x37, 0xf5, 0x1d, 0xe8, 0xf0,
    0xc9, 0xbb, 0xe3, 0xad, 0x85, 0x83, 0x82, 0xe7, 0x02, 0xdc, 0x25, 0xa1, 0x2d, 0x09, 0xf7, 0xa8,
    0x58
};

static const uint8_t kat_ecdsa_hash[32] = {
    0xc0, 0xa4, 0x81, 0x29, 0xac, 0x72, 0x83, 0xe4, 0x9a, 0x86, 0x04, 0xf0, 0x1a, 0xdb, 0xa9, 0xc0,
    0x97, 0x5f, 0x92, 0xdc, 0xd0, 0xc7, 0x79, 0x64, 0xf5, 0xf6, 0x77, 0x92, 0x02, 0x26, 0x2b, 0xba
};

static const uint8_t kat_ecdsa_sig[71] = {
    0x30, 0x45, 0x02, 0x20, 0x5a, 0xa7, 0xba, 0x50, 0x7e, 0x85, 0x44, 0x34, 0x23, 0xf6, 0xac, 0x8d,
    0x79, 0xfc, 0x7a, 0x14, 0xb4, 0x20, 0x8b, 0x9c, 0x04, 0x6d, 0x18, 0x1d, 0x65, 0x44, 0x05, 0xc8,
    0xfc, 0xd9, 0xdc, 0x26, 0x02, 0x21, 0x00, 0x98, 0x3b, 0x9c, 0xae, 0x4b, 0x39, 0xa2, 0x25, 0x49,
    0x25, 0x47, 0xb9, 0x53, 0x4a, 0x4c, 0x99, 0x45, 0x1f, 0x0c, 0xc6, 0x25, 0xde, 0xf6, 0xdf, 0xba,
    0x8a, 0xa0, 0xf1, 0xd4, 0x81, 0x42, 0x60
};

/* ECDH KAT: privA = 11..11, privB = 22..22 → общий секрет (X) */
static const uint8_t kat_ecdh_x[32] = {
    0xcc, 0xfc, 0x26, 0x1f, 0x58, 0x19, 0x3c, 0x98, 0xca, 0x4a, 0xd4, 0xa5, 0x3b, 0xba, 0xc6, 0xf0,
    0xee, 0x29, 0xbc, 0x4d, 0x48, 0x43, 0x80, 0x90, 0x44, 0x69, 0x08, 0x62, 0x2c, 0xa7, 0x9a, 0xf6
};

static const uint8_t kat_ecdh_a[32] = {
    0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x11,
    0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x11
};

static const uint8_t kat_ecdh_pubb[65] = {
    0x04, 0xd6, 0x5a, 0x93, 0x97, 0x7c, 0xaa, 0x3d, 0x1b, 0x08, 0x18, 0x52, 0xff, 0x57, 0xa7, 0x9e,
    0x46, 0x5f, 0x16, 0x60, 0x57, 0x73, 0x04, 0xba, 0xea, 0xd5, 0x05, 0xdd, 0x3a, 0x48, 0x58, 0x9c,
    0xf3, 0x50, 0x18, 0x5e, 0x89, 0x53, 0x72, 0xdf, 0x62, 0x21, 0xea, 0x3a, 0x13, 0x75, 0x57, 0xe4,
    0x73, 0xfd, 0xdb, 0x67, 0x55, 0xf0, 0x5b, 0xd5, 0x07, 0xc3, 0xc5, 0x33, 0xfc, 0xe9, 0xc9, 0x12,
    0x85
};

/* RSA KAT: 2048-битный n, e = 65537,
 * sig = PKCS1v15-SHA256 от "RedCatOS TLS RSA test vector" */
static const uint8_t kat_rsa_hash[32] = {
    0x36, 0x95, 0x6c, 0x07, 0x4c, 0x05, 0x99, 0x97, 0xc0, 0x15, 0xc5, 0x5e, 0xf2, 0xdc, 0xa1, 0x82,
    0x2f, 0x50, 0xf0, 0x89, 0x45, 0xe5, 0xfe, 0x80, 0x15, 0xd8, 0xa0, 0x98, 0x9e, 0x14, 0x56, 0x3c
};

static const uint8_t kat_rsa_n[256] = {
    0xad, 0x45, 0x54, 0xd8, 0xe8, 0xea, 0x56, 0xff, 0xeb, 0x75, 0xf6, 0x79, 0x75, 0xce, 0x8c, 0xaf,
    0xac, 0x50, 0xc7, 0xf3, 0xd4, 0xa3, 0xd5, 0x5e, 0x01, 0x21, 0x86, 0x05, 0x2f, 0x7f, 0x23, 0x7d,
    0x54, 0xaf, 0x89, 0x66, 0x12, 0x59, 0x60, 0x16, 0x27, 0x3e, 0xf5, 0x74, 0xb9, 0x52, 0xfe, 0xfa,
    0x32, 0x98, 0xba, 0xcb, 0xfc, 0x96, 0x8c, 0x57, 0x30, 0x25, 0x65, 0xc0, 0x81, 0x12, 0x0c, 0xee,
    0x3e, 0xe4, 0x75, 0x01, 0x6d, 0xfe, 0xaf, 0xb9, 0x2b, 0xa1, 0xa5, 0xf7, 0xee, 0xbf, 0x06, 0x38,
    0x10, 0xa3, 0xda, 0xe2, 0x87, 0xdc, 0xd5, 0x3e, 0xa7, 0xae, 0x48, 0xb1, 0xa2, 0x1c, 0x6a, 0x3e,
    0xae, 0x56, 0x59, 0x48, 0x8a, 0x7e, 0x5e, 0x9c, 0xd4, 0xe9, 0x25, 0xd3, 0x48, 0xef, 0x02, 0x52,
    0x6a, 0x3b, 0x8c, 0xd9, 0x0c, 0x37, 0x5a, 0x79, 0xc2, 0xe7, 0x1e, 0x75, 0xa1, 0x17, 0xc0, 0xad,
    0xf3, 0xb9, 0x26, 0x40, 0x60, 0x29, 0x57, 0x9e, 0x42, 0xe6, 0x41, 0x5e, 0x34, 0x5a, 0x77, 0x42,
    0xdd, 0xb6, 0x51, 0x6a, 0xe0, 0x60, 0x92, 0xa0, 0x4f, 0x60, 0x46, 0xa0, 0x45, 0x7a, 0xb5, 0x90,
    0xf7, 0x81, 0x27, 0x84, 0x54, 0x6f, 0xde, 0x79, 0x94, 0xdb, 0xd3, 0xde, 0x79, 0x80, 0x42, 0x56,
    0xc3, 0xb7, 0x23, 0x43, 0x5a, 0x79, 0x5d, 0xc5, 0xc9, 0x9e, 0x9d, 0x20, 0x59, 0x32, 0x86, 0x79,
    0x86, 0xf2, 0x32, 0xfb, 0x74, 0x87, 0xdd, 0xe6, 0xa4, 0x01, 0x49, 0xb3, 0xa5, 0xac, 0x57, 0x92,
    0x3b, 0xd1, 0x97, 0xdc, 0xf2, 0xa3, 0x84, 0x71, 0x26, 0x83, 0xa2, 0xa4, 0xb1, 0x45, 0xed, 0x05,
    0xe4, 0xea, 0x11, 0x2a, 0x66, 0x92, 0x76, 0x0b, 0xd3, 0x99, 0x0d, 0x52, 0x4f, 0x87, 0xdc, 0x88,
    0x13, 0x37, 0x23, 0xab, 0x95, 0x4e, 0x5d, 0x44, 0x03, 0xd2, 0xa6, 0x95, 0xc1, 0x4a, 0xd8, 0x1f
};

static const uint8_t kat_rsa_sig[256] = {
    0x05, 0x5c, 0x52, 0x5b, 0xc5, 0x59, 0xea, 0x87, 0x7c, 0x35, 0xb8, 0xaf, 0x8a, 0xd6, 0xf4, 0x94,
    0xbe, 0xb3, 0x1d, 0x8d, 0x5a, 0x0b, 0x0e, 0x53, 0xb1, 0x51, 0xc7, 0x21, 0x14, 0x8f, 0xe7, 0x3d,
    0xab, 0x4c, 0x06, 0x48, 0x23, 0xfa, 0x30, 0x82, 0xb6, 0xe8, 0x04, 0x49, 0x23, 0x8b, 0x07, 0x10,
    0x2b, 0x1f, 0x32, 0x73, 0x8c, 0x9b, 0x93, 0x19, 0x1e, 0x0f, 0xd4, 0xc2, 0x46, 0x1e, 0xe0, 0xc0,
    0xe3, 0x89, 0x99, 0xe3, 0xa3, 0x8e, 0xa5, 0x7d, 0x4a, 0xd2, 0x14, 0x00, 0xc8, 0x2b, 0xd4, 0x4d,
    0x3c, 0xfa, 0x99, 0xb3, 0x16, 0xd8, 0xca, 0x89, 0xe1, 0x07, 0xf2, 0xbb, 0xae, 0x6b, 0xce, 0xe2,
    0x0b, 0xd5, 0xa1, 0x72, 0x0c, 0x96, 0xc8, 0x21, 0x6b, 0xb3, 0x90, 0x26, 0xb5, 0xc5, 0xbd, 0x61,
    0x9a, 0xdf, 0x3e, 0xb9, 0x9f, 0x3d, 0x0a, 0x9f, 0xc2, 0x3e, 0xf0, 0xa7, 0x58, 0x73, 0x86, 0xd1,
    0x5c, 0x01, 0x9d, 0x13, 0x71, 0xa9, 0x05, 0x0c, 0xe2, 0xc1, 0x17, 0x38, 0xf8, 0x8c, 0x22, 0xc6,
    0x6d, 0xb1, 0x25, 0xa1, 0xbf, 0x9a, 0x74, 0x5d, 0x24, 0x69, 0x60, 0x0a, 0x9b, 0x06, 0x2b, 0x05,
    0x02, 0x35, 0xeb, 0xd5, 0xd5, 0x2a, 0x8f, 0xc8, 0x3d, 0x1b, 0x89, 0x7e, 0x25, 0xc8, 0x5f, 0x5d,
    0x2f, 0x0c, 0x24, 0xb5, 0x24, 0xe3, 0xb0, 0x17, 0x0b, 0xaa, 0xb1, 0x4a, 0x29, 0x48, 0x93, 0xfa,
    0x68, 0x5a, 0x88, 0x3f, 0x2e, 0x5c, 0x4a, 0xfd, 0x45, 0xac, 0xf4, 0x29, 0xc3, 0x0d, 0x4b, 0x6e,
    0xd9, 0x6d, 0xcc, 0xfa, 0x97, 0x5e, 0x6e, 0xf2, 0x05, 0xab, 0x77, 0xfb, 0x73, 0xbd, 0x99, 0x5a,
    0x16, 0xc3, 0x1f, 0x39, 0xc1, 0x7d, 0xdc, 0xa2, 0x1a, 0x38, 0x42, 0x60, 0xca, 0xcd, 0xf6, 0x61,
    0x45, 0xb3, 0x4b, 0xca, 0x4a, 0x91, 0x99, 0xa1, 0x83, 0xd5, 0x66, 0x96, 0xb2, 0xce, 0xe0, 0x27
};

/* X.509 KAT: ISRG Root X1 — корневой сертификат Let's Encrypt (RSA-4096,
 * CN меняется десятилетиями): DER, CN, размер модуля (512 байт) */
static const char kat_cert[] =
    "\x30\x82\x05\x6b\x30\x82\x03\x53\xa0\x03\x02\x01\x02\x02\x11\x00\x82\x10\xcf\xb0\xd2\x40\xe3\x59\x44\x63\xe0\xbb\x63\x82\x8b\x00\x30\x0d\x06\x09\x2a\x86\x48\x86\xf7\x0d\x01\x01\x0b\x05\x00\x30\x4f\x31\x0b\x30\x09\x06\x03\x55\x04\x06\x13\x02"
    "\x55\x53\x31\x29\x30\x27\x06\x03\x55\x04\x0a\x13\x20\x49\x6e\x74\x65\x72\x6e\x65\x74\x20\x53\x65\x63\x75\x72\x69\x74\x79\x20\x52\x65\x73\x65\x61\x72\x63\x68\x20\x47\x72\x6f\x75\x70\x31\x15\x30\x13\x06\x03\x55\x04\x03\x13\x0c\x49\x53\x52\x47"
    "\x20\x52\x6f\x6f\x74\x20\x58\x31\x30\x1e\x17\x0d\x31\x35\x30\x36\x30\x34\x31\x31\x30\x34\x33\x38\x5a\x17\x0d\x33\x35\x30\x36\x30\x34\x31\x31\x30\x34\x33\x38\x5a\x30\x4f\x31\x0b\x30\x09\x06\x03\x55\x04\x06\x13\x02\x55\x53\x31\x29\x30\x27\x06"
    "\x03\x55\x04\x0a\x13\x20\x49\x6e\x74\x65\x72\x6e\x65\x74\x20\x53\x65\x63\x75\x72\x69\x74\x79\x20\x52\x65\x73\x65\x61\x72\x63\x68\x20\x47\x72\x6f\x75\x70\x31\x15\x30\x13\x06\x03\x55\x04\x03\x13\x0c\x49\x53\x52\x47\x20\x52\x6f\x6f\x74\x20\x58"
    "\x31\x30\x82\x02\x22\x30\x0d\x06\x09\x2a\x86\x48\x86\xf7\x0d\x01\x01\x01\x05\x00\x03\x82\x02\x0f\x00\x30\x82\x02\x0a\x02\x82\x02\x01\x00\xad\xe8\x24\x73\xf4\x14\x37\xf3\x9b\x9e\x2b\x57\x28\x1c\x87\xbe\xdc\xb7\xdf\x38\x90\x8c\x6e\x3c\xe6\x57"
    "\xa0\x78\xf7\x75\xc2\xa2\xfe\xf5\x6a\x6e\xf6\x00\x4f\x28\xdb\xde\x68\x86\x6c\x44\x93\xb6\xb1\x63\xfd\x14\x12\x6b\xbf\x1f\xd2\xea\x31\x9b\x21\x7e\xd1\x33\x3c\xba\x48\xf5\xdd\x79\xdf\xb3\xb8\xff\x12\xf1\x21\x9a\x4b\xc1\x8a\x86\x71\x69\x4a\x66"
    "\x66\x6c\x8f\x7e\x3c\x70\xbf\xad\x29\x22\x06\xf3\xe4\xc0\xe6\x80\xae\xe2\x4b\x8f\xb7\x99\x7e\x94\x03\x9f\xd3\x47\x97\x7c\x99\x48\x23\x53\xe8\x38\xae\x4f\x0a\x6f\x83\x2e\xd1\x49\x57\x8c\x80\x74\xb6\xda\x2f\xd0\x38\x8d\x7b\x03\x70\x21\x1b\x75"
    "\xf2\x30\x3c\xfa\x8f\xae\xdd\xda\x63\xab\xeb\x16\x4f\xc2\x8e\x11\x4b\x7e\xcf\x0b\xe8\xff\xb5\x77\x2e\xf4\xb2\x7b\x4a\xe0\x4c\x12\x25\x0c\x70\x8d\x03\x29\xa0\xe1\x53\x24\xec\x13\xd9\xee\x19\xbf\x10\xb3\x4a\x8c\x3f\x89\xa3\x61\x51\xde\xac\x87"
    "\x07\x94\xf4\x63\x71\xec\x2e\xe2\x6f\x5b\x98\x81\xe1\x89\x5c\x34\x79\x6c\x76\xef\x3b\x90\x62\x79\xe6\xdb\xa4\x9a\x2f\x26\xc5\xd0\x10\xe1\x0e\xde\xd9\x10\x8e\x16\xfb\xb7\xf7\xa8\xf7\xc7\xe5\x02\x07\x98\x8f\x36\x08\x95\xe7\xe2\x37\x96\x0d\x36"
    "\x75\x9e\xfb\x0e\x72\xb1\x1d\x9b\xbc\x03\xf9\x49\x05\xd8\x81\xdd\x05\xb4\x2a\xd6\x41\xe9\xac\x01\x76\x95\x0a\x0f\xd8\xdf\xd5\xbd\x12\x1f\x35\x2f\x28\x17\x6c\xd2\x98\xc1\xa8\x09\x64\x77\x6e\x47\x37\xba\xce\xac\x59\x5e\x68\x9d\x7f\x72\xd6\x89"
    "\xc5\x06\x41\x29\x3e\x59\x3e\xdd\x26\xf5\x24\xc9\x11\xa7\x5a\xa3\x4c\x40\x1f\x46\xa1\x99\xb5\xa7\x3a\x51\x6e\x86\x3b\x9e\x7d\x72\xa7\x12\x05\x78\x59\xed\x3e\x51\x78\x15\x0b\x03\x8f\x8d\xd0\x2f\x05\xb2\x3e\x7b\x4a\x1c\x4b\x73\x05\x12\xfc\xc6"
    "\xea\xe0\x50\x13\x7c\x43\x93\x74\xb3\xca\x74\xe7\x8e\x1f\x01\x08\xd0\x30\xd4\x5b\x71\x36\xb4\x07\xba\xc1\x30\x30\x5c\x48\xb7\x82\x3b\x98\xa6\x7d\x60\x8a\xa2\xa3\x29\x82\xcc\xba\xbd\x83\x04\x1b\xa2\x83\x03\x41\xa1\xd6\x05\xf1\x1b\xc2\xb6\xf0"
    "\xa8\x7c\x86\x3b\x46\xa8\x48\x2a\x88\xdc\x76\x9a\x76\xbf\x1f\x6a\xa5\x3d\x19\x8f\xeb\x38\xf3\x64\xde\xc8\x2b\x0d\x0a\x28\xff\xf7\xdb\xe2\x15\x42\xd4\x22\xd0\x27\x5d\xe1\x79\xfe\x18\xe7\x70\x88\xad\x4e\xe6\xd9\x8b\x3a\xc6\xdd\x27\x51\x6e\xff"
    "\xbc\x64\xf5\x33\x43\x4f\x02\x03\x01\x00\x01\xa3\x42\x30\x40\x30\x0e\x06\x03\x55\x1d\x0f\x01\x01\xff\x04\x04\x03\x02\x01\x06\x30\x0f\x06\x03\x55\x1d\x13\x01\x01\xff\x04\x05\x30\x03\x01\x01\xff\x30\x1d\x06\x03\x55\x1d\x0e\x04\x16\x04\x14\x79"
    "\xb4\x59\xe6\x7b\xb6\xe5\xe4\x01\x73\x80\x08\x88\xc8\x1a\x58\xf6\xe9\x9b\x6e\x30\x0d\x06\x09\x2a\x86\x48\x86\xf7\x0d\x01\x01\x0b\x05\x00\x03\x82\x02\x01\x00\x55\x1f\x58\xa9\xbc\xb2\xa8\x50\xd0\x0c\xb1\xd8\x1a\x69\x20\x27\x29\x08\xac\x61\x75"
    "\x5c\x8a\x6e\xf8\x82\xe5\x69\x2f\xd5\xf6\x56\x4b\xb9\xb8\x73\x10\x59\xd3\x21\x97\x7e\xe7\x4c\x71\xfb\xb2\xd2\x60\xad\x39\xa8\x0b\xea\x17\x21\x56\x85\xf1\x50\x0e\x59\xeb\xce\xe0\x59\xe9\xba\xc9\x15\xef\x86\x9d\x8f\x84\x80\xf6\xe4\xe9\x91\x90"
    "\xdc\x17\x9b\x62\x1b\x45\xf0\x66\x95\xd2\x7c\x6f\xc2\xea\x3b\xef\x1f\xcf\xcb\xd6\xae\x27\xf1\xa9\xb0\xc8\xae\xfd\x7d\x7e\x9a\xfa\x22\x04\xeb\xff\xd9\x7f\xea\x91\x2b\x22\xb1\x17\x0e\x8f\xf2\x8a\x34\x5b\x58\xd8\xfc\x01\xc9\x54\xb9\xb8\x26\xcc"
    "\x8a\x88\x33\x89\x4c\x2d\x84\x3c\x82\xdf\xee\x96\x57\x05\xba\x2c\xbb\xf7\xc4\xb7\xc7\x4e\x3b\x82\xbe\x31\xc8\x22\x73\x73\x92\xd1\xc2\x80\xa4\x39\x39\x10\x33\x23\x82\x4c\x3c\x9f\x86\xb2\x55\x98\x1d\xbe\x29\x86\x8c\x22\x9b\x9e\xe2\x6b\x3b\x57"
    "\x3a\x82\x70\x4d\xdc\x09\xc7\x89\xcb\x0a\x07\x4d\x6c\xe8\x5d\x8e\xc9\xef\xce\xab\xc7\xbb\xb5\x2b\x4e\x45\xd6\x4a\xd0\x26\xcc\xe5\x72\xca\x08\x6a\xa5\x95\xe3\x15\xa1\xf7\xa4\xed\xc9\x2c\x5f\xa5\xfb\xff\xac\x28\x02\x2e\xbe\xd7\x7b\xbb\xe3\x71"
    "\x7b\x90\x16\xd3\x07\x5e\x46\x53\x7c\x37\x07\x42\x8c\xd3\xc4\x96\x9c\xd5\x99\xb5\x2a\xe0\x95\x1a\x80\x48\xae\x4c\x39\x07\xce\xcc\x47\xa4\x52\x95\x2b\xba\xb8\xfb\xad\xd2\x33\x53\x7d\xe5\x1d\x4d\x6d\xd5\xa1\xb1\xc7\x42\x6f\xe6\x40\x27\x35\x5c"
    "\xa3\x28\xb7\x07\x8d\xe7\x8d\x33\x90\xe7\x23\x9f\xfb\x50\x9c\x79\x6c\x46\xd5\xb4\x15\xb3\x96\x6e\x7e\x9b\x0c\x96\x3a\xb8\x52\x2d\x3f\xd6\x5b\xe1\xfb\x08\xc2\x84\xfe\x24\xa8\xa3\x89\xda\xac\x6a\xe1\x18\x2a\xb1\xa8\x43\x61\x5b\xd3\x1f\xdc\x3b"
    "\x8d\x76\xf2\x2d\xe8\x8d\x75\xdf\x17\x33\x6c\x3d\x53\xfb\x7b\xcb\x41\x5f\xff\xdc\xa2\xd0\x61\x38\xe1\x96\xb8\xac\x5d\x8b\x37\xd7\x75\xd5\x33\xc0\x99\x11\xae\x9d\x41\xc1\x72\x75\x84\xbe\x02\x41\x42\x5f\x67\x24\x48\x94\xd1\x9b\x27\xbe\x07\x3f"
    "\xb9\xb8\x4f\x81\x74\x51\xe1\x7a\xb7\xed\x9d\x23\xe2\xbe\xe0\xd5\x28\x04\x13\x3c\x31\x03\x9e\xdd\x7a\x6c\x8f\xc6\x07\x18\xc6\x7f\xde\x47\x8e\x3f\x28\x9e\x04\x06\xcf\xa5\x54\x34\x77\xbd\xec\x89\x9b\xe9\x17\x43\xdf\x5b\xdb\x5f\xfe\x8e\x1e\x57"
    "\xa2\xcd\x40\x9d\x7e\x62\x22\xda\xde\x18\x27";

int tls_selftest(void)
{
    int fail = 0;
    uint8_t d[32], h2[32], pub[65];
    uint8_t zero[16], pt[16], ct[16], tag[16], hkey[20], key16[16], nonce[12];
    uint8_t priv[32];
    struct aes128 ak;
    int i;

    /* SHA-256 */
    sha256("abc", 3, d);
    if (memcmp(d, kat_sha_abc, 32) != 0) {
        printf("tls selftest FAIL: sha256\n");
        fail++;
    }

    /* SHA-384/SHA-512: сам TLS их не использует (наши наборы — P_SHA256),
     * но ими ПОДПИСАНЫ сертификаты, и без них проверка цепочки (§13.15)
     * не поднимается (WE1 подписан ecdsa-with-SHA384). Пустая строка —
     * отдельный вектор: она гоняет ветку дополнения, где данных нет. */
    {
        uint8_t h[64];

        sha384("abc", 3, h);
        if (memcmp(h, kat_sha384_abc, 48) != 0) {
            printf("tls selftest FAIL: sha384\n");
            fail++;
        }
        sha512("abc", 3, h);
        if (memcmp(h, kat_sha512_abc, 64) != 0) {
            printf("tls selftest FAIL: sha512\n");
            fail++;
        }
        sha512("", 0, h);
        if (memcmp(h, kat_sha512_empty, 64) != 0) {
            printf("tls selftest FAIL: sha512-empty\n");
            fail++;
        }
    }

    /* HMAC-SHA256 */
    memset(hkey, 0x0b, 20);
    hmac_sha256(hkey, 20, "Hi There", 8, d);
    if (memcmp(d, kat_hmac_1, 32) != 0) {
        printf("tls selftest FAIL: hmac-sha256\n");
        fail++;
    }

    /* AES-128 */
    for (i = 0; i < 16; i++) {
        key16[i] = (uint8_t)i;
        pt[i] = (uint8_t)(i * 0x11);
    }
    aes128_init(&ak, key16);
    aes128_encrypt(&ak, pt, ct);
    if (memcmp(ct, kat_aes_fips, 16) != 0) {
        printf("tls selftest FAIL: aes-128\n");
        fail++;
    }

    /* AES-128-GCM: эталон + расшифрование + отказ по подделанному тегу */
    memset(key16, 0, 16);
    memset(nonce, 0, 12);
    memset(zero, 0, 16);
    aes128_gcm_seal(key16, nonce, (const uint8_t *)"", 0, zero, 16, ct, tag);
    if (memcmp(ct, kat_gcm_ct, 16) != 0 || memcmp(tag, kat_gcm_tag, 16) != 0) {
        printf("tls selftest FAIL: gcm-seal\n");
        fail++;
    }
    aes128_gcm_open(key16, nonce, (const uint8_t *)"", 0, ct, 16, pt, tag);
    if (memcmp(pt, zero, 16) != 0) {
        printf("tls selftest FAIL: gcm-open\n");
        fail++;
    }
    tag[0] ^= 1;
    if (aes128_gcm_open(key16, nonce, (const uint8_t *)"", 0, ct, 16, pt,
                        tag) == 0) {
        printf("tls selftest FAIL: gcm-tamper-accepted\n");
        fail++;
    }

    /* bignum: 65^17 mod 3233 = 2790 */
    {
        struct bn x, ex, m, r, want;

        bn_setu32(&x, 65);
        bn_setu32(&ex, 17);
        bn_setu32(&m, 3233);
        bn_modexp(&r, &x, &ex, &m);
        bn_setu32(&want, 2790);
        if (bn_cmp(&r, &want) != 0) {
            printf("tls selftest FAIL: bignum-modexp\n");
            fail++;
        }
    }

    /* P-256: приватные ключи 2 и 5 → открытые 2G, 5G */
    memset(priv, 0, 32);
    priv[31] = 2;
    p256_make_pub(priv, pub);
    if (pub[0] != 0x04 || memcmp(pub + 1, kat_2G, 64) != 0) {
        printf("tls selftest FAIL: p256-make-pub(2G)\n");
        fail++;
    }
    priv[31] = 5;
    p256_make_pub(priv, pub);
    if (pub[0] != 0x04 || memcmp(pub + 1, kat_5G, 64) != 0) {
        printf("tls selftest FAIL: p256-make-pub(5G)\n");
        fail++;
    }

    /* на кривой / не на кривой (последний байт Y подделан) */
    pub[0] = 0x04;
    memcpy(pub + 1, kat_5G, 64);
    if (p256_valid(pub) != 1) {
        printf("tls selftest FAIL: p256-valid-on-curve\n");
        fail++;
    }
    pub[64] ^= 1;
    if (p256_valid(pub) != 0) {
        printf("tls selftest FAIL: p256-valid-off-curve\n");
        fail++;
    }

    /* ECDSA: верная подпись проходит, битый хеш — нет */
    if (p256_ecdsa_verify(kat_ecdsa_pub, kat_ecdsa_hash, 32,
                          kat_ecdsa_sig, (int)sizeof(kat_ecdsa_sig)) != 1) {
        printf("tls selftest FAIL: ecdsa-verify\n");
        fail++;
    }
    memcpy(h2, kat_ecdsa_hash, 32);
    h2[0] ^= 1;
    if (p256_ecdsa_verify(kat_ecdsa_pub, h2, 32,
                          kat_ecdsa_sig, (int)sizeof(kat_ecdsa_sig)) != 0) {
        printf("tls selftest FAIL: ecdsa-tamper-accepted\n");
        fail++;
    }

    /* ECDH: privA × pubB == ожидаемому общему секрету */
    if (p256_ecdh(kat_ecdh_a, kat_ecdh_pubb, d) != 0 ||
        memcmp(d, kat_ecdh_x, 32) != 0) {
        printf("tls selftest FAIL: ecdh\n");
        fail++;
    }

    /* RSA PKCS#1 v1.5: верная подпись проходит, битый хеш — нет */
    {
        struct x509_pub rk;

        memset(&rk, 0, sizeof(rk));
        rk.type = X509_KEY_RSA;
        memcpy(rk.n, kat_rsa_n, 256);
        rk.nlen = 256;
        rk.e[0] = 0x01;
        rk.e[1] = 0x00;
        rk.e[2] = 0x01;
        rk.elen = 3;
        if (x509_verify_sig(&rk, X509_H_SHA256, kat_rsa_hash, 32,
                            kat_rsa_sig, 256) != 1) {
            printf("tls selftest FAIL: rsa-verify\n");
            fail++;
        }
        memcpy(h2, kat_rsa_hash, 32);
        h2[0] ^= 1;
        if (x509_verify_sig(&rk, X509_H_SHA256, h2, 32,
                            kat_rsa_sig, 256) == 1) {
            printf("tls selftest FAIL: rsa-tamper-accepted\n");
            fail++;
        }
    }

    /* X.509: ISRG Root X1 → поля ключа, canonical-имена и — главное —
     * СОБСТВЕННАЯ подпись (RSA-4096 + SHA-256, самый крупный путь
     * DigestInfo). Битый хеш обязан отвергаться: это проверка того, что
     * x509_verify_sig реально сверяет, а не «всегда да». */
    {
        struct x509_cert cc;
        uint8_t hx[64];

        if (x509_parse_cert((const uint8_t *)kat_cert,
                            (int)sizeof(kat_cert) - 1, &cc) != 0) {
            printf("tls selftest FAIL: x509-parse\n");
            fail++;
        } else if (cc.pub.type != X509_KEY_RSA || cc.pub.nlen != 512 ||
                   cc.pub.elen != 3 || cc.pub.e[0] != 0x01 ||
                   cc.pub.e[1] != 0x00 || cc.pub.e[2] != 0x01 ||
                   strcmp(cc.pub.cn, "ISRG Root X1") != 0 ||
                   strcmp(cc.pub.issuer, "ISRG Root X1") != 0 ||
                   cc.is_ca != 1 || cc.sig_hash != X509_H_SHA256 ||
                   cc.siglen != 512 ||
                   strcmp(cc.subject,
                          "c=us,o=internet security research group,"
                          "cn=isrg root x1") != 0 ||
                   strcmp(cc.subject, cc.issuer) != 0) {
            printf("tls selftest FAIL: x509-fields\n");
            fail++;
        } else {
            sha256(cc.tbs, cc.tbslen, hx);
            if (x509_verify_sig(&cc.pub, cc.sig_hash, hx, 32, cc.sig,
                                cc.siglen) != 1) {
                printf("tls selftest FAIL: x509-selfsig\n");
                fail++;
            }
            hx[0] ^= 1;
            if (x509_verify_sig(&cc.pub, cc.sig_hash, hx, 32, cc.sig,
                                cc.siglen) == 1) {
                printf("tls selftest FAIL: x509-selfsig-tamper\n");
                fail++;
            }
        }
    }

    if (fail == 0)
        printf("tls selftest: OK (sha256 sha384 sha512 hmac aes gcm "
               "bignum p256 ecdsa ecdh rsa x509)\n");
    else
        printf("tls selftest: %d FAILED\n", fail);
    return fail;
}
