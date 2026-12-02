/* x509.c — разбор X.509 и проверка цепочки сертификатов (docs §13.15).
 *
 * Три слоя, от «просто вытащить ключ» до «доверяем ли мы этому сайту»:
 *
 *   1. DER-разбор (как и раньше): каждый TLV проходит проверку границ —
 *      входные байты НЕ доверенные. x509_parse_cert дополнительно
 *      вытаскивает subject/issuer целиком (каноническими строками),
 *      basicConstraints, subjectAltName и подпись сертификата.
 *   2. Проверка подписи x509_verify_sig: RSA — PKCS#1 v1.5 с DigestInfo
 *      (SHA-256/384/512), EC — ECDSA-P-256 через p256 (хеш длиннее
 *      32 байт обрезается слева). RSA вынесен в x509_rsa_public, им же
 *      пользуется kRSA-ветка TLS.
 *   3. Проверка цепочки x509_verify_chain: свернуть присланную сервером
 *      цепочку «каждый подписан ключом следующего», затем найти якорь
 *      в хранилище /etc/ssl/cert.pem и сверить имя хоста с SAN/CN.
 *
 * Хранилище читается ПОТОКОМ (fd + буфер на 1 КиБ + DER на 4 КиБ): полный
 * бандл — ~190 КиБ, держать его в памяти ради одного сравнения субъектов
 * незачем, а память user-процесса в этой ОС и так живёт на static'ах.
 *
 * Чего сознательно НЕ делаем (SIMPLIFIED, помечено в x509.h): сроки
 * действия (нет часов), CRL/OCSP, SHA-1 и RSA-PSS, ECDSA вне P-256.
 */
#include "x509.h"
#include "sha256.h"
#include "sha512.h"
#include "p256.h"
#include "bignum.h"
#include "string.h"
#include "syscall.h"    /* open/read/close — как в tls.c, номера Linux   */

/* --- сырой DER ---------------------------------------------------------- */

/* Заголовок TLV: возвращает его размер или -1. tag/vlen — результат.
 * Длинная форма длины — до 4 байт; переполнение отсекается ДО сдвига. */
static int der_hdr(const uint8_t *p, int avail, int *tag, int *vlen)
{
    int i, n, k;

    if (avail < 2)
        return -1;
    *tag = p[0];
    i = 1;
    if (p[1] & 0x80) {
        n = p[1] & 0x7f;
        if (n == 0 || n > 4 || avail < 2 + n)
            return -1;
        *vlen = 0;
        for (k = 0; k < n; k++) {
            if (*vlen > 0x7fffff)              /* защита от UB-переполнения */
                return -1;
            *vlen = (*vlen << 8) | p[2 + k];
        }
        i = 2 + n;
    } else {
        *vlen = p[1];
        i = 2;                                  /* tag + байт длины        */
    }
    if (*vlen > avail - i)                     /* значение не влезает      */
        return -1;
    return i;
}

/* Пропустить TLV с ожидаемым тегом: 0 — ок. */
static int der_skip(const uint8_t **pp, const uint8_t *end, int want,
                    const uint8_t **vptr, int *vlen)
{
    int hl, tag, len;

    hl = der_hdr(*pp, (int)(end - *pp), &tag, &len);
    if (hl < 0 || (want && tag != want))
        return -1;
    if (vptr)
        *vptr = *pp + hl;
    if (vlen)
        *vlen = len;
    *pp += hl + len;
    return 0;
}

/* --- имена --------------------------------------------------------------- */

/* CN (2.5.4.3) из Name = SEQ{SET{SEQ{OID, значение}}} — первый
 * встретившийся. Значение копируется байтами как есть (для вывода -v;
 * сюрпризы не-ASCII уходят в stdout как есть — как в ls). */
static void name_cn(const uint8_t *val, int vlen, char *out, int max)
{
    static const uint8_t CN_OID[3] = { 0x55, 0x04, 0x03 };
    const uint8_t *p = val, *end = val + vlen;

    out[0] = 0;
    while (p < end) {
        int hl, tag, slen;
        const uint8_t *r, *rend;

        hl = der_hdr(p, (int)(end - p), &tag, &slen);
        if (hl < 0 || (tag != 0x31 && tag != 0x30))
            return;                             /* кривой Name — не беда   */
        r = p + hl;
        rend = p + hl + slen;
        while (r < rend) {
            int ah, atag, alen, oh, otag, olen, is_cn;
            const uint8_t *a, *aend;

            ah = der_hdr(r, (int)(rend - r), &atag, &alen);
            if (ah < 0 || atag != 0x30)
                return;
            a = r + ah;
            aend = r + ah + alen;
            oh = der_hdr(a, (int)(aend - a), &otag, &olen);
            if (oh < 0 || otag != 0x06)
                return;
            is_cn = (olen == 3 && memcmp(a + oh, CN_OID, 3) == 0);
            a += oh + olen;
            if (is_cn && !out[0]) {
                int vh, vtag, vl;

                vh = der_hdr(a, (int)(aend - a), &vtag, &vl);
                if (vh > 0 && vl > 0) {
                    int n = vl > max - 1 ? max - 1 : vl;

                    memcpy(out, a + vh, (size_t)n);
                    out[n] = 0;
                }
            }
            r = aend;
        }
        p += hl + slen;
    }
}

/* Короткие метки для атрибутов Name. Неизвестный OID получает «x» и
 * HEX-хвост: сравнение «issuer у ребёнка == subject у родителя» должно
 * оставаться детерминированным даже для экзотических имён. */
static const char *attr_label(const uint8_t *oid, int olen)
{
    static const uint8_t C[3]  = { 0x55, 0x04, 0x06 };
    static const uint8_t O[3]  = { 0x55, 0x04, 0x0a };
    static const uint8_t OU[3] = { 0x55, 0x04, 0x0b };
    static const uint8_t CN[3] = { 0x55, 0x04, 0x03 };
    static const uint8_t L[3]  = { 0x55, 0x04, 0x07 };
    static const uint8_t ST[3] = { 0x55, 0x04, 0x08 };
    static const uint8_t SN[3] = { 0x55, 0x04, 0x04 };
    static const uint8_t SER[3]= { 0x55, 0x04, 0x05 };
    static const uint8_t DC[10]= { 0x09, 0x92, 0x26, 0x89, 0x93, 0xf2,
                                   0x2c, 0x64, 0x01, 0x19 };
    static const uint8_t MAIL[9] = { 0x2a, 0x86, 0x48, 0x86, 0xf7,
                                     0x0d, 0x01, 0x09, 0x01 };

    if (olen == 3 && memcmp(oid, C, 3) == 0)   return "c";
    if (olen == 3 && memcmp(oid, O, 3) == 0)   return "o";
    if (olen == 3 && memcmp(oid, OU, 3) == 0)  return "ou";
    if (olen == 3 && memcmp(oid, CN, 3) == 0)  return "cn";
    if (olen == 3 && memcmp(oid, L, 3) == 0)   return "l";
    if (olen == 3 && memcmp(oid, ST, 3) == 0)  return "st";
    if (olen == 3 && memcmp(oid, SN, 3) == 0)  return "sn";
    if (olen == 3 && memcmp(oid, SER, 3) == 0) return "serial";
    if (olen == 10 && memcmp(oid, DC, 10) == 0)  return "dc";
    if (olen == 9 && memcmp(oid, MAIL, 9) == 0)  return "email";
    return "x";                                /* неизвестный OID          */
}

/* Каноническая строка Name: «c=us,o=google trust services llc,cn=gts
 * root r4» — по одному «метка=значение» на атрибут, через запятую, в
 * нижнем регистре (регистр по RFC 4518 не значим). Значения — из
 * PrintableString/UTF8/IA5/Teletex как есть, BMPString (UTF-16BE) —
 * каждый второй байт. Потолок max обрезает длину (SIMPLIFIED: длинные
 * экзотические имена могут совпасть обрезками — на практике CA-имена
 * ≤ 80 байт). */
static void name_canon(const uint8_t *val, int vlen, char *out, int max)
{
    const uint8_t *p = val, *end = val + vlen;
    int n = 0;

    out[0] = 0;
    while (p < end) {
        int hl, tag, slen;
        const uint8_t *r, *rend;

        hl = der_hdr(p, (int)(end - p), &tag, &slen);
        if (hl < 0 || (tag != 0x31 && tag != 0x30))
            return;                             /* кривой Name — не беда   */
        r = p + hl;
        rend = p + hl + slen;
        while (r < rend) {
            int ah, atag, alen, oh, otag, olen;
            const uint8_t *a, *aend;
            const char *label;

            ah = der_hdr(r, (int)(rend - r), &atag, &alen);
            if (ah < 0 || atag != 0x30)
                return;
            a = r + ah;
            aend = r + ah + alen;
            oh = der_hdr(a, (int)(aend - a), &otag, &olen);
            if (oh < 0 || otag != 0x06)
                return;
            label = attr_label(a + oh, olen);
            a += oh + olen;

            /* значение: строковый TLV */
            {
                int vh, vtag, vl, i;
                const uint8_t *v;

                vh = der_hdr(a, (int)(aend - a), &vtag, &vl);
                if (vh < 0)
                    return;
                v = a + vh;

                if (n && n < max - 1)
                    out[n++] = ',';
                for (i = 0; label[i] && n < max - 1; i++)
                    out[n++] = label[i];
                if (n < max - 1)
                    out[n++] = '=';
                for (i = 0; i < vl && n < max - 1; i++) {
                    uint8_t c = v[i];

                    if (vtag == 0x1e) {         /* BMPString: байты пар     */
                        if (i & 1)
                            continue;
                        c = v[i];
                    }
                    if (c >= 'A' && c <= 'Z')
                        c = (uint8_t)(c + 32);  /* регистр не значим        */
                    out[n++] = (char)c;
                }
            }
            r = aend;
        }
        p += hl + slen;
    }
    out[n] = 0;
}

/* Сравнение канонических имён: оба уже в нижнем регистре, но на всякий
 * случай — построчное безразличие к регистру. */
static int name_eq(const char *a, const char *b)
{
    for (; *a && *b; a++, b++) {
        int ca = (unsigned char)*a, cb = (unsigned char)*b;

        if (ca >= 'A' && ca <= 'Z')
            ca += 32;
        if (cb >= 'A' && cb <= 'Z')
            cb += 32;
        if (ca != cb)
            return 0;
    }
    return *a == *b;
}

/* --- OID подписи и расширения -------------------------------------------- */

/* sha256WithRSAEncryption / sha384 / sha512 */
static const uint8_t OID_RSA_SHA256[9] = { 0x2a, 0x86, 0x48, 0x86, 0xf7,
                                           0x0d, 0x01, 0x01, 0x0b };
static const uint8_t OID_RSA_SHA384[9] = { 0x2a, 0x86, 0x48, 0x86, 0xf7,
                                           0x0d, 0x01, 0x01, 0x0c };
static const uint8_t OID_RSA_SHA512[9] = { 0x2a, 0x86, 0x48, 0x86, 0xf7,
                                           0x0d, 0x01, 0x01, 0x0d };
/* ecdsa-with-SHA256 / SHA384 / SHA512 */
static const uint8_t OID_EC_SHA256[8]  = { 0x2a, 0x86, 0x48, 0xce, 0x3d,
                                           0x04, 0x03, 0x02 };
static const uint8_t OID_EC_SHA384[8]  = { 0x2a, 0x86, 0x48, 0xce, 0x3d,
                                           0x04, 0x03, 0x03 };
static const uint8_t OID_EC_SHA512[8]  = { 0x2a, 0x86, 0x48, 0xce, 0x3d,
                                           0x04, 0x03, 0x04 };

/* AlgorithmIdentifier → X509_H_*. 0 — неизвестный/неподдерживаемый. */
static int sigalg_hash(const uint8_t *alg, int alen)
{
    const uint8_t *q = alg, *qend = alg + alen;
    int oh, otag, olen;

    oh = der_hdr(q, (int)(qend - q), &otag, &olen);
    if (oh < 0 || otag != 0x06)
        return 0;
    q += oh;
    if (olen == 9 && memcmp(q, OID_RSA_SHA256, 9) == 0) return X509_H_SHA256;
    if (olen == 9 && memcmp(q, OID_RSA_SHA384, 9) == 0) return X509_H_SHA384;
    if (olen == 9 && memcmp(q, OID_RSA_SHA512, 9) == 0) return X509_H_SHA512;
    if (olen == 8 && memcmp(q, OID_EC_SHA256, 8) == 0)  return X509_H_SHA256;
    if (olen == 8 && memcmp(q, OID_EC_SHA384, 8) == 0)  return X509_H_SHA384;
    if (olen == 8 && memcmp(q, OID_EC_SHA512, 8) == 0)  return X509_H_SHA512;
    return 0;                                     /* SHA-1, PSS и прочее   */
}

/* Типы ключей в subjectPublicKeyInfo (нужны парсеру и якорям). */
static const uint8_t OID_RSA[9]   = { 0x2a, 0x86, 0x48, 0x86, 0xf7,
                                      0x0d, 0x01, 0x01, 0x01 };
static const uint8_t OID_EC[7]    = { 0x2a, 0x86, 0x48, 0xce, 0x3d,
                                      0x02, 0x01 };
static const uint8_t OID_P256[8]  = { 0x2a, 0x86, 0x48, 0xce, 0x3d,
                                      0x03, 0x01, 0x07 };
/* basicConstraints (2.5.29.19) и subjectAltName (2.5.29.17) */
static const uint8_t OID_SAN[3]   = { 0x55, 0x1d, 0x11 };
static const uint8_t OID_BC[3]    = { 0x55, 0x1d, 0x13 };

/* subjectAltName: SEQUENCE OF GeneralName внутри OCTET STRING. Нас
 * интересуют dNSName (context 2, primitive — байт 0x82) и iPAddress
 * (context 7 — 0x87, только IPv4 по 4 байта). Остальное (URI, email,
 * directoryName) пропускаем. */
static void parse_san(const uint8_t *val, int vlen, struct x509_cert *out)
{
    const uint8_t *p = val, *end = val + vlen;
    int hl, tag, slen;

    hl = der_hdr(p, (int)(end - p), &tag, &slen);
    if (hl < 0 || tag != 0x30)
        return;
    p += hl;
    end = p + slen;
    while (p < end) {
        int nh, ntag, nlen;

        nh = der_hdr(p, (int)(end - p), &ntag, &nlen);
        if (nh < 0)
            return;
        if (ntag == 0x82 && nlen > 0 &&
            out->nsan < X509_SAN_MAX) {
            char *d = out->san[out->nsan];
            int i, n = nlen > 63 ? 63 : nlen;

            for (i = 0; i < n; i++) {
                uint8_t c = p[nh + i];

                d[i] = (c >= 'A' && c <= 'Z') ? (char)(c + 32) : (char)c;
            }
            d[n] = 0;
            out->nsan++;
        } else if (ntag == 0x87 && nlen == 4 && out->nip < X509_IP_MAX) {
            memcpy(out->ip[out->nip], p + nh, 4);
            out->nip++;
        }
        p += nh + nlen;
    }
}

/* basicConstraints ::= SEQUENCE { cA BOOLEAN DEFAULT FALSE, pathLen? } */
static int parse_bc(const uint8_t *val, int vlen)
{
    const uint8_t *p = val, *end = val + vlen;
    int hl, tag, slen;

    hl = der_hdr(p, (int)(end - p), &tag, &slen);
    if (hl < 0 || tag != 0x30)
        return 0;
    p += hl;
    end = p + slen;
    if (p < end && p[0] == 0x01) {              /* BOOLEAN                 */
        int bh, btag, bl;

        bh = der_hdr(p, (int)(end - p), &btag, &bl);
        if (bh < 0 || bl != 1)
            return 0;
        return p[bh] != 0;
    }
    return 0;                                    /* cA отсутствует = FALSE  */
}

/* --- разбор сертификата ------------------------------------------------- */

/* Ключ (RSA n,e или EC P-256 точка) из subjectPublicKeyInfo. Вход —
 * содержимое SPKI (после заголовка SEQUENCE). */
static int parse_spki(const uint8_t *val, int vlen, struct x509_pub *out)
{
    const uint8_t *p = val, *end = val + vlen;
    const uint8_t *alg, *bitstr;
    int alen, blen;

    if (der_skip(&p, end, 0x30, &alg, &alen) != 0)
        return -1;
    /* AlgorithmIdentifier: OID [+ параметры] */
    {
        const uint8_t *q = alg, *qend = alg + alen;
        int oh, otag, olen;

        oh = der_hdr(q, (int)(qend - q), &otag, &olen);
        if (oh < 0 || otag != 0x06)
            return -1;
        if (olen == (int)sizeof(OID_RSA) &&
            memcmp(q + oh, OID_RSA, sizeof(OID_RSA)) == 0) {
            out->type = X509_KEY_RSA;
        } else if (olen == (int)sizeof(OID_EC) &&
                   memcmp(q + oh, OID_EC, sizeof(OID_EC)) == 0) {
            /* параметры ОБЯЗАНЫ быть именованной кривой P-256 (RFC 5480) */
            int ph, ptag, plen;

            q += oh + olen;
            ph = der_hdr(q, (int)(qend - q), &ptag, &plen);
            if (ph < 0 || ptag != 0x06 ||
                plen != (int)sizeof(OID_P256) ||
                memcmp(q + ph, OID_P256, sizeof(OID_P256)) != 0) {
                out->type = X509_KEY_NONE;      /* напр. P-384 — не умеем  */
                return 0;
            }
            out->type = X509_KEY_EC;
        } else {
            /* Незнакомый алгоритм ключа: помечаем NONE и НЕ роняем разбор.
             * Сервер вправе прислать в цепочке корень, который мы не
             * поддерживаем (P-384 у GTS Root R4) — его ключ просто не будет
             * использован: доверие остановится на поддерживаемом якоре
             * НИЖЕ (WE1). Раньше падение parse_spki убивало ВСЮ цепочку
             * («cannot parse server certificate»), хотя до корня дело даже
             * не доходило (поймано на реальной цепочке opencode.ai). */
            out->type = X509_KEY_NONE;
            return 0;
        }
    }

    if (der_skip(&p, end, 0x03, &bitstr, &blen) != 0)
        return -1;
    if (blen < 2 || bitstr[0] != 0)             /* unused bits must be 0   */
        return -1;
    bitstr++;
    blen--;

    if (out->type == X509_KEY_RSA) {
        const uint8_t *k = bitstr, *kend = bitstr + blen;
        const uint8_t *v;
        int vlen2;

        /* RSAPublicKey ::= SEQUENCE { n INTEGER, e INTEGER } */
        if (der_skip(&k, kend, 0x30, &v, &vlen2) != 0)
            return -1;
        kend = v + vlen2;
        k = v;
        /* n */
        {
            int nh, ntag, nl;
            const uint8_t *np;

            nh = der_hdr(k, (int)(kend - k), &ntag, &nl);
            if (nh < 0 || ntag != 0x02)
                return -1;
            /* Ведущие нули INTEGER (знаковый байт) — НЕ часть модуля:
             * модуль RSA-4096 в DER занимает 513 байт, а «сырье» ключа —
             * минимальная запись числа (≤512). Отсекаем ДО проверки
             * размера, иначе знаковый 0x00 ломает вмещающий буфер. */
            np = k + nh;
            while (nl > 0 && np[0] == 0) {
                np++;
                nl--;
            }
            if (nl == 0 || nl > (int)sizeof(out->n))
                return -1;
            memcpy(out->n, np, (size_t)nl);
            out->nlen = nl;
            k = np + nl;                        /* за INTEGER целиком       */
        }
        /* e */
        {
            int eh, etag, el;

            eh = der_hdr(k, (int)(kend - k), &etag, &el);
            if (eh < 0 || etag != 0x02 || el < 1 ||
                el > (int)sizeof(out->e))
                return -1;
            memcpy(out->e, k + eh, (size_t)el);
            out->elen = el;
        }
        return 0;
    }

    /* EC: точка uncompressed, ровно 65 байт */
    if (blen != 65 || bitstr[0] != 0x04)
        return -1;
    memcpy(out->ec, bitstr, 65);
    return 0;
}

int x509_parse_cert(const uint8_t *der, int len, struct x509_cert *out)
{
    const uint8_t *p = der, *end = der + len;
    const uint8_t *seq, *tbs, *tbs_hdr, *alg;
    int vlen, tbslen, alen;

    memset(out, 0, sizeof(*out));

    /* Certificate ::= SEQUENCE { tbsCertificate, sigAlg, sigValue }
     *
     * ВНИМАНИЕ: нельзя звать der_skip(&p, end, 0x30, &p, &vlen) —
     * der_skip и «отдаёт указатель на содержимое» (vptr), и «уводит pp
     * за TLV». При pp == vptr это дважды сдвигает p (поймано KAT'ом
     * ISRG Root X1: парсер уходил в середину tbs и всё отвергал).
     * Поэтому сначала во временную seq, потом p = seq. */
    if (der_skip(&p, end, 0x30, &seq, &vlen) != 0)
        return -1;
    p = seq;
    end = seq + vlen;

    /* tbsCertificate — запоминаем границы: это и есть то, что подписано.
     * ВАЖНО: подписывается весь TLV (заголовок + содержимое), поэтому
     * out->tbs — начало TLV, а длина — p после der_skip минус начало.
     * (Если хранить только содержимое, хеш не сойдётся ни с одним
     * сертификатом — поймано на self-sig ISRG Root X1.) */
    tbs_hdr = p;
    if (der_skip(&p, end, 0x30, &tbs, &tbslen) != 0)
        return -1;
    out->tbs = tbs_hdr;
    out->tbslen = (int)(p - tbs_hdr);

    /* содержимое tbs: [0]?, serial, sig, issuer, validity, subject, spki,
     * [1]? [2]? [3] extensions? */
    {
        const uint8_t *q = tbs, *qend = tbs + tbslen;

        if (q < qend && q[0] == 0xa0)           /* optional version [0]   */
            if (der_skip(&q, qend, 0, 0, 0) != 0)
                return -1;
        if (der_skip(&q, qend, 0x02, 0, 0) != 0)     /* serialNumber       */
            return -1;
        if (der_skip(&q, qend, 0x30, 0, 0) != 0)     /* signature AlgId     */
            return -1;
        /* issuer — канонически и CN-для-вывода */
        {
            const uint8_t *val;
            int vlen2;

            if (der_skip(&q, qend, 0x30, &val, &vlen2) != 0)
                return -1;
            name_canon(val, vlen2, out->issuer,
                       (int)sizeof(out->issuer));
            name_cn(val, vlen2, out->pub.issuer,
                    (int)sizeof(out->pub.issuer));
        }
        if (der_skip(&q, qend, 0x30, 0, 0) != 0)     /* validity             */
            return -1;                    /* СРОКИ НЕ ПРОВЕРЯЕМ (нет      */
                                          /* часов — SIMPLIFIED)          */
        /* subject */
        {
            const uint8_t *val;
            int vlen2;

            if (der_skip(&q, qend, 0x30, &val, &vlen2) != 0)
                return -1;
            name_canon(val, vlen2, out->subject,
                       (int)sizeof(out->subject));
            name_cn(val, vlen2, out->pub.cn, (int)sizeof(out->pub.cn));
        }
        /* subjectPublicKeyInfo */
        {
            const uint8_t *val;
            int vlen2;

            if (der_skip(&q, qend, 0x30, &val, &vlen2) != 0)
                return -1;
            if (parse_spki(val, vlen2, &out->pub) != 0)
                return -1;
        }
        /* опциональные unique ID'ы пропускаем, расширения разбираем */
        while (q < qend && (*q == 0xa1 || *q == 0xa2))
            if (der_skip(&q, qend, 0, 0, 0) != 0)
                return -1;
        if (q < qend && *q == 0xa3) {             /* [3] extensions        */
            const uint8_t *elist, *e, *eend;
            int elen, sh, stag, slen;

            if (der_skip(&q, qend, 0xa3, &elist, &elen) != 0)
                return -1;
            /* Extensions ::= SEQUENCE OF Extension
             * der_hdr возвращает РАЗМЕР заголовка (>0), а не 0 — поэтому
             * тут < 0, а не != 0 (иначе расширения отвергались всегда). */
            if (der_hdr(elist, (int)(elen), &stag, &slen) < 0 ||
                stag != 0x30)
                return -1;
            sh = (elist[1] & 0x80) ? 2 + (elist[1] & 0x7f) : 2;
            e = elist + sh;
            eend = elist + sh + slen;
            while (e < eend) {
                const uint8_t *v, *x, *xend;
                int hh, htag, hlen, oh, otag, olen, ilen;

                /* Extension ::= SEQ{OID, [critical BOOLEAN], OCTET STRING} */
                hh = der_hdr(e, (int)(eend - e), &htag, &hlen);
                if (hh < 0 || htag != 0x30)
                    break;
                x = e + hh;
                xend = e + hh + hlen;
                oh = der_hdr(x, (int)(xend - x), &otag, &olen);
                if (oh < 0 || otag != 0x06)
                    break;
                /* ВАЖНО: длина внутреннего OCTET STRING пишется в ilen, а НЕ
                 * в hlen — hlen держит длину всего Extension и нужен ниже
                 * для `e += hh + hlen`. Запись в hlen сбивала шаг цикла:
                 * следующее расширение (в нашем стабе — SAN, идущий после
                 * basicConstraints) не находилось (поймано sandbg). */
                if (olen == 3 && memcmp(x + oh, OID_SAN, 3) == 0) {
                    x += oh + olen;
                    if (x < xend && *x == 0x01)   /* optional critical     */
                        der_skip(&x, xend, 0, 0, 0);
                    if (der_skip(&x, xend, 0x04, &v, &ilen) == 0)
                        parse_san(v, ilen, out);
                } else if (olen == 3 &&
                           memcmp(x + oh, OID_BC, 3) == 0) {
                    x += oh + olen;
                    if (x < xend && *x == 0x01)
                        der_skip(&x, xend, 0, 0, 0);
                    if (der_skip(&x, xend, 0x04, &v, &ilen) == 0)
                        out->is_ca = parse_bc(v, ilen);
                }
                e += hh + hlen;
            }
        }
    }

    /* Вне tbs: AlgorithmIdentifier подписи + BIT STRING с подписью */
    if (der_skip(&p, end, 0x30, &alg, &alen) != 0)
        return -1;
    out->sig_hash = sigalg_hash(alg, alen);
    {
        const uint8_t *sig;
        int slen, hh, stag;

        hh = der_hdr(p, (int)(end - p), &stag, &slen);
        if (hh < 0 || stag != 0x03)
            return -1;
        sig = p + hh;
        if (slen < 2 || sig[0] != 0)             /* unused bits must be 0   */
            return -1;
        sig++;
        slen--;
        if (slen > (int)sizeof(out->sig))
            return -1;
        memcpy(out->sig, sig, (size_t)slen);
        out->siglen = slen;
    }
    return 0;
}

/* «Старый» интерфейс: только ключ + CN'ы (нужен ServerKeyExchange). */
int x509_parse(const uint8_t *der, int len, struct x509_pub *out)
{
    struct x509_cert c;

    if (x509_parse_cert(der, len, &c) != 0)
        return -1;
    *out = c.pub;
    return 0;
}

/* --- RSA: открытое «шифрование» и проверка подписи -----------------------
 * Обе операции — modexp с экспонентой через bignum. Рабочие числа —
 * файловые static'и (стек user-программы — 16 КиБ, bn_modexp его не
 * переживает; как и в tls.c). */

static struct bn B_N, B_E, B_M, B_R;

int x509_rsa_public(const struct x509_pub *k, const uint8_t *in, int inlen,
                    uint8_t *out)
{
    if (k->type != X509_KEY_RSA || k->nlen < 1 || k->nlen > 512 ||
        inlen != k->nlen)
        return -1;
    bn_from_be(&B_N, k->n, k->nlen);
    bn_from_be(&B_E, k->e, k->elen);
    bn_from_be(&B_M, in, inlen);
    if (bn_cmp(&B_M, &B_N) >= 0)
        return -1;                          /* m >= n — только у подделки */
    bn_modexp(&B_R, &B_M, &B_E, &B_N);
    return bn_to_be(&B_R, out, k->nlen);    /* 0 — ок (ведущие нули падим) */
}

/* DigestInfo (RFC 8017 §9.2): 19 байт ASN.1-обвязки + сам хеш. У трёх
 * хешей отличаются три байта — длина SEQ, последний байт OID и длина
 * OCTET STRING, поэтому лежат таблицей. */
struct digest_info {
    int      hash;                        /* X509_H_*                      */
    int      hlen;                        /* длина хеша                    */
    uint8_t  di[19];                      /* префикс до хеша               */
};

static const struct digest_info DIGESTS[] = {
    { X509_H_SHA256, 32, { 0x30, 0x31, 0x30, 0x0d, 0x06, 0x09, 0x60, 0x86,
                           0x48, 0x01, 0x65, 0x03, 0x04, 0x02, 0x01, 0x05,
                           0x00, 0x04, 0x20 } },
    { X509_H_SHA384, 48, { 0x30, 0x41, 0x30, 0x0d, 0x06, 0x09, 0x60, 0x86,
                           0x48, 0x01, 0x65, 0x03, 0x04, 0x02, 0x02, 0x05,
                           0x00, 0x04, 0x30 } },
    { X509_H_SHA512, 64, { 0x30, 0x51, 0x30, 0x0d, 0x06, 0x09, 0x60, 0x86,
                           0x48, 0x01, 0x65, 0x03, 0x04, 0x02, 0x03, 0x05,
                           0x00, 0x04, 0x40 } },
};

/* Подпись RSA PKCS#1 v1.5 (EM = 00 01 [FF]* 00 DigestInfo hash). */
static int rsa_verify(const struct x509_pub *k, int hash_id,
                      const uint8_t *hash, int hashlen,
                      const uint8_t *sig, int siglen)
{
    const struct digest_info *di = NULL;
    uint8_t em[512];
    int nlen = k->nlen, i, dlen;

    for (i = 0; i < (int)(sizeof(DIGESTS) / sizeof(DIGESTS[0])); i++)
        if (DIGESTS[i].hash == hash_id && DIGESTS[i].hlen == hashlen)
            di = &DIGESTS[i];
    if (di == NULL)
        return 0;                            /* нет такого хеша — отказ    */

    if (siglen != nlen || nlen < 62 || x509_rsa_public(k, sig, siglen,
                                                       em) != 0)
        return 0;
    if (em[0] != 0x00 || em[1] != 0x01)
        return 0;
    i = 2;
    while (i < nlen && em[i] == 0xFF)
        i++;
    if (i - 2 < 8 || i >= nlen || em[i] != 0x00)
        return 0;
    i++;
    dlen = 19 + hashlen;
    if (i + dlen != nlen)
        return 0;
    if (memcmp(em + i, di->di, 19) != 0 ||
        memcmp(em + i + 19, hash, (size_t)hashlen) != 0)
        return 0;
    return 1;
}

int x509_verify_sig(const struct x509_pub *key, int hash_id,
                    const uint8_t *hash, int hashlen,
                    const uint8_t *sig, int siglen)
{
    if (key->type == X509_KEY_RSA)
        return rsa_verify(key, hash_id, hash, hashlen, sig, siglen);
    if (key->type == X509_KEY_EC)
        return p256_ecdsa_verify(key->ec, hash, hashlen, sig, siglen) == 1;
    return 0;
}

/* Хеш подписываемого tbs по его алгоритму. 0 — ок, -1 — алгоритм не
 * поддерживаем (SHA-1/PSS/неизвестный). */
static int hash_tbs(int hash_id, const uint8_t *tbs, int tbslen,
                    uint8_t *out, int *outlen)
{
    switch (hash_id) {
    case X509_H_SHA256:
        sha256(tbs, tbslen, out);
        *outlen = 32;
        return 0;
    case X509_H_SHA384:
        sha384(tbs, tbslen, out);
        *outlen = 48;
        return 0;
    case X509_H_SHA512:
        sha512(tbs, tbslen, out);
        *outlen = 64;
        return 0;
    }
    return -1;
}

/* Подпись child'а проверяется ключом issuer'а. 0 — верна. */
static int cert_sig_ok(const struct x509_cert *child,
                       const struct x509_cert *issuer)
{
    uint8_t hash[64];
    int hlen;

    if (hash_tbs(child->sig_hash, child->tbs, child->tbslen,
                 hash, &hlen) != 0)
        return -1;                          /* SHA-1/PSS — не поддерживаем */
    return x509_verify_sig(&issuer->pub, child->sig_hash, hash, hlen,
                           child->sig, child->siglen) == 1 ? 0 : -1;
}

/* --- хранилище корней: потоковый разбор PEM --------------------------------
 * base64 декодируется на лету: текст блока нигде не копируется целиком,
 * из него собирается сразу DER (потолок 4 КиБ — больше бывает только у
 * экзотических корней; не влезло — блок пропускаем). */

static uint8_t PEM_CHUNK[1024];
static int pem_have, pem_pos, pem_eof;

static void pem_reset(void)
{
    pem_have = pem_pos = pem_eof = 0;
}

static int pem_getc(int fd)
{
    if (pem_pos >= pem_have) {
        int r;

        if (pem_eof)
            return -1;
        r = read(fd, PEM_CHUNK, sizeof(PEM_CHUNK));
        if (r <= 0) {
            pem_eof = 1;
            return -1;
        }
        pem_have = r;
        pem_pos = 0;
    }
    return PEM_CHUNK[pem_pos++];
}

static int b64val(int c)
{
    if (c >= 'A' && c <= 'Z')
        return c - 'A';
    if (c >= 'a' && c <= 'z')
        return c - 'a' + 26;
    if (c >= '0' && c <= '9')
        return c - '0' + 52;
    if (c == '+')
        return 62;
    if (c == '/')
        return 63;
    return -1;
}

/* Следующий PEM-блок CERTIFICATE из fd: 0 — есть (в der/derlen),
 * -1 — конец файла или больше блоков нет. */
static int pem_next_cert(int fd, uint8_t *der, int dermax, int *derlen)
{
    static const char BEGIN[] = "-----BEGIN CERTIFICATE-----";
    char line[80];
    int llen = 0, started = 0, outn = 0, acc = 0, nbits = 0, bad = 0;

    for (;;) {
        int c = pem_getc(fd);

        if (c < 0) {
            if (started)                     /* блок не закрыт — не беда   */
                break;
            return -1;                       /* файл кончился              */
        }
        if (c != '\n' && c != '\r') {
            if (llen < (int)sizeof(line) - 1)
                line[llen++] = (char)c;
            continue;
        }
        line[llen] = 0;
        /* ВАЖНО: llen НЕ сбрасываем здесь же — иначе base64-цикл ниже
         * видит длину 0 и из блока не декодируется ни байта (outn=0,
         * «незакрытый» блок → хранилище пустое). Сброс — в конце разбора
         * строки, во всех трёх ветках. Ошибка была латентной: до §13.15
         * PEM-хранилище в тестах не проходило (KAT работали с DER). */

        if (!started) {
            if (strcmp(line, BEGIN) == 0) {
                started = 1;
                outn = acc = nbits = bad = 0;
            }
            llen = 0;
            continue;                        /* комментарии и пустые — мимо */
        }
        if (strncmp(line, "-----END", 8) == 0) {
            if (!bad && outn > 0) {
                *derlen = outn;
                return 0;
            }
            started = 0;                     /* кривой блок — ищем дальше  */
            llen = 0;
            continue;
        }
        /* строка base64 внутри блока */
        {
            int i;

            for (i = 0; i < llen; i++) {
                int v = b64val(line[i]);

                if (v < 0) {
                    if (line[i] != '=' && line[i] != ' ' && line[i] != '\t')
                        bad = 1;
                    continue;
                }
                acc = (acc << 6) | v;
                nbits += 6;
                if (nbits >= 8) {
                    nbits -= 8;
                    if (outn >= dermax)
                        bad = 1;             /* DER не влез — блок мимо    */
                    else
                        der[outn++] = (uint8_t)((acc >> nbits) & 0xff);
                }
            }
            llen = 0;                        /* строка разобрана            */
        }
    }
    return -1;
}

/* --- проверка имени хоста ------------------------------------------------- */

/* dotted quad? → 4 байта. 0 — не IPv4. */
static int parse_ipv4(const char *s, uint8_t out[4])
{
    int i, part, v;
    const char *p = s;

    for (i = 0; i < 4; i++) {
        part = 0;
        v = 0;
        while (*p >= '0' && *p <= '9') {
            v = v * 10 + (*p - '0');
            p++;
            if (++part > 3 || v > 255)
                return 0;
        }
        if (part == 0 || (i < 3 && *p != '.'))
            return 0;
        out[i] = (uint8_t)v;
        if (i < 3)
            p++;
    }
    return *p == 0;
}

/* Совпадение одного SAN/CN с именем хоста. Правило простое и строгое
 * (RFC 6125 в упрощении): точное совпадение либо «*.» в ЛЕВОМ ярлыке,
 * который заменяет ровно один компонент («a.b.example.com» под
 * «*.example.com» НЕ подходит). */
static int host_match_one(const char *pat, const char *name)
{
    if (pat[0] == '*' && pat[1] == '.') {
        const char *dot = strchr(name, '.');

        if (dot == NULL || dot == name)
            return 0;                        /* компонентов меньше двух    */
        return name_eq(pat + 1, dot);        /* хвост обязан совпасть      */
    }
    return name_eq(pat, name);
}

/* Подходит ли leaf под ожидаемое имя: 0 — да. name — из URL (SNI). */
static int host_matches(const struct x509_cert *c, const char *name)
{
    uint8_t ip[4];
    int i;

    if (name == NULL || name[0] == 0)
        return -1;
    if (parse_ipv4(name, ip)) {
        for (i = 0; i < c->nip; i++)
            if (memcmp(c->ip[i], ip, 4) == 0)
                return 0;
        return -1;                            /* IP-адрес обязан быть в SAN */
    }
    /* Имена приводим к нижнему регистру — SAN'ы мы уже так записали. */
    {
        char lname[128];
        size_t n = strlen(name);
        size_t k;

        if (n >= sizeof(lname))
            return -1;
        for (k = 0; k <= n; k++) {
            char ch = name[k];

            lname[k] = (ch >= 'A' && ch <= 'Z') ? (char)(ch + 32) : ch;
        }
        if (c->nsan > 0) {                   /* SAN есть → только он       */
            for (i = 0; i < c->nsan; i++)
                if (host_match_one(c->san[i], lname))
                    return 0;
            return -1;
        }
        /* Унаследованный CN: host_match_one() возвращает 1 при СОВПАДЕНИИ,
         * а host_matches() кодирует успех нулём — не забыть инверсию, иначе
         * проверка CN вывернута наизнанку (поймано на стабе). */
        return host_match_one(c->pub.cn, lname) ? 0 : -1;
    }
}

/* --- проверка цепочки ----------------------------------------------------- */

static void seterr(char *err, int max, const char *msg, const char *arg)
{
    int n;

    if (err == NULL || max < 1)
        return;
    n = (int)strlen(msg);
    if (n > max - 1)
        n = max - 1;
    memcpy(err, msg, (size_t)n);
    err[n] = 0;
    if (arg != NULL) {                       /* «... '<arg>'»               */
        int room = max - 1 - n, a;

        if (room > 4) {
            err[n] = ':'; err[n + 1] = ' '; err[n + 2] = '\'';
            n += 3;
            a = (int)strlen(arg);
            if (a > room - 5)
                a = room - 5;
            memcpy(err + n, arg, (size_t)a);
            n += a;
            err[n++] = '\'';
            err[n] = 0;
        }
    }
}

/* Одинаковые ли открытые ключи (для «якорь с тем же ключом»). */
static int same_key(const struct x509_pub *a, const struct x509_pub *b)
{
    if (a->type != b->type)
        return 0;
    if (a->type == X509_KEY_RSA)
        return a->nlen == b->nlen && a->elen == b->elen &&
               memcmp(a->n, b->n, (size_t)a->nlen) == 0 &&
               memcmp(a->e, b->e, (size_t)a->elen) == 0;
    if (a->type == X509_KEY_EC)
        return memcmp(a->ec, b->ec, 65) == 0;
    return 0;
}

/* Ищем в хранилище якорь для target'а. Принимаем два случая:
 *   (A) сам target лежит в хранилище (тот же subject И тот же ключ) —
 *       это либо присланный сервером корень, либо пиннинг промежуточного
 *       (docs §13.15): доверяем по идентичности, подпись target'а не
 *       проверяем — у P-384-корней мы проверить её и не можем, а доверие
 *       мы уже заявили, включив сертификат в файл;
 *   (B) target подписан ключом якоря с совпадающим subject — классика.
 * 0 — доверяем, -1 — отказ (err заполнен). */
static int ca_lookup(const char *cafile, const struct x509_cert *target,
                     char *err, int errmax)
{
    uint8_t der[4096];
    struct x509_cert anchor;
    int fd, dlen, saw_issuer = 0;

    fd = open(cafile, O_RDONLY, 0);
    if (fd < 0) {
        seterr(err, errmax, "no CA store at file", cafile);
        return -1;
    }
    pem_reset();
    while (pem_next_cert(fd, der, (int)sizeof(der), &dlen) == 0) {
        if (x509_parse_cert(der, dlen, &anchor) != 0)
            continue;                        /* чужой/кривой блок — мимо   */

        if (name_eq(anchor.subject, target->subject) &&
            same_key(&anchor.pub, &target->pub)) {
            close(fd);
            return 0;                        /* (A) якорь-идентичность     */
        }
        if (name_eq(anchor.subject, target->issuer)) {
            saw_issuer++;
            if (cert_sig_ok(target, &anchor) == 0) {
                close(fd);
                return 0;                    /* (B) подписан доверенным    */
            }
        }
    }
    close(fd);
    if (saw_issuer == 0)
        seterr(err, errmax,
               "unable to get local issuer certificate", NULL);
    else
        seterr(err, errmax, "certificate signature failure", NULL);
    return -1;
}

int x509_verify_chain(const uint8_t *const *certs, const int *lens, int n,
                      const char *name, const char *cafile,
                      char *err, int errmax)
{
    static struct x509_cert chain[X509_CHAIN_MAX];
    int i, d;

    if (n < 1) {
        seterr(err, errmax, "server sent no certificate", NULL);
        return -1;
    }
    if (n > X509_CHAIN_MAX) {
        seterr(err, errmax, "certificate chain is too long", NULL);
        return -1;
    }
    for (i = 0; i < n; i++) {
        if (x509_parse_cert(certs[i], lens[i], &chain[i]) != 0) {
            seterr(err, errmax, "cannot parse server certificate", NULL);
            return -1;
        }
    }

    /* Имя хоста сверяем с leaf'ом ДО подписей: ошибка понятнее и раньше. */
    if (host_matches(&chain[0], name) != 0) {
        seterr(err, errmax,
               "certificate does not match hostname", name);
        return -1;
    }

    /* Доверие ищем СНИЗУ ВВЕРХ, проверяя каждое звено:
     *   - если очередной сертификат уже якорь в хранилище (идентичность
     *     subject+ключ) либо подписан ключом якоря — доверяем (все звенья
     *     ниже уже проверены);
     *   - иначе поднимаемся к его издателю В ПРИСЛАННОЙ цепочке, проверяя
     *     подпись, и повторяем.
     *
     * Почему не «дойти до верха и один раз спросить хранилище» (как было
     * раньше): корни наших пинов — P-384, а p256 умеет только P-256, и
     * подпись промежуточного (WE1, ecdsa-with-SHA384) корнем проверить
     * нечем. Но WE1 САМ лежит в хранилище якорем — на нём и останавливаемся,
     * не спускаясь в неподъёмный корень. Поймано на реальной цепочке
     * opencode.ai (leaf ← WE1 ← GTS Root R4). */
    d = 0;
    for (;;) {
        int next = -1;

        if (ca_lookup(cafile ? cafile : X509_CA_DEFAULT,
                      &chain[d], err, errmax) == 0)
            return 0;

        if (d >= n - 1)
            break;                            /* выше в цепочке никого нет  */
        for (i = d + 1; i < n; i++)
            if (name_eq(chain[i].subject, chain[d].issuer)) {
                next = i;
                break;
            }
        if (next < 0)
            break;                            /* издателя нет в цепочке    */
        if (!chain[next].is_ca) {
            seterr(err, errmax,
                   "issuer is not a certificate authority", NULL);
            return -1;
        }
        if (cert_sig_ok(&chain[d], &chain[next]) != 0) {
            if (chain[d].sig_hash == 0)
                seterr(err, errmax,
                       "unsupported certificate signature algorithm "
                       "(SHA-1 or PSS)", NULL);
            else
                seterr(err, errmax,
                       "certificate signature failure", NULL);
            return -1;
        }
        d = next;
    }
    /* Сюда попадаем, если якоря не нашлось ни на одном уровне; err уже
     * выставлен последним ca_lookup() (обычно «local issuer»). */
    if (err != NULL && err[0] == 0)
        seterr(err, errmax,
               "unable to get local issuer certificate", NULL);
    return -1;
}
