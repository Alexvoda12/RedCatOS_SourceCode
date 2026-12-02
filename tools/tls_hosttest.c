/* tls_hosttest.c — хостовый прогон TLS-клиента RedCatOS на x86_64 Linux.
 *
 * ЗАЧЕМ: рукопожатие — конечный автомат на сотни строк; ловить ошибки
 * внутри QEMU (без gdb и нормальных трасс) очень больно. Здесь тот же
 * libc/src/tls.c компилируется против системного libc (send/recv/close
 * берутся из glibc: наши заголовки дают совместимые сигнатуры) и гоняется
 * на настоящих сайтах:
 *
 *   build/tls_hosttest selftest       — контрольные векторы (офлайн);
 *   build/tls_hosttest <host> [port]  — настоящий handshake + HTTP GET;
 *   build/tls_hosttest s_server ...   — то же против openssl s_server
 *                                       (проверка ветки kRSA, см. docs §13.14).
 *
 * Сборка (цель tls-hosttest в Makefile):
 *   gcc -O2 -Wall -Wextra -fno-builtin -Ilibc/include tools/tls_hosttest.c \
 *       libc/src/tls.c libc/src/x509.c libc/src/p256.c libc/src/bignum.c \
 *       libc/src/sha256.c libc/src/aes.c libc/src/gcm.c -o build/tls_hosttest
 */
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <netdb.h>
#include <sys/types.h>
#include <sys/socket.h>

#include "tls.h"

static int connect_host(const char *host, int port)
{
    char portstr[16];
    struct addrinfo hints, *res = NULL;
    struct addrinfo *ai;
    int fd = -1, rc, i, v = port;

    /* порт в строку — руками: -Ilibc/include подменяет системный stdio
     * нашим, а в нём sprintf нет (и он не нужен — тесту хватает write) */
    i = (int)sizeof(portstr);
    portstr[--i] = 0;
    do {
        portstr[--i] = (char)('0' + v % 10);
        v /= 10;
    } while (v > 0 && i > 0);

    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;              /* наш гость тоже только v4  */
    hints.ai_socktype = SOCK_STREAM;
    rc = getaddrinfo(host, portstr + i, &hints, &res);
    if (rc != 0 || res == NULL) {
        printf("getaddrinfo(%s): %s\n", host, gai_strerror(rc));
        return -1;
    }
    for (ai = res; ai != NULL; ai = ai->ai_next) {
        fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (fd < 0)
            continue;
        if (connect(fd, ai->ai_addr, ai->ai_addrlen) == 0)
            break;
        close(fd);
        fd = -1;
    }
    freeaddrinfo(res);
    return fd;
}

int main(int argc, char **argv)
{
    const char *host;
    int port = 443, fd, rc, n, total = 0, reqlen;
    struct tls t;
    char req[512], buf[4096];

    if (argc >= 2 && strcmp(argv[1], "selftest") == 0)
        return tls_selftest() == 0 ? 0 : 1;
    if (argc < 2) {
        printf("usage: %s selftest | <host> [port]\n", argv[0]);
        return 2;
    }
    host = argv[1];
    if (argc >= 3) {
        int v = 0;
        const char *s = argv[2];

        while (*s >= '0' && *s <= '9')
            v = v * 10 + (*s++ - '0');
        if (v > 0)
            port = v;
    }

    fd = connect_host(host, port);
    if (fd < 0) {
        printf("connect FAILED\n");
        return 1;
    }
    rc = tls_handshake(&t, fd, host);
    if (rc != 0) {
        printf("handshake FAILED: %s\n", tls_error(&t));
        close(fd);
        return 1;
    }
    printf("handshake OK: cipher=%s\n", tls_cipher(&t));
    printf("subject=%s issuer=%s\n", tls_subject(&t), tls_issuer(&t));

    /* GET-запрос собираем руками: у нашего stdio нет snprintf (и в
     * хостовом тесте он не нужен — тот же код работает и в госте) */
    {
        const char *p1 = "GET / HTTP/1.1\r\nHost: ";
        const char *p2 = "\r\nUser-Agent: redcat-tls-hosttest\r\n"
                         "Connection: close\r\n\r\n";
        char *q = req;

        while (*p1)
            *q++ = *p1++;
        while (*host && q - req < (int)sizeof(req) - 200)
            *q++ = *host++;
        while (*p2)
            *q++ = *p2++;
        *q = 0;
        reqlen = (int)(q - req);
    }
    if (tls_write(&t, req, reqlen) < 0) {
        printf("request send FAILED: %s\n", tls_error(&t));
        close(fd);
        return 1;
    }
    while ((n = tls_read(&t, buf, (int)sizeof(buf))) > 0) {
        if (total < 400) {
            int show = n;

            if (show > 400 - total)
                show = 400 - total;
            write(1, buf, (size_t)show);     /* вместо fwrite: у нашего */
        }                                    /* stdio его нет           */
        total += n;
    }
    if (n < 0)
        printf("\nread FAILED: %s\n", tls_error(&t));
    printf("\n--- %d bytes read, exit %s\n", total, n < 0 ? "FAIL" : "OK");
    close(fd);
    return n < 0 ? 1 : 0;
}
