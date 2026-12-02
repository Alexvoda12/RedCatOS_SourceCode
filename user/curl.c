/* curl.c — миниатюрный HTTP-клиент RedCatOS (Этап 13: «выход в интернет»).
 *
 * ЗАЧЕМ СВОЙ curl. В системе есть ядро, умеющее TCP/UDP, но без
 * пользовательской программы эти возможности недостижимы — а именно так
 * устроено всё в настоящем Unix: транспорт в ядре, протоколы в user-space.
 * Поэтому здесь ровно та архитектура, что у настоящего curl:
 *
 *   URL → DNS (/etc/resolv.conf + свой резолвер) → TCP → [TLS] → HTTP/1.1
 *
 * и те же коды выхода, на которые полагаются скрипты: 6 — имя не
 * разрешилось, 7 — не удалось соединиться, 28 — таймаут, 35 — TLS
 * (как у настоящего curl: «SSL connect error»), 52 — пустой ответ,
 * 55/56 — не отправили/не получили. Смотреть удобно из шелла:
 * `curl ...; echo "rc=$?"`.
 *
 * https:// — это TLS 1.2 целиком в userland (libc/src/tls.c, docs §13.14):
 * после connect() для https мы делаем tls_handshake(), дальше весь обмен
 * идёт через tls_read/tls_write — ядро о протоколе ничего не знает.
 * С §13.15 сертификат сервера ПРОВЕРЯЕТСЯ до корня из /etc/ssl/cert.pem
 * (цепочка, подписи и имя хоста); `-k`/`--insecure` это отключает,
 * `--cacert FILE` подменяет хранилище — как у настоящего curl. Отказ
 * проверки — код 60 («SSL certificate problem»), отказ подписи
 * ServerKeyExchange — код 35 (TLS, проверяется ВСЕГДА).
 *
 * ЧТО УПРОЩЕНО (честные упрощения, а не недоделки):
 *   · сроки действия и отзыв сертификатов (CRL/OCSP) не проверяются:
 *     в системе нет ни RTC, ни time() — сверять notBefore/notAfter не с
 *     чем (подписи, цепочка и имя хоста проверяются полноценно, §13.15);
 *   · только HTTP/1.1 и `Connection: close`: соединение живёт ровно один
 *     запрос, без keep-alive и пайплайна;
 *   · буферы статические: в нашей libc нет malloc (шапка stdio.h), а
 *     размеры запроса/ответа ограничиваем сами лимитами выше;
 *   · опция -m/--max-time (Этап 16) меряет дедлайн по /proc/uptime и
 *     проверяется МЕЖДУ блоками приёма/отправки: прервать уже
 *     заблокированный recv() мы не можем (ждёт ядро: 120 с на чтение,
 *     10 с на соединение), поэтому дедлайн мягкий, «шаговый», — но
 *     именно он делает возможным автообновление при загрузке (sysupdate).
 *
 * Читать файл сверху вниз: каждый блок — ответ на отдельный вопрос
 * «почему нельзя проще?».
 */
#include "stdio.h"
#include "stdlib.h"
#include "string.h"
#include "syscall.h"
#include "net.h"
#include "tls.h"         /* TLS 1.2 для https:// (userland, docs §13.14)  */
#include "version.h"     /* REDCATOS_VERSION — для --version              */

/* --- коды выхода (совпадают с настоящим curl) ---------------------------- */
#define EXIT_OK        0
#define EXIT_PROTOCOL  1     /* не http:// и не https:// (unsupported)     */
#define EXIT_USAGE     2     /* нет URL / неизвестная опция                 */
#define EXIT_URL       3     /* URL разобрать не удалось (bad format)       */
#define EXIT_WRITE    23     /* не смогли записать тело в файл              */
#define EXIT_DNS       6     /* имя не разрешилось                         */
#define EXIT_CONNECT   7     /* соединение не установлено                  */
#define EXIT_TIMEOUT  28     /* таймаут                                    */
#define EXIT_TLS      35     /* рукопожатие/TLS не удалось                 */
#define EXIT_EMPTY    52     /* сервер закрыл соединение, ничего не прислав */
#define EXIT_SEND     55     /* не удалось отправить                       */
#define EXIT_RECV     56     /* не удалось получить                        */
#define EXIT_SSL      60     /* сертификат сервера не прошёл проверку       */

/* Лимиты — не «вкусовщина», а границы статических буферов (см. шапку). */
#define URL_MAX      512
#define HOST_MAX      64     /* имя хоста: не длиннее 63, как в RFC 1035    */
#define PATH_MAX_U   300
#define REQ_MAX     2048     /* запрос целиком                             */
#define LINE_MAX     512     /* строка заголовка                           */
#define RBUF_SIZE   4096     /* приёмный буфер соединения                  */
#define IO_BUF      1024     /* тело ответа порциями                       */
#define HDR_MAX        8     /* пользовательских заголовков (-H)            */
#define HDR_LEN      160
#define MAX_DNS        4     /* серверов из /etc/resolv.conf               */
#define MAX_REDIRECTS   5

/* --- опции командной строки ---------------------------------------------- */
static int o_verbose;                 /* -v                                  */
static int o_silent;                  /* -s: подавить сообщения об ошибках   */
static int o_head;                    /* -I: только заголовки (HEAD)         */
static int o_follow;                  /* -L: идти за редиректами             */
static int o_data_set;                /* -d был передан                      */
static int o_named_output;            /* -O: имя файла из URL                */
static int o_showerr;                 /* -S: ошибки и при -s (show-error)    */
static int o_insecure;                /* -k: пропустить проверку цепочки     */
static const char *o_output;          /* -o FILE                             */
static char g_outpath[128];           /* сюда копируется имя файла -o/-O     */
static char g_cafile[128];            /* --cacert FILE (копия argv)          */
static const char *o_cafile;          /* NULL — /etc/ssl/cert.pem по умолчанию */
static char o_method[16];             /* -X METHOD (по умолчанию GET)        */
static char o_data[512];              /* -d DATA                             */
static char o_headers[HDR_MAX][HDR_LEN];   /* -H "Name: value"               */
static int o_nheaders;
static int o_maxtime;                 /* -m SEC: дедлайн всей передачи     */

/* Сообщения об ошибках подавляются флагом -s, как у настоящего curl, а
 * -S («show-error») возвращает их: приём «тихо скачать, но услышать
 * причину падения», поэтому -sS вместе — рабочий режим скриптов. */
#define oerr(...) do { if (!o_silent || o_showerr) fprintf(2, __VA_ARGS__); } while (0)

/* --- мелкие помощники ----------------------------------------------------
 * В libc нет ни sprintf, ни strcat (см. stdio.h/string.h), поэтому
 * конструирование запроса — руками: зато без аллокаций и без формата,
 * который нельзя проверить на границах. */
static char *ap(char *dst, const char *src)      /* приписать строку       */
{
    while (*dst)
        dst++;
    while (*src)
        *dst++ = *src++;
    *dst = 0;
    return dst;
}

/* То же, но с границей: пишем не дальше end-1 и всегда оставляем NUL.
 *
 * ВАЖНЫЙ контракт: пишем ИМЕННО на dst, а НЕ в конец существующей
 * строки. Раньше тут стояла петля «спрыгнуть на первый NUL» — и она
 * стала ловушкой: вызывающий собирал HTTP-запрос в статическом буфере,
 * обнулял только первый байт, а ap_lim со ВТОРОГО же вызова видел старые
 * байты дальше по памяти, «спрыгивал» в их конец и дописывал новый
 * запрос ПОСЛЕ старого. Начало буфера оставалось прежним: сервер читал
 * «GET /redir», клиент же был уверен, что шлёт «GET /hello.txt», — и
 * редирект превращался в вечный цикл. Вызывающие передают сюда
 * указатель, возвращённый предыдущим вызовом, поэтому прыжок и не нужен.
 * Вместе с тем эта версия НЕ гарантирует, что вся строка поместилась:
 * после сборки вызывающий обязан проверить, не упёрся ли мы в end
 * (иначе получился бы тихо обрезанный HTTP-запрос, который сервер
 * прочитает как мусор). */
static char *ap_lim(char *dst, char *end, const char *src)
{
    while (*src && dst < end - 1)
        *dst++ = *src++;
    *dst = 0;
    return dst;
}

static char *apn(char *dst, unsigned long v)     /* приписать число        */
{
    char tmp[16];
    int n = 0;

    if (v == 0)
        tmp[n++] = '0';
    while (v) {
        tmp[n++] = (char)('0' + v % 10);
        v /= 10;
    }
    while (n)
        *dst++ = tmp[--n];
    *dst = 0;
    return dst;
}

/* Копирование с гарантированным NUL (в libc нет strncpy). */
static void copy_str(char *dst, const char *src, size_t max)
{
    size_t n = strlen(src);

    if (n >= max)
        n = max - 1;
    memcpy(dst, src, n);
    dst[n] = 0;
}

/* Сравнение n символов без учёта регистра; остановится и на конце строки,
 * и на разнице — читать дальше NUL мы не станем. */
static int str_ieq_n(const char *a, const char *b, int n)
{
    for (int i = 0; i < n; i++) {
        char x = a[i], y = b[i];

        if (x >= 'A' && x <= 'Z')
            x += 32;
        if (y >= 'A' && y <= 'Z')
            y += 32;
        if (x != y)
            return 0;
        if (!y)
            return 1;
    }
    return 1;
}

static int str_contains_ci(const char *hay, const char *needle)
{
    size_t nl = strlen(needle);

    for (const char *p = hay; *p; p++)
        if (str_ieq_n(p, needle, (int)nl))
            return 1;
    return 0;
}

/* Десятичное число из строки (код статуса, Content-Length): -1 — цифры
 * не нашлись. Пришлось своё: atoi в libc отсутствует. */
static long parse_uint(const char *s)
{
    long v = 0;
    int digits = 0;

    while (*s == ' ' || *s == '\t')
        s++;
    while (*s >= '0' && *s <= '9') {
        v = v * 10 + (*s - '0');
        digits++;
        if (v > 1000000000L)
            break;
        s++;
    }
    return digits ? v : -1;
}

/* Размер чанка — шестнадцатеричный (Transfer-Encoding: chunked). */
static long parse_hex(const char *s)
{
    long v = 0;
    int digits = 0;

    while (*s == ' ' || *s == '\t')
        s++;
    while (*s) {
        int d;

        if (*s >= '0' && *s <= '9')
            d = *s - '0';
        else if (*s >= 'a' && *s <= 'f')
            d = *s - 'a' + 10;
        else if (*s >= 'A' && *s <= 'F')
            d = *s - 'A' + 10;
        else if (*s == ';' || *s == ' ' || *s == '\t' || *s == '\r')
            break;                         /* трейлер чанка / пробелы      */
        else
            return -1;
        v = v * 16 + d;
        digits++;
        if (digits > 8)
            return -1;
        s++;
    }
    return digits ? v : -1;
}

/* --- URL: scheme://host[:port][/path] ------------------------------------ */
struct url {
    char scheme[8];
    char host[HOST_MAX];
    unsigned int port;         /* УЖЕ в сетевом порядке (htons)            */
    char path[PATH_MAX_U];
};

/* Порт по умолчанию зависит от схемы (RFC 7230 §6.4 / IANA service
 * names): http → 80, https → 443. 0 — схема неизвестна (ошибка URL). */
static unsigned int default_port(const char *scheme)
{
    if (strcmp(scheme, "http") == 0)
        return 80;
    if (strcmp(scheme, "https") == 0)
        return 443;
    return 0;
}

static int parse_url(const char *url, struct url *u)
{
    const char *sep = strstr(url, "://");
    const char *p, *end;
    size_t n;

    if (!sep || sep == url)
        return -1;
    n = (size_t)(sep - url);
    if (n >= sizeof(u->scheme))
        return -1;
    memcpy(u->scheme, url, n);
    u->scheme[n] = 0;
    for (n = 0; u->scheme[n]; n++)           /* схема не чувствительна     */
        if (u->scheme[n] >= 'A' && u->scheme[n] <= 'Z')
            u->scheme[n] += 32;
    if (default_port(u->scheme) == 0)        /* не http и не https         */
        return -1;

    p = sep + 3;
    end = p;                       /* имя хоста: до '/', ':' или конца     */
    while (*end && *end != '/' && *end != ':')
        end++;
    n = (size_t)(end - p);
    if (n == 0 || n >= sizeof(u->host))
        return -1;
    memcpy(u->host, p, n);
    u->host[n] = 0;

    u->port = htons(default_port(u->scheme));   /* по умолчанию — по схеме */
    if (*end == ':') {
        long port = parse_uint(end + 1);

        if (port <= 0 || port > 65535)
            return -1;
        u->port = htons((unsigned int)port);
        while (*end && *end != '/')
            end++;
    }
    if (!*end)                              /* путь обязателен, но пустой   */
        strcpy(u->path, "/");
    else if (*end == '/') {
        if (strlen(end) >= sizeof(u->path))
            return -1;
        strcpy(u->path, end);
    } else {
        return -1;
    }
    return 0;
}

/* --- DNS ------------------------------------------------------------------
 * Резолвер живёт в user-space — точно как в настоящей системе (glibc
 * делает это сама, ядро про DNS ничего не знает). Пакет собираем руками:
 *
 *   [ID:2][flags:2][qd:2][an:2][ns:2][ar:2]        -- заголовок, 12 байт
 *   [длина метки][метка]...[0][QTYPE:2][QCLASS:2]  -- вопрос
 *
 * В ответе нас интересуют записи типа A (1) класса IN (1), а имена в них
 * могут быть записаны ЭКОНОМИЕЙ через указатель 0xC0xx на начало пакета —
 * без понимания этой схемы разбор обрывается на первом же ответе (классика
 * домашних DNS-клиентов).
 */
static uint16_t rd16(const uint8_t *p)
{
    return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

/* Отдельного «32-битного чтения big-endian» здесь НЕТ намеренно: единственное
 * 32-битное поле, которое нам нужно, — адрес A-записи, а он разбирается
 * побайтно в dns_parse_a(), потому что хранится в порядке ПАМЯТИ (см. там). */

static int dns_build_query(const char *host, uint8_t *pkt, uint16_t id)
{
    size_t hlen = strlen(host);
    const char *p = host;
    int n = 12;

    if (hlen && host[hlen - 1] == '.')        /* "host." == "host"         */
        hlen--;
    if (hlen == 0 || hlen >= HOST_MAX)
        return -1;

    memset(pkt, 0, 512);
    pkt[0] = (uint8_t)(id >> 8);
    pkt[1] = (uint8_t)id;
    pkt[2] = 0x01;                            /* RD: рекурсия разрешена    */
    pkt[5] = 0x01;                            /* QDCOUNT = 1               */

    while ((size_t)(p - host) < hlen) {
        const char *dot = strchr(p, '.');
        int left = (int)(hlen - (size_t)(p - host));
        int lab = (dot && (size_t)(dot - host) < hlen) ? (int)(dot - p) : left;

        if (lab <= 0 || lab > 63 || n + 1 + lab + 5 > 512)
            return -1;
        pkt[n++] = (uint8_t)lab;
        memcpy(pkt + n, p, (size_t)lab);
        n += lab;
        if (!dot || (size_t)(dot - host) >= hlen)
            break;
        p = dot + 1;
    }
    pkt[n++] = 0;                             /* конец имени               */
    pkt[n++] = 0;
    pkt[n++] = 1;                             /* QTYPE = A                 */
    pkt[n++] = 0;
    pkt[n++] = 1;                             /* QCLASS = IN               */
    return n;
}

/* Пропустить доменное имя (с указателями экономии): *off — смещение в
 * пакете, возвращаем 0/-1. */
static int dns_skip_name(const uint8_t *pkt, int len, int *off)
{
    int guard = 0;

    while (*off < len && guard++ < 64) {
        uint8_t c = pkt[*off];

        if (c == 0) {
            (*off)++;
            return 0;
        }
        if ((c & 0xC0) == 0xC0) {             /* указатель: 2 байта и хватит */
            if (*off + 1 >= len)
                return -1;
            *off += 2;
            return 0;
        }
        if (c > 63)
            return -1;
        *off += 1 + c;
    }
    return -1;
}

static int dns_parse_a(const uint8_t *pkt, int len, uint16_t want_id,
                       uint32_t *ip)
{
    int off = 12;
    int ancount;

    if (len < 12 || rd16(pkt) != want_id)
        return -1;                            /* не наш пакет              */
    if (!(rd16(pkt + 2) & 0x8000))            /* QR = 0: это не ответ      */
        return -1;
    if (rd16(pkt + 2) & 0x000F)               /* RCODE != NoError          */
        return -1;
    ancount = rd16(pkt + 6);

    for (int q = rd16(pkt + 4); q > 0; q--) { /* пропустить вопросы        */
        if (dns_skip_name(pkt, len, &off) != 0 || off + 4 > len)
            return -1;
        off += 4;
    }
    for (int a = 0; a < ancount; a++) {
        int type, cls, rdlen;

        if (dns_skip_name(pkt, len, &off) != 0 || off + 10 > len)
            return -1;
        type = rd16(pkt + off);
        cls = rd16(pkt + off + 2);
        rdlen = rd16(pkt + off + 8);
        off += 10;
        if (off + rdlen > len)
            return -1;
        if (type == 1 && cls == 1 && rdlen == 4) {
            /* ВАЖНО: 4 байта A-записи кладём В ПОРЯДКЕ ПАМЯТИ, а не как
             * число: весь наш стек (g_ip, struct sockaddr_in.sin_addr,
             * inet_addr) хранит адрес именно так — b0 | b1<<8 | b2<<16 |
             * b3<<24, то есть в памяти лежат байты 10,0,2,2. Простое
             * «числовое» чтение big-endian дало бы 0x0A000202, и гость
             * ушёл бы по адресу 2.2.0.10 — проверялось вживую. */
            *ip = (uint32_t)pkt[off] | ((uint32_t)pkt[off + 1] << 8) |
                  ((uint32_t)pkt[off + 2] << 16) |
                  ((uint32_t)pkt[off + 3] << 24);
            return 0;
        }
        off += rdlen;
    }
    return -1;
}

/* Серверы из /etc/resolv.conf ("nameserver IP[:PORT]"). Файла может не
 * быть — тогда берём виртуальный DNS SLIRP (10.0.2.3), как делают гостевые
 * ОС «из коробки». */
static int resolv_servers(uint32_t ips[MAX_DNS], uint16_t ports[MAX_DNS])
{
    static char buf[1024];
    int n = 0, cnt = 0;
    int fd = open("\\etc\\resolv.conf", O_RDONLY, 0);

    if (fd >= 0) {
        n = read(fd, buf, sizeof(buf) - 1);
        close(fd);
    }
    if (n <= 0) {
        ips[0] = inet_addr("10.0.2.3");
        ports[0] = htons(53);
        return 1;
    }
    buf[n] = 0;

    char *p = buf;
    while (*p && cnt < MAX_DNS) {
        char *eol = strchr(p, '\n');

        if (eol)
            *eol = 0;
        while (*p == ' ' || *p == '\t')
            p++;
        if (*p && *p != '#' && str_ieq_n(p, "nameserver", 10) &&
            (p[10] == ' ' || p[10] == '\t')) {
            char *v = p + 10;
            char *colon;
            uint32_t ip;
            long port;

            while (*v == ' ' || *v == '\t')
                v++;
            colon = strchr(v, ':');
            if (colon)
                *colon = 0;
            ip = inet_addr(v);
            port = colon ? parse_uint(colon + 1) : 53;
            if (ip != INADDR_NONE && port > 0 && port <= 65535) {
                ips[cnt] = ip;
                ports[cnt] = htons((unsigned int)port);
                cnt++;
            }
            if (colon)
                *colon = ':';
        }
        if (!eol)
            break;
        p = eol + 1;
    }
    if (cnt == 0) {                           /* файл есть, но пустой      */
        ips[0] = inet_addr("10.0.2.3");
        ports[0] = htons(53);
        cnt = 1;
    }
    return cnt;
}

/* DNS поверх UDP — основной путь. Ждём ответ внутри recv(): ядро вернёт
 * -ETIMEDOUT, если сервер промолчал, и это норма, а не поломка. */
static int dns_udp(uint32_t server, uint16_t port, const char *host,
                   uint32_t *ip)
{
    static uint8_t q[512], r[512];
    static uint16_t id;
    struct sockaddr_in to;
    int fd, n, len;

    fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0)
        return -1;
    id++;

    n = dns_build_query(host, q, id);
    if (n < 0) {
        close(fd);
        return -1;
    }
    memset(&to, 0, sizeof(to));
    to.sin_family = AF_INET;
    to.sin_port = port;
    to.sin_addr = server;
    if (sendto(fd, q, (size_t)n, 0, &to, sizeof(to)) < 0) {
        close(fd);
        return -1;
    }
    len = recv(fd, r, sizeof(r), 0);
    close(fd);
    if (len < 12)
        return -1;
    return dns_parse_a(r, len, id, ip);
}

/* DNS поверх TCP: тот же пакет, но с двухбайтовым префиксом длины — так
 * работает RFC 7766. Это не роскошь, а страховка: SLIRP не умеет гнать
 * произвольный UDP наружу, а guestfwd в Makefile пробрасывает ровно TCP. */
static int dns_tcp(uint32_t server, uint16_t port, const char *host,
                   uint32_t *ip)
{
    static uint8_t msg[514], r[514];
    static uint16_t id;
    struct sockaddr_in to;
    int fd, n, len;

    fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0)
        return -1;
    id++;

    memset(&to, 0, sizeof(to));
    to.sin_family = AF_INET;
    to.sin_port = port;
    to.sin_addr = server;
    if (connect(fd, &to, sizeof(to)) != 0) {
        close(fd);
        return -1;
    }
    n = dns_build_query(host, msg + 2, id);
    if (n < 0) {
        close(fd);
        return -1;
    }
    msg[0] = (uint8_t)(n >> 8);               /* префикс длины (BE)        */
    msg[1] = (uint8_t)n;
    for (int sent = 0; sent < n + 2; ) {
        int w = send(fd, msg + sent, (size_t)(n + 2 - sent), 0);

        if (w <= 0) {
            close(fd);
            return -1;
        }
        sent += w;
    }
    for (int got = 0; got < 2; ) {            /* 2 байта длины ответа      */
        int rr = recv(fd, r + got, (size_t)(2 - got), 0);

        if (rr <= 0) {
            close(fd);
            return -1;
        }
        got += rr;
    }
    len = ((int)r[0] << 8) | r[1];
    if (len <= 0 || len > (int)sizeof(r) - 2) {
        close(fd);
        return -1;
    }
    for (int got = 0; got < len; ) {          /* сам ответ                  */
        int rr = recv(fd, r + 2 + got, (size_t)(len - got), 0);

        if (rr <= 0) {
            close(fd);
            return -1;
        }
        got += rr;
    }
    close(fd);
    return dns_parse_a(r + 2, len, id, ip);
}

/* Имя → адрес: сначала «это уже цифры?», потом UDP по всем серверам,
 * потом TCP (см. выше, почему TCP — не роскошь, а страховка). */
/* --- дедлайн -m/--max-time (Этап 16) --------------------------------------
 * Часов в user-space нет: time() не существует, а RTC система не читает.
 * Зато есть /proc/uptime — секунды с загрузки (fs/procfs.c, gen_uptime).
 * Запоминаем значение на старте и сверяемся с ним перед каждым блоком
 * приёма или отправки. Прервать заблокированный recv() дедлайн не может
 * (ждёт ядро), но между двумя блоками мы хозяева ситуации — ровно того
 * и требует sysupdate (user/sysupdate.c), передающий -m в каждый запрос.
 * Блок стоит ЗДЕСЬ, а не рядом с conn_fill: resolve() ниже — первый
 * потребитель, а в C вызов возможен только после определения. */
static int g_t0 = -1;                 /* сек /proc/uptime на старте       */

static int now_sec(void)
{
    char buf[32];
    int fd = open("\\proc\\uptime", O_RDONLY, 0);
    int n, v = 0;

    if (fd < 0)
        return -1;
    n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0)
        return -1;
    buf[n] = 0;
    for (int i = 0; buf[i] >= '0' && buf[i] <= '9'; i++)
        v = v * 10 + (buf[i] - '0');
    return v;
}

/* Выйти по дедлайну: код 28 — как у настоящего curl (см. EXIT_TIMEOUT). */
static void maxtime_check(void)
{
    int now;

    if (o_maxtime <= 0 || g_t0 < 0)
        return;                        /* опции нет или часов нет — тишина */
    now = now_sec();
    if (now >= 0 && now - g_t0 >= o_maxtime) {
        oerr("curl: (28) Operation timed out after %d seconds "
             "(--max-time)\n", o_maxtime);
        exit(EXIT_TIMEOUT);
    }
}

static int resolve(const char *host, uint32_t *ip)
{
    uint32_t ips[MAX_DNS];
    uint16_t ports[MAX_DNS];
    int n;

    if (inet_aton(host, ip))
        return 0;
    n = resolv_servers(ips, ports);
    for (int i = 0; i < n; i++) {
        maxtime_check();               /* между серверами — тоже шаг     */
        if (dns_udp(ips[i], ports[i], host, ip) == 0)
            return 0;
    }
    for (int i = 0; i < n; i++) {
        maxtime_check();
        if (dns_tcp(ips[i], ports[i], host, ip) == 0)
            return 0;
    }
    return -1;
}

/* --- чтение из соединения ------------------------------------------------
 * Один буфер на весь ответ: строки заголовков, тело, чанки — всё идёт через
 * conn_line/conn_read, поэтому «наш» хвост уже прочитанных байтов никуда не
 * теряется при переходе от заголовков к телу. */
struct conn {
    int fd;
    uint8_t buf[RBUF_SIZE];
    int len;
    int pos;
    int err;                /* -errno последней ошибки приёма              */
};

static struct conn g_conn;

/* TLS включён для текущего соединения (https://): g_conn.fd остаётся
 * TCP-сокетом, но чтение/запись идут через tls_read/tls_write — вся
 * крипта лежит в libc/src/tls.c (см. шапку curl.c). Один клиент на
 * процесс, поэтому объект один. */
static struct tls g_tls;
static int g_tls_on;

/* 1 — есть данные, 0 — EOF, -1 — ошибка (errno в c->err). */
static int conn_fill(struct conn *c)
{
    int n;

    maxtime_check();
    if (c->pos < c->len)
        return 1;
    if (g_tls_on) {
        n = tls_read(&g_tls, c->buf, (int)sizeof(c->buf));
        if (n < 0) {
            c->err = EIO;                  /* errno у TLS не определён      */
            oerr("curl: (35) SSL read error: %s\n", tls_error(&g_tls));
            return -1;
        }
    } else {
        n = recv(c->fd, c->buf, sizeof(c->buf), 0);
        if (n < 0) {
            c->err = -n;
            return -1;
        }
    }
    if (n == 0)
        return 0;
    c->len = n;
    c->pos = 0;
    return 1;
}

/* Один байт или -1 (EOF/ошибка). */
static int conn_getc(struct conn *c)
{
    if (conn_fill(c) <= 0)
        return -1;
    return c->buf[c->pos++];
}

/* Строка до '\n' (без '\r'): длина или -1, если сразу EOF. */
static int conn_line(struct conn *c, char *out, int max)
{
    int n = 0;
    int ch = -1;

    while ((ch = conn_getc(c)) >= 0) {
        if (ch == '\n')
            break;
        if (ch == '\r')
            continue;
        if (n < max - 1)
            out[n++] = (char)ch;
    }
    out[n] = 0;
    return (ch < 0 && n == 0) ? -1 : n;
}

/* Ровно want байт (или меньше на EOF): прочитанное, либо -1 — ошибка. */
static int conn_read(struct conn *c, void *dst, int want)
{
    uint8_t *d = dst;
    int got = 0;

    while (got < want) {
        int avail = c->len - c->pos;
        int take;

        if (avail <= 0) {
            int rc = conn_fill(c);

            if (rc < 0)
                return -1;
            if (rc == 0)
                break;
            avail = c->len - c->pos;
        }
        take = want - got < avail ? want - got : avail;
        memcpy(d + got, c->buf + c->pos, (size_t)take);
        c->pos += take;
        got += take;
    }
    return got;
}

/* Послать/записать всё до конца: send/write могут взять не всё — это не
 * ошибка, а обычное поведение (поэтому цикл, а не одна проверка).
 * При включённом TLS запись уходит в tls_write (шифрование в libc). */
static int send_all(int fd, const void *src, int len)
{
    const uint8_t *p = src;
    int sent = 0;

    while (sent < len) {
        int w;

        maxtime_check();
        if (g_tls_on) {
            w = tls_write(&g_tls, p + sent, len - sent);
            if (w < 0) {
                oerr("curl: (35) SSL write error: %s\n",
                     tls_error(&g_tls));
                return EIO;
            }
        } else {
            w = send(fd, p + sent, (size_t)(len - sent), 0);
            if (w < 0)
                return -w;
        }
        if (w == 0)
            return -1;
        sent += w;
    }
    return 0;
}

static int write_all(int fd, const void *src, int len)
{
    const uint8_t *p = src;
    int sent = 0;

    while (sent < len) {
        int w = write(fd, p + sent, (size_t)(len - sent));

        if (w < 0)
            return -w;
        if (w == 0)
            return -1;
        sent += w;
    }
    return 0;
}

/* --- HTTP ---------------------------------------------------------------- */

/* Разобрать заголовок: имя совпало (без учёта регистра) — вернуть
 * указатель на значение, иначе NULL. */
static const char *hdr_value(const char *line, const char *name)
{
    const char *p = line;
    const char *n = name;

    while (*n) {
        char x = *p++, y = *n++;

        if (x >= 'A' && x <= 'Z')
            x += 32;
        if (y >= 'A' && y <= 'Z')
            y += 32;
        if (x != y)
            return NULL;
    }
    if (*p != ':')
        return NULL;
    p++;
    while (*p == ' ' || *p == '\t')
        p++;
    return p;
}

struct resp {
    int status;
    int chunked;
    long content_length;        /* -1 = заголовка нет                     */
    int has_location;
    char location[URL_MAX];
};

/* Собрать запрос, отправить, прочитать статус и заголовки.
 * 0 — ок, >0 — код выхода curl (сообщение уже напечатано). */
static int http_exchange(const struct url *u, const char *method,
                         struct resp *r)
{
    static char req[REQ_MAX];
    static char line[LINE_MAX];
    char *q;                          /* «конец строки» — задаётся ниже  */
    char *body;

    r->status = 0;
    r->chunked = 0;
    r->content_length = -1;
    r->has_location = 0;
    r->location[0] = 0;

    /* --- запрос ----------------------------------------------------------
     * Все приписывания — через ap_lim(): буфер статический, а список
     * пользовательских -H теоретически в сумме туда не влезает. Контроль
     * «а не упёрлись ли» — одна проверка после сборки. */
    {
        char *end = req + REQ_MAX;

        /* req — статический (не расти стек на i386), но ap_lim пишет
         * с самого начала буфера, так что хвост прошлого запроса просто
         * не попадёт в send: мы отправляем ровно (q - req) байт. */
        q = req;

        q = ap_lim(q, end, method);
        if (q < end - 1)
            *q++ = ' ';
        q = ap_lim(q, end, u->path);
        q = ap_lim(q, end, " HTTP/1.1\r\nHost: ");
        q = ap_lim(q, end, u->host);
        if (ntohs(u->port) != default_port(u->scheme)) {  /* нестандартный */
            if (q < end - 1)
                *q++ = ':';
            /* apn пишет цифры и возвращает УКАЗАТЕЛЬ НА NUL — то есть
             * готовый «новый конец строки», ровно что нам нужно. */
            q = apn(q, (unsigned long)ntohs(u->port));
        }
        q = ap_lim(q, end, "\r\nUser-Agent: curl/");
        q = ap_lim(q, end, REDCATOS_VERSION);
        q = ap_lim(q, end,
                   " (RedCatOS; i386)\r\nAccept: */*\r\n"
                   "Connection: close\r\n");

        for (int i = 0; i < o_nheaders; i++) {  /* пользовательские -H      */
            q = ap_lim(q, end, o_headers[i]);
            q = ap_lim(q, end, "\r\n");
        }
        if (o_data_set && strcmp(o_method, "GET") != 0) {
            char num[16];

            apn(num, (unsigned long)strlen(o_data));   /* число → строку    */
            q = ap_lim(q, end, "Content-Length: ");
            q = ap_lim(q, end, num);
            q = ap_lim(q, end, "\r\n\r\n");
            q = ap_lim(q, end, o_data);
        } else {
            q = ap_lim(q, end, "\r\n");
        }
        if (q >= end - 1) {                     /* не влезло — так не шлём  */
            oerr("curl: request is too large (max %d bytes)\n", REQ_MAX);
            return EXIT_USAGE;
        }
    }

    /* --- отладочный вывод (-v): то, что реально ушло, построчно ---------- */
    if (o_verbose) {
        char *eol = strstr(req, "\r\n");
        int len = eol ? (int)(eol - req) : (int)strlen(req);

        if (len >= LINE_MAX)
            len = LINE_MAX - 1;
        memcpy(line, req, (size_t)len);
        line[len] = 0;
        fprintf(2, "> %s\n", line);          /* метод + путь + версия       */
    }

    /* Ниже — только заголовки: строка запроса уже напечатана, иначе она
     * появилась бы в логе дважды. Пустую строку-раздел не копируем:
     * её роль сыграет единственный ">" в конце. */
    if (o_verbose) {
        char *sep = strstr(req, "\r\n");

        body = strstr(req, "\r\n\r\n");
        if (body)
            body += 4;
        else
            body = req;
        for (char *p = sep ? sep + 2 : body; p < body; ) {
            char *nl = strstr(p, "\r\n");
            int len = nl ? (int)(nl - p) : (int)(body - p);

            if (len > 0) {
                if (len >= LINE_MAX)
                    len = LINE_MAX - 1;
                memcpy(line, p, (size_t)len);
                line[len] = 0;
                fprintf(2, "> %s\n", line);
            }
            if (!nl)
                break;
            p = nl + 2;
        }
        fprintf(2, ">\n");
    }

    if (send_all(g_conn.fd, req, (int)(q - req)) != 0) {
        oerr("curl: (55) Failed sending data to the server\n");
        return EXIT_SEND;
    }

    /* --- статусная строка: "HTTP/1.1 200 OK" ----------------------------- */
    if (conn_line(&g_conn, line, sizeof(line)) < 0 ||
        strncmp(line, "HTTP/", 5) != 0) {
        oerr("curl: (52) Empty reply from server\n");
        return EXIT_EMPTY;
    }
    if (o_verbose)
        fprintf(2, "< %s\n", line);
    {
        const char *sp = strchr(line, ' ');

        r->status = sp ? (int)parse_uint(sp + 1) : 0;
    }
    if (r->status < 100 || r->status > 599) {
        oerr("curl: (52) Empty reply from server\n");
        return EXIT_EMPTY;
    }

    /* --- заголовки до пустой строки ------------------------------------- */
    while (conn_line(&g_conn, line, sizeof(line)) > 0) {
        const char *v;

        if (o_verbose)
            fprintf(2, "< %s\n", line);
        if ((v = hdr_value(line, "content-length")) != NULL)
            r->content_length = parse_uint(v);
        else if ((v = hdr_value(line, "transfer-encoding")) != NULL)
            r->chunked = str_contains_ci(v, "chunked");
        else if ((v = hdr_value(line, "location")) != NULL &&
                 !r->has_location) {
            copy_str(r->location, v, sizeof(r->location));
            r->has_location = 1;
        }
    }
    if (g_conn.err) {
        oerr("curl: (56) Failure when receiving data from the server\n");
        return EXIT_RECV;
    }
    return 0;
}

/* Тело ответа: по Content-Length / чанками / до EOF — три способа, которые
 * различает настоящий HTTP. У HEAD тела нет вовсе. */
static int http_body(int outfd, const struct resp *r, int head)
{
    static uint8_t io[IO_BUF];

    if (head)
        return 0;

    if (r->chunked) {
        static char line[LINE_MAX];

        for (;;) {
            long sz;
            int got;

            if (conn_line(&g_conn, line, sizeof(line)) < 0)
                break;
            if (line[0] == 0)
                continue;
            sz = parse_hex(line);
            if (sz < 0) {
                oerr("curl: (56) Failure when receiving data from the server\n");
                return EXIT_RECV;
            }
            if (sz == 0) {                      /* нулевой чанк = конец     */
                while (conn_line(&g_conn, line, sizeof(line)) > 0)
                    ;                           /* дочитать трейлеры        */
                break;
            }
            while (sz > 0) {
                int want = sz > IO_BUF ? IO_BUF : (int)sz;

                got = conn_read(&g_conn, io, want);
                if (got <= 0) {
                    oerr("curl: (56) Failure when receiving data from the server\n");
                    return EXIT_RECV;
                }
                if (write_all(outfd, io, got) != 0) {
                    oerr("curl: (23) Failed writing body\n");
                    return EXIT_WRITE;
                }
                sz -= got;
            }
            conn_line(&g_conn, line, 2);        /* CRLF после чанка         */
        }
        return 0;
    }

    if (r->content_length >= 0) {
        long left = r->content_length;

        while (left > 0) {
            int want = left > IO_BUF ? IO_BUF : (int)left;
            int got = conn_read(&g_conn, io, want);

            if (got <= 0) {
                oerr("curl: (56) Failure when receiving data from the server\n");
                return EXIT_RECV;
            }
            if (write_all(outfd, io, got) != 0) {
                oerr("curl: (23) Failed writing body\n");
                return EXIT_WRITE;
            }
            left -= got;
        }
        return 0;
    }

    /* Ни длины, ни чанков — читаем до FIN (Connection: close в помощь). */
    for (;;) {
        int rc = conn_fill(&g_conn);

        if (rc < 0) {
            oerr("curl: (56) Failure when receiving data from the server\n");
            return EXIT_RECV;
        }
        if (rc == 0)
            break;
        if (write_all(outfd, g_conn.buf + g_conn.pos,
                      g_conn.len - g_conn.pos) != 0) {
            oerr("curl: (23) Failed writing body\n");
            return EXIT_WRITE;
        }
        g_conn.pos = g_conn.len;
    }
    return 0;
}

/* --- справка -------------------------------------------------------------- */
static void usage(int fd)
{
    fprintf(fd, "Usage: curl [options...] <url>\n");
    fprintf(fd, "\nMinimal HTTP(S) client for RedCatOS (http:// and https://).\n\n");
    fprintf(fd, "Options:\n");
    fprintf(fd, "  -o FILE, --output FILE\n");
    fprintf(fd, "               write output to FILE (/dev/null discards it)\n");
    fprintf(fd, "  -O, --remote-name  write output to a file named after the URL\n");
    fprintf(fd, "  -I, --head   HEAD request: headers only\n");
    fprintf(fd, "  -X, --request METHOD   request method (GET, POST, ...)\n");
    fprintf(fd, "  -d, --data DATA        request body (implies POST without -X)\n");
    fprintf(fd, "  -H, --header \"N: V\"    add a request header (repeatable)\n");
    fprintf(fd, "  -L, --location  follow redirects (up to %d)\n",
            MAX_REDIRECTS);
    fprintf(fd, "  -k, --insecure do not verify the server certificate\n");
    fprintf(fd, "               chain (TLS still checks the ServerKeyExchange)\n");
    fprintf(fd, "  --cacert FILE  use FILE as the CA certificate bundle\n");
    fprintf(fd, "               (default: %s)\n", X509_CA_DEFAULT);
    fprintf(fd, "  -m, --max-time SEC  maximum time allowed for the whole\n");
    fprintf(fd, "               transfer (deadline checked between blocks)\n");
    fprintf(fd, "  -v, --verbose  print request/response headers\n");
    fprintf(fd, "  -s, --silent   no error messages\n");
    fprintf(fd, "  -S, --show-error   print errors even with -s\n");
    fprintf(fd, "  --selftest   run TLS crypto self-tests (no network)\n");
    fprintf(fd, "  --help       this text\n");
    fprintf(fd, "  --version    version information\n");
}

static void version_info(void)
{
    printf("curl %s (RedCatOS) i386-pc-redcatos\n", REDCATOS_VERSION);
    printf("Protocols: http https http-redir\n");
    printf("Features: IPv4 HTTP1.1 chunked no-keepalive SSL TLSv1.2 "
           "ca-native\n");
}

/* Имя файла для -O: последний компонент пути (пустой → index.html). */
static void name_from_url(const struct url *u, char *out, int max)
{
    const char *slash = strrchr(u->path, '/');

    copy_str(out, (slash && slash[1]) ? slash + 1 : "index.html",
             (size_t)max);
}

/* Собрать новый URL из Location (см. RFC 7231 §6.4): абсолютный — как есть,
 * путь от корня — к тому же хосту, прочая относительность — к каталогу
 * текущего пути. Абсолютный Location бывает и http://, и https://, и чужой
 * схемой — распознаём ЛЮБУЮ схему: чужую отвергнет main() кодом (1)
 * «Protocol not supported», а раньше такой Location вырастал в относительный
 * путь («http://host/https://...») и умирал кодом (3). */
static int location_to_url(const struct url *base, const char *loc,
                           char *out, int max)
{
    struct url tmp;
    size_t need;
    char *w = out;
    const char *abs = strstr(loc, "://");

    if (abs != NULL && abs != loc) {
        /* Схема — всё до "://": только alnum/+/-/ (RFC 3986 §3.1). */
        const char *s;
        int ok = 1;

        for (s = loc; s < abs; s++) {
            char c = *s;

            if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                  (c >= '0' && c <= '9') || c == '+' || c == '-' ||
                  c == '.'))
                ok = 0;
        }
        if (ok) {
            copy_str(out, loc, (size_t)max);
            return parse_url(out, &tmp) == 0 ? 0 : -1;
        }
    }

    /* Сброс обязателен: out — статический буфер, а ap() дописывает в
     * КОНЕЦ строки. Без этой строчки второй редирект получал бы
     * «http://host/a.txt» + «http://host/b.txt» — URL рос бы в длину
     * на каждом витке, а запрос тем не менее уходил на старый путь
     * (путь берётся из u, а не из этого буфера) — зацикливание. */
    *out = 0;

    /* Длину считаем ЗАРАНЕЕ: ap_lim() обрезал бы молча, а неполный URL
     * превратился бы в 404 на следующей итерации вместо явной ошибки здесь.
     * В худшем случае (хост 63 + путь 300 + Location 511) не влезаем —
     * и честно отказываем. */
    need = strlen(base->scheme) + 3 + strlen(base->host) + 6 +
           strlen(base->path) + 2 + strlen(loc) + 1;
    if (need >= (size_t)max)
        return -1;

    w = ap(w, base->scheme);
    w = ap(w, "://");
    w = ap(w, base->host);
    if (ntohs(base->port) != default_port(base->scheme)) {
        *w++ = ':';
        w = apn(w, (unsigned long)ntohs(base->port));
    }
    if (loc[0] == '/') {
        w = ap(w, loc);
    } else {
        const char *slash = strrchr(base->path, '/');
        char dir[PATH_MAX_U];
        size_t dlen = slash ? (size_t)(slash - base->path) : 0;

        if (dlen >= sizeof(dir))
            dlen = sizeof(dir) - 1;
        memcpy(dir, base->path, dlen);
        dir[dlen] = 0;
        w = ap(w, dir);
        w = ap(w, "/");
        w = ap(w, loc);
    }
    return 0;
}

/* --- main ---------------------------------------------------------------- */
int main(int argc, char **argv)
{
    struct url u;
    struct resp r;
    const char *url = NULL;
    int outfd = 1;
    int hop, rc = 0;

    strcpy(o_method, "GET");

    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        const char **slot = NULL;
        size_t slotmax = 0;

        if (strcmp(a, "--help") == 0 || strcmp(a, "-h") == 0) {
            usage(1);
            return EXIT_OK;
        }
        if (strcmp(a, "--version") == 0) {
            version_info();
            return EXIT_OK;
        }
        if (strcmp(a, "--selftest") == 0) {
            /* Проверка крипты по контрольным векторам (KAT): сеть не
             * нужна, поэтому доступна и «внутри» ОС, и из скриптов. */
            return tls_selftest() == 0 ? EXIT_OK : 1;
        }
        if (strcmp(a, "-v") == 0 || strcmp(a, "--verbose") == 0) {
            o_verbose = 1; continue;
        }
        if (strcmp(a, "-s") == 0 || strcmp(a, "--silent") == 0) {
            o_silent = 1; continue;
        }
        if (strcmp(a, "-S") == 0 || strcmp(a, "--show-error") == 0) {
            o_showerr = 1; continue;
        }
        if (strcmp(a, "-I") == 0 || strcmp(a, "--head") == 0) {
            o_head = 1; continue;
        }
        if (strcmp(a, "-L") == 0 || strcmp(a, "--location") == 0) {
            o_follow = 1; continue;
        }
        if (strcmp(a, "-O") == 0 || strcmp(a, "--remote-name") == 0) {
            o_named_output = 1; continue;
        }
        if (strcmp(a, "-k") == 0 || strcmp(a, "--insecure") == 0) {
            /* -k разрешает сайт с любым сертификатом: цепочка и имя хоста
             * не проверяются (как у настоящего curl). Проверка подписи
             * ServerKeyExchange остаётся ВСЕГДА: без неё подменить
             * эфемерный ключ ничего не стоит, и TLS теряет смысл. */
            o_insecure = 1; continue;
        }
        if (strcmp(a, "--cacert") == 0) {
            /* Своя пачка корней вместо /etc/ssl/cert.pem. Имя копируем в
             * статический буфер: argv[i] живёт, но так спокойнее (тот же
             * приём, что у -o). */
            if (++i >= argc) {
                oerr("curl: option %s needs an argument\n", a);
                return EXIT_USAGE;
            }
            if (strlen(argv[i]) >= sizeof(g_cafile)) {
                oerr("curl: CA file name is too long\n");
                return EXIT_USAGE;
            }
            copy_str(g_cafile, argv[i], sizeof(g_cafile));
            o_cafile = g_cafile;
            continue;
        }
        if (strcmp(a, "-m") == 0 || strcmp(a, "--max-time") == 0) {
            /* Дедлайн всей передачи в секундах (Этап 16): считаем по
             * /proc/uptime, см. maxtime_check. Ноль — бессмысленно,
             * отрицательное — опечатка: обе страны отказ. */
            long v;

            if (++i >= argc) {
                oerr("curl: option %s needs an argument\n", a);
                return EXIT_USAGE;
            }
            v = parse_uint(argv[i]);
            if (v <= 0) {
                oerr("curl: invalid --max-time value\n");
                return EXIT_USAGE;
            }
            o_maxtime = (int)v;
            continue;
        }

        /* Значения опций: разбор одинаков для коротких и длинных имён,
         * поэтому дальше «слот» указывает просто на приёмник. */
        int is_hdr = (strcmp(a, "-H") == 0 || strcmp(a, "--header") == 0);

        if (strcmp(a, "-d") == 0 || strcmp(a, "--data") == 0) {
            slot = (const char **)&o_data;
            slotmax = sizeof(o_data);
        } else if (strcmp(a, "-X") == 0 || strcmp(a, "--request") == 0) {
            slot = (const char **)&o_method;
            slotmax = sizeof(o_method);
        } else if (strcmp(a, "-o") == 0 || strcmp(a, "--output") == 0) {
            slot = &o_output;
            slotmax = sizeof(g_outpath);
        }

        if (slot || is_hdr) {
            if (++i >= argc) {
                oerr("curl: option %s needs an argument\n", a);
                return EXIT_USAGE;
            }
            if (is_hdr) {
                if (o_nheaders >= HDR_MAX) {
                    oerr("curl: too many -H headers (max %d)\n", HDR_MAX);
                    return EXIT_USAGE;
                }
                copy_str(o_headers[o_nheaders++], argv[i], HDR_LEN);
            } else if (slot == (const char **)&o_output) {
                /* Имя файла копируем в статический буфер: argv живёт до
                 * выхода из main, а переменная-указатель — глобальная, и
                 * хранить там адрес чужого стека нельзя. */
                if (strlen(argv[i]) >= sizeof(g_outpath)) {
                    oerr("curl: output file name is too long\n");
                    return EXIT_USAGE;
                }
                copy_str(g_outpath, argv[i], sizeof(g_outpath));
                o_output = g_outpath;
            } else {
                copy_str((char *)slot, argv[i], slotmax);
                if (slot == (const char **)&o_data) {
                    o_data_set = 1;
                    if (strcmp(o_method, "GET") == 0)
                        strcpy(o_method, "POST");
                }
            }
            continue;
        }

        if (a[0] == '-' && a[1] != 0) {
            oerr("curl: unknown option: %s\n", a);
            usage(2);
            return EXIT_USAGE;
        }
        if (url) {
            oerr("curl: got more than one URL\n");
            return EXIT_USAGE;
        }
        url = a;
    }

    if (!url) {
        oerr("curl: try 'curl --help' for more information\n");
        return EXIT_USAGE;
    }
    /* Отсчёт дедлайна -m начинается здесь — от старта работы с URL,
     * а не от загрузки системы (иначе долгая загрузка съедала бы
     * таймаут мгновенно). */
    if (o_maxtime > 0)
        g_t0 = now_sec();

    /* -O: имя файла берём из URL (ошибки разбора — уже код 3). */
    if (o_named_output && !o_output) {
        if (parse_url(url, &u) != 0) {
            oerr("curl: (3) URL using bad/illegal format or missing URL\n");
            return EXIT_URL;
        }
        name_from_url(&u, g_outpath, sizeof(g_outpath));
        o_output = g_outpath;
    }
    if (o_output) {
        outfd = open(o_output, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (outfd < 0) {
            oerr("curl: (23) Failed writing output to %s\n", o_output);
            return EXIT_WRITE;
        }
    }

    /* Главный цикл: одна итерация = одно соединение. Редирект поднимает
     * нас наверх с новым URL — ровно как -L у настоящего curl. */
    for (hop = 0; hop <= MAX_REDIRECTS; hop++) {
        struct sockaddr_in to;
        /* -I — это HEAD, даже если никто не передавал -X: опция и есть
         * просьба «только заголовки», и настоящий curl шлёт именно HEAD. */
        const char *method = o_head ? "HEAD" : o_method;
        uint32_t ip;
        int fd, x;

        if (parse_url(url, &u) != 0) {
            oerr("curl: (3) URL using bad/illegal format or missing URL\n");
            rc = EXIT_URL;
            break;
        }
        if (strcmp(u.scheme, "http") != 0 &&
            strcmp(u.scheme, "https") != 0) {
            oerr("curl: (1) Protocol \"%s\" not supported or disabled in "
                 "libcurl\n", u.scheme);
            rc = EXIT_PROTOCOL;
            break;
        }
        if (resolve(u.host, &ip) != 0) {
            oerr("curl: (6) Could not resolve host: %s\n", u.host);
            rc = EXIT_DNS;
            break;
        }

        fd = socket(AF_INET, SOCK_STREAM, 0);
        if (fd < 0) {
            oerr("curl: (7) Failed to connect to %s port %u: %s\n",
                 u.host, ntohs(u.port), strerror(-fd));
            rc = EXIT_CONNECT;
            break;
        }
        memset(&to, 0, sizeof(to));
        to.sin_family = AF_INET;
        to.sin_port = u.port;
        to.sin_addr = ip;
        maxtime_check();               /* DNS мог съесть весь дедлайн    */
        x = connect(fd, &to, sizeof(to));
        if (x != 0) {
            /* Таймаут отдельно от прочих отказов — у настоящего curl
             * это разные коды (28 против 7). */
            oerr("curl: (%d) Failed to connect to %s port %u: %s\n",
                 (-x == ETIMEDOUT) ? EXIT_TIMEOUT : EXIT_CONNECT,
                 u.host, ntohs(u.port),
                 strerror(-x == ETIMEDOUT ? ETIMEDOUT : -x));
            rc = (-x == ETIMEDOUT) ? EXIT_TIMEOUT : EXIT_CONNECT;
            close(fd);
            break;
        }

        g_conn.fd = fd;
        g_conn.len = 0;
        g_conn.pos = 0;
        g_conn.err = 0;
        g_tls_on = 0;                   /* новый виток — чистое состояние  */

        if (o_verbose) {
            char ipstr[20];

            inet_ntoa(ip, ipstr);
            fprintf(2, "* Connected to %s (%s) port %u\n",
                    u.host, ipstr, ntohs(u.port));
        }

        /* https: TCP установлен — теперь TLS (docs §13.14). Ошибка
         * рукопожатия = код 35 у настоящего curl, текст — свой. */
        if (strcmp(u.scheme, "https") == 0) {
            /* Флаги проверки — ДО рукопожатия: tls_handshake делает
             * memset начального состояния, а эти два поля сохраняет
             * (tls_set_* — см. tls.h). */
            tls_set_insecure(&g_tls, o_insecure);
            tls_set_cafile(&g_tls, o_cafile);

            maxtime_check();           /* рукопожатие — тоже «шаг»        */
            x = tls_handshake(&g_tls, fd, u.host);
            if (x != 0) {
                oerr("curl: (35) SSL connect error: %s\n",
                     tls_error(&g_tls));
                close(fd);
                rc = EXIT_TLS;
                break;
            }
            g_tls_on = 1;
            if (o_verbose)
                fprintf(2, "* SSL connection using TLSv1.2 / %s\n",
                        tls_cipher(&g_tls));

            /* Проверка сертификата (§13.15). TLS-слой выставляет
             * verify_failed, но рукопожатие не рвёт (как OpenSSL): решение
             * за приложением. Отказ здесь — код 60 у настоящего curl, и
             * ровно тот же принцип: ни байта запроса серверу не уходит. */
            if (!o_insecure && g_tls.verify_failed) {
                oerr("curl: (%d) SSL certificate problem: %s\n",
                     EXIT_SSL, (g_tls.verify_err[0] ? g_tls.verify_err
                                                    : "certificate verify failed"));
                close(fd);
                g_tls_on = 0;
                rc = EXIT_SSL;
                break;
            }
            if (o_verbose)
                fprintf(2, "* %s\n", tls_verify_msg(&g_tls));
        }

        x = http_exchange(&u, method, &r);
        if (x != 0) {
            close(fd);
            g_tls_on = 0;
            rc = x;
            break;
        }

        /* Редирект: 3xx + Location + -L → новое соединение, новый URL.
         * 303 See Other (и POST-редиректы по обычию браузеров) → GET. */
        if (o_follow && r.status >= 300 && r.status < 400 &&
            r.has_location && hop < MAX_REDIRECTS) {
            static char next[URL_MAX];

            if (location_to_url(&u, r.location, next, sizeof(next)) != 0) {
                oerr("curl: (3) Location is not a valid URL: %s\n",
                     r.location);
                close(fd);
                g_tls_on = 0;
                rc = EXIT_URL;
                break;
            }
            if (o_verbose)
                fprintf(2, "* Issue another request to this URL: '%s'\n",
                        next);
            if (r.status == 303 ||
                (r.status != 307 && r.status != 308)) {
                strcpy(o_method, "GET");
                o_data_set = 0;
            }
            close(fd);
            g_tls_on = 0;               /* следующий виток — новое соединение */
            url = next;
            continue;
        }

        if (r.status >= 300 && r.status < 400 && !o_follow && o_verbose)
            fprintf(2, "* Found redirect: add -L to follow it\n");

        rc = http_body(outfd, &r, o_head);
        close(fd);
        g_tls_on = 0;
        break;
    }

    if (outfd != 1)
        close(outfd);
    return rc;
}
