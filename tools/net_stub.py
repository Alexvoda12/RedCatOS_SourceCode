#!/usr/bin/env python3
"""net_stub.py — «внешний интернет» для тестов net-test и https-test (Этап 13).

Гость RedCatOS умеет ARP/IP/TCP/UDP, но проверять это на настоящем
интернете нельзя: нужен адрес, который существует всегда и отвечает
предсказуемо. Поэтому здесь три служебных демона на хосте:

  HTTP (по умолчанию 127.0.0.1:8081) — отвечает ровно тем, что нужно
      проверить в curl:
        /hello.txt  200 + Content-Length (тело известно заранее)
        /redir      302 + Location: /hello.txt (проверка -L)
        /chunked    200 + Transfer-Encoding: chunked (проверка чанков)
        /post       200 + эхо тела (проверка -d и Content-Length)
        всё прочее  404
  HTTPS (по умолчанию 127.0.0.1:8443) — ТОТ ЖЕ набор ответов, но под
      TLS 1.2 с самоподписанным сертификатом stub_cert.pem. Отдельный
      демон и отдельный порт — не из роскоши: HTTPS живёт на общем
      канале guestfwd по своим правилам (см. раздел про MemoryBIO ниже),
      и путать его с HTTP нельзя.
  DNS  (по умолчанию 127.0.0.1:5353) — отвечает на A-запросы:
        *.test      → 10.0.2.2 (адрес шлюза SLIRP = сам гость-стаб)
        остальные   → NXDOMAIN (rcode 3), чтобы проверялся путь ошибки

Клиент в госте настроен на эти адреса через /etc/resolv.conf и
guestfwd-пробросы в Makefile (см. QEMU_NETDEV_TEST и QEMU_NETDEV_HTTPS).

Почему DNS здесь свой, а не системный resolv: тест обязан работать одинаково
на любой машине (в офисе, в самолёте, без сети). А для HTTPS своя
инфраструктура тем более обязательна: ключ от «настоящего» сертификата у
нас нет, и проверять чужую цепочку в тесте бессмысленно — проверяется
другое: что гостевой TLS доходит до рукопожатия, что подпись ServerKeyExchange
сходится с публичным ключом из сертификата, и что HTTP поверх этого
шифротекста читается обратно.

СЕРТИФИКАТ И КЛЮЧ. stub_cert.pem / stub_key.pem лежат здесь же и заком-
мичены сознательно: это одноразовый самоподписанный RSA-2048 под CN=demo.test
(сан — demo.test, www.demo.test, IP 10.0.2.2), который нужен ровно для того,
чтобы путь «сертификат → извлечение n,e → проверка подписи» прогонялся в
тесте каждый раз. Это НЕ секрет и НЕ ключ от чего-то настоящего. Перегенерировать:
    openssl req -x509 -newkey rsa:2048 -nodes -days 3650 \\
        -keyout tools/stub_key.pem -out tools/stub_cert.pem \\
        -subj "/C=RU/O=RedCatOS test/CN=demo.test" \\
        -addext "subjectAltName=DNS:demo.test,DNS:www.demo.test,IP:10.0.2.2"

Запуск:
    python3 tools/net_stub.py --log build/net-stub.log --timeout 180

Скрипт выходит САМ через --timeout секунд: Makefile дополнительно убивает
его по PID, но аварийный выход нужен, чтобы порты не заняли чужую сессию.
"""
import argparse
import os
import socket
import ssl
import struct
import sys
import threading
import time

# Куда указывает demo.test: адрес шлюза SLIRP, где поднят guestfwd-проброс
# на этот же стаб. Гость ходит в demo.test:8080 (гостевой порт 8080), а
# проброс на хосте ведёт на порт 8081: 8080 на хосте может быть занят
# чужим сервисом (такое случалось). Менять можно только вместе с Makefile
# (оба места: guestfwd и --http).
GUEST_STAB_IP = "10.0.2.2"
RESOLVED_NAMES = {"demo.test", "www.demo.test", "files.test"}


def log(msg, args):
    line = "%8.3f %s" % (time.time() - args.t0, msg)
    if args.log:
        with open(args.log, "a", encoding="utf-8") as f:
            f.write(line + "\n")
    print(line, flush=True)


# --------------------------------------------------------------------------
# HTTP
# --------------------------------------------------------------------------

HELLO_BODY = (
    b"Hello from RedCatOS SFS!\n"
    b"This file lives in a filesystem written from scratch:\n"
    b"mkfs.py packed this directory into build/sfs.img, mkimage.py\n"
    b"put it at LBA 2048, and the kernel reads it back via vfs_read.\n"
)
CHUNKS = [b"chunk-one", b"chunk-two", b"chunk-three"]


def http_reply(status, headers, body=b""):
    """Собрать ответ целиком: статус + заголовки + пустая строка + тело."""
    head = ["HTTP/1.1 %d %s" % (status, STATUS_TEXT[status])]
    for k, v in headers:
        head.append("%s: %s" % (k, v))
    return ("\r\n".join(head) + "\r\n\r\n").encode("ascii") + body


STATUS_TEXT = {200: "OK", 302: "Found", 404: "Not Found"}


def http_session(read, write, addr, args, tag="HTTP"):
    """Обработать HTTP-запросы, пока клиент не отвалится.

    Контракт «прочитать/написать», а не сокет — потому что тот же код
    обслуживает и TLS-путь (см. handle_https): шифрование живёт НАД этой
    функцией и не меняет в ней ни строчки.

    read(n) возвращает байты (пусто — конец), write(b) — отправляет.

    Возвращает False, если клиент явно попрощался заголовком
    Connection: close (curl шлёт его всегда), и True — если канал ещё
    может продолжиться. Это различие нужно ТОЛЬКО TLS-пути: у голого TCP
    сокет живёт до FIN и сколько угодно запросов подряд — норма, а вот
    TLS-сессия кончается вместе с запросом, и ждать чей-то close_notify
    дальше нельзя (см. run_session).
    """
    buf = b""
    while True:
        while b"\r\n\r\n" not in buf:
            chunk = read(4096)
            if not chunk:
                return True                      # клиент закрыл канал
            buf += chunk
            if len(buf) > 65536:
                return True

        head, _, body = buf.partition(b"\r\n\r\n")
        lines = head.decode("latin-1").split("\r\n")
        request = lines[0]
        log("%s %s <- %s:%d" % (tag, request, addr[0], addr[1]), args)

        # Тело (нужно для POST): держимся Content-Length, чанков от
        # гостя мы не ждём — curl у нас шлёт ровно Content-Length.
        content_length = 0
        for line in lines[1:]:
            if line.lower().startswith("content-length:"):
                content_length = int(line.split(":", 1)[1].strip())
        while len(body) < content_length:
            chunk = read(4096)
            if not chunk:
                break
            body += chunk

        method, path, _ = request.split(" ", 2)

        if path == "/hello.txt":
            write(http_reply(200, [
                ("Content-Type", "text/plain"),
                ("Content-Length", str(len(HELLO_BODY))),
            ], HELLO_BODY))
        elif path == "/redir":
            # Content-Length обязателен: соединение мы НЕ закрываем
            # (см. handle_http — канал один на все запросы), а без
            # длины тела клиент по RFC обязан ждать EOF до 120 секунд.
            write(http_reply(302, [("Location", "/hello.txt"),
                                   ("Content-Length", "0")]))
        elif path == "/chunked":
            hdr = (b"HTTP/1.1 200 OK\r\n"
                   b"Content-Type: text/plain\r\n"
                   b"Transfer-Encoding: chunked\r\n\r\n")
            payload = b""
            for c in CHUNKS:
                payload += ("%x\r\n" % len(c)).encode() + c + b"\r\n"
            payload += b"0\r\n\r\n"
            write(hdr + payload)
        elif path == "/post" and method == "POST":
            write(http_reply(200, [
                ("Content-Type", "application/octet-stream"),
                ("Content-Length", str(len(body))),
            ], body))
        else:
            write(http_reply(404, [("Content-Length", "10")],
                             b"not found\n"))

        # Хвост может содержать начало СЛЕДУЮЩЕГО запроса (клиент мог
        # прислать его в той же порции) — отдавать его «в никуда» нельзя.
        buf = body

        # Connection: close — гость больше НЕ будет писать в эту сессию.
        # Для TCP это лишь подсказка (сокет живёт до FIN), а для TLS это
        # граница сессии: следующие байты в канале могут уже принадлежать
        # новому рукопожатию, и «дочитать-лишнее» здесь = сломать следующий
        # curl (проверено: гостевой клиент молча вис, ожидая ServerHello,
        # который стаб никогда не отправил — его ClientHello ушёл в
        # умирающий SSLError-объект).
        if any(l.lower().startswith("connection: close")
               for l in lines[1:]):
            return False


def handle_http(conn, addr, args):
    """Обработать входящее соединение: сколько запросов гость ни шли.

    ВАЖНО (выяснено опытным путём): QEMU guestfwd открывает к стабу ровно
    ОДНО соединение — и делает это при СТАРТЕ, ещё до загрузки гостя
    (поэтому ACCEPT в логе появляется раньше первого запроса). Все
    гостевые TCP-соединения к 10.0.2.2:8080 пишут свои байты именно в
    него. Закрой мы сокет после первого ответа — «канал» исчерпается:
    первый curl получит файл, а второй молча повиснет (его запрос уйдёт
    в уже закрытый сокет). Поэтому читаем, пока клиент не отвалится.

    Второй по счёту повод закрыть сокет здесь НЕ является поводом:
    `Connection: close` от гостя (curl шлёт его на каждом запросе)
    кончает только гостевое соединение, а не общий канал — по нему через
    секунду придёт следующий гость-запрос. Закрыли после первого ответа
    и увидели `net-test: FAIL` с одним только `/hello.txt` в логе стаба.
    """
    try:
        conn.settimeout(60)
        while not http_session(conn.recv, conn.sendall, addr, args):
            pass                      # False = «попрощался», канал жив
    except Exception as exc:                     # noqa: BLE001 — стабу сойдёт
        log("HTTP error from %s:%d: %r" % (addr[0], addr[1], exc), args)
    finally:
        try:
            conn.close()
        except OSError:
            pass


def serve_http(listen, args):
    srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv.bind(listen)
    srv.listen(8)
    log("HTTP: listening on %s:%d" % listen, args)
    while not args.done.is_set():
        try:
            conn, addr = srv.accept()
        except OSError:
            break
        log("HTTP: ACCEPT from %s:%d" % (addr[0], addr[1]), args)
        threading.Thread(target=handle_http, args=(conn, addr, args),
                         daemon=True).start()
    srv.close()


# --------------------------------------------------------------------------
# HTTPS: тот же HTTP, но под TLS 1.2 (Этап 13.5, docs §13.14)
# --------------------------------------------------------------------------
#
# Здесь самое неочевидное место во всём стабе. QEMU guestfwd держит к
# стабу ОДНО TCP-соединение на порт и мультиплексирует в него все
# гостевые соединения подряд (см. комментарий к handle_http). По голому
# TCP это безобидно: HTTP-запросы и так идут по очереди, и в логе стаба
# это видно как «ACCEPT один — запросов шесть». Но TLS живёт по своим
# правилам:
#
#   · для TLS соединение — это сессия с собственным рукопожатием;
#   · «следующее гостевое соединение» гостя приходит в тот же host-канал
#     как НОВЫЙ ClientHello, то есть байты разных сессий лежат в одном
#     TCP-потоке подряд;
#   · если держать один ssl.SSLError-объект на весь канал, второй curl
#     отправит свой ClientHello прямо внутрь первой сессии, и стаб
#     упадёт с «wrong version number» (так и было на первой попытке).
#
# Поэтому НЕ wrap_socket (он съедает сокет и живёт одной сессией), а
# MemoryBIO — шифрователь без сокета: байты гостя мы кладём в inbio сами,
# а из outbio забираем шифротекст и пишем в канал сами. Тогда границы
# сессий видны нам: рукопожатие кончилось, запрос отработал — выкидываем
# объект, а «хвост» (байты следующего ClientHello, прочитанные зря)
# передаём следующей сессии.
#
# Сертификат и ключ — лежащие рядом с этим файлом stub_cert.pem и
# stub_key.pem: самоподписанный RSA-2048 с CN=demo.test. Это тестовый
# ключ, и он не секретен: он существует только ради того, чтобы гостевой
# клиент прошёл путь «сертификат → публичный ключ → проверка подписи
# ServerKeyExchange». Проверки цепочки у нас всё равно нет (curl -k), но
# подпись проверяется ВСЕГДА — подделать её без ключа нельзя.

def is_client_hello(data):
    """Похоже ли начало потока на ClientHello.

    Формат: record(0x16 handshake, версия 0x03xx, длина) + тип handshake
    0x01. Хватает шести байт, дальше не смотрим: разбирать рукопожатие
    за клиента — работа OpenSSL, а не стаба.
    """
    return (len(data) >= 6 and data[0] == 0x16 and data[1] == 0x03
            and data[5] == 0x01)


def peek_sni(rec):
    """Hostname из ClientHello — по RFC 6066, из расширения server_name.

    Разбираем сами, потому что SSLObject не отдаёт SNI (умеет только
    SSLSocket, а у нас сокета под рукой нет). Раскладка ClientHello:

      record(5) + type(1)+len(3) + version(2) + random(32)
      + sid_len(1) + sid + cipher_len(2) + ciphers
      + comp_len(1) + comp + ext_len(2) + [type(2)+len(2)+данные]...

    Падать здесь нельзя: стаб обязан отработать даже на кривом клиенте,
    поэтому любая нестыковка — это просто «SNI не распознан».
    """
    try:
        if len(rec) < 43 or rec[0] != 0x16 or rec[5] != 0x01:
            return None
        p = 43                                    # до session_id_len
        p += 1 + rec[p]                           # session_id
        p += 2 + struct.unpack("!H", rec[p:p + 2])[0]   # cipher suites
        p += 1 + rec[p]                           # методы сжатия
        ext_end = p + 2 + struct.unpack("!H", rec[p:p + 2])[0]
        p += 2
        while p + 4 <= ext_end:
            etype, elen = struct.unpack("!HH", rec[p:p + 4])
            if etype == 0 and elen >= 5:          # server_name
                # Данные расширения: list_len(2) + type(1) + nlen(2) + имя
                nlen = struct.unpack("!H", rec[p + 7:p + 9])[0]
                return rec[p + 9:p + 9 + nlen].decode("ascii", "replace")
            p += 4 + elen
    except (struct.error, IndexError, UnicodeDecodeError):
        pass
    return None


def skip_record(data):
    """Длина TLS-записи, лежащей в начале потока, либо 0 (не запись).

    Нужна для «остатков» между сессиями: гость мог прислать свой
    close_notify уже ПОСЛЕ того, как мы закрыли сессию по его же
    Connection: close. Такой alert лежит в канале перед следующим
    ClientHello, и его надо аккуратно снять, а не выбрасывать по байту
    (по байтовой отбраковке одна 31-байтовая запись давала 31 строку
    в логе — проверено).
    """
    if len(data) >= 5 and data[0] in (0x14, 0x15, 0x16, 0x17) \
            and data[1] == 0x03:
        total = 5 + struct.unpack("!H", data[3:5])[0]
        if 5 < total <= 65536:
            return total
    return 0


def make_tls_context(cert, key):
    """Контекст сервера под гостевой TLS 1.2.

    Версия и шифры зафиксированы не из ревности, а ради предсказуемого
    лога: клиент гостя предлагает три шифра (docs §13.14), и мы хотим,
    чтобы тест всегда ходил по одному и тому же ECDHE-RSA-...
    """
    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    ctx.minimum_version = ssl.TLSVersion.TLSv1_2
    ctx.maximum_version = ssl.TLSVersion.TLSv1_2
    ctx.set_ciphers("ECDHE-RSA-AES128-GCM-SHA256:AES128-GCM-SHA256")
    ctx.options |= ssl.OP_NO_TICKET      # наш клиент тикеты не шлёт и не ждёт
    ctx.load_cert_chain(cert, key)
    return ctx


def feed_one_record(state, inbio):
    """Положить в шифрователь РОВНО ОДНУ TLS-запись, а не всё подряд.

    Границы записей — это и есть границы сессий. Гость мог получить
    ответ, прислать close_notify и ТУТ ЖЕ — ClientHello следующей сессии
    (ровно так делает второй curl подряд, и в одном TCP-чанке это
    прилетает одной кучей). Проглотить всё разом значило бы отдать байты
    второй сессии уходящему SSLError-объекту — и вторая сессия никогда
    бы не началась: стаб ждал бы рукопожатия, гость — ServerHello.

    Формат записи (RFC 5246 §6): тип(1) + версия(2) + длина(2) + тело.
    Возвращает тип записи (0x14 CCS, 0x15 alert, 0x16 handshake, 0x17
    application data) либо None, если полной записи в канале пока нет.
    """
    if len(state["pending"]) < 5:
        return None
    total = 5 + struct.unpack("!H", state["pending"][3:5])[0]
    if len(state["pending"]) < total:
        return None
    data = state["pending"][:total]
    inbio.write(data)
    state["pending"] = state["pending"][total:]
    # Сырые байты рукопожатия копим для peek_sni (разбор ClientHello).
    state["raw"] = state.get("raw", b"") + data
    return data[0]


def run_session(conn, ctx, pending, addr, args):
    """Прогнать одну TLS-сессию (один гостевой curl) до конца.

    pending — байты канала, прочитанные «с запасом» на прошлых итерациях.
    Возвращает хвост — то, что прочитано сверх ТЕКУЩЕЙ сессии (обычно
    пусто: следующий гостевой curl приходит через секунды, но если шнёт
    сразу — его ClientHello и останется в хвосте).
    """
    inbio = ssl.MemoryBIO()
    outbio = ssl.MemoryBIO()
    obj = ctx.wrap_bio(inbio, outbio, server_side=True)
    state = {"pending": pending, "raw": b""}

    def recv_more():
        chunk = conn.recv(4096)
        if not chunk:
            raise ConnectionError("channel closed")
        state["pending"] += chunk

    def flush_out():
        data = outbio.read()
        if data:
            conn.sendall(data)

    # --- рукопожатие: кормим вход по записи, забираем выход ---------------
    while True:
        if feed_one_record(state, inbio) is None:
            flush_out()
            recv_more()
            continue
        try:
            obj.do_handshake()
            break
        except ssl.SSLWantReadError:
            continue
        except ssl.SSLError as exc:
            log("HTTPS: handshake failed from %s:%d: %r"
                % (addr[0], addr[1], exc), args)
            return b""
    flush_out()

    cipher = obj.cipher()
    log("HTTPS: handshake ok cipher=%s version=%s sni=%r"
        % (cipher[0] if cipher else "?", cipher[1] if cipher else "?",
           peek_sni(state["raw"])), args)

    # --- HTTP поверх открытого текста --------------------------------------
    ALERT = 0x15                            # тип записи «alert» (RFC 5246)

    def read_plain(n):
        while True:
            rtype = feed_one_record(state, inbio)
            if rtype is None:
                flush_out()
                try:
                    recv_more()
                except ConnectionError:
                    return b""
                continue
            if rtype == ALERT:
                # close_notify (или ошибка) — сессия кончена. ВАЖНО:
                # возвращаемся СРАЗУ, не давая шифрователю дотянуться до
                # байтов следующей сессии (они уже могут лежать в канале).
                return b""
            try:
                data = obj.read(n)
            except ssl.SSLWantReadError:
                data = b""
            except ssl.SSLError:
                return b""
            if data:
                return data
            flush_out()

    def write_plain(data):
        obj.write(data)
        flush_out()

    if not http_session(read_plain, write_plain, addr, args, tag="HTTPS"):
        # Гость попрощался: сессия закрыта по его же заголовку, дальше в
        # этом SSLError-объекте байты читать нельзя (см. Connection: close
        # в http_session).
        log("HTTPS: session closed by client (Connection: close)", args)

    # Конец сессии. close_notify ОТПРАВЛЯТЬ НАМЕРЕННО НЕ будем, и вот
    # почему: канал общий (QEMU guestfwd держит один TCP-сокет на порт),
    # а гость мог уже начать СЛЕДУЮЩУЮ сессию — его ClientHello лежит в
    # хвосте state["pending"]. Наш alert, прилетевший в чужое рукопожатие,
    # читается клиентом как «invalid alert» и роняет его (так и было на
    # первой версии: стаб слал close_notify, второй curl падал). Настоящий
    # сервер в этот момент закрыл бы TCP-соединение — а нам закрывать
    # нечего, поэтому шифрователь просто выкидывается, а хвост уходит
    # следующей сессии.
    return state["pending"]


def handle_https(conn, addr, args):
    """HTTPS на общем канале guestfwd: сессии идут подряд в одном потоке."""
    try:
        conn.settimeout(60)
        pending = b""
        while True:
            while len(pending) < 6:      # минимум для признака ClientHello
                chunk = conn.recv(4096)
                if not chunk:
                    return
                pending += chunk
            if not is_client_hello(pending):
                # Между сессиями (или до первой) в канале лежит «остаток»:
                # чей-то close_notify, мусор, обрыванный хвост. Снимаем
                # целой TLS-записью, если она похожа на запись, иначе — по
                # байту; главное, что НЕ отдаём эти байты следующему
                # рукопожатию, иначе гость получит «unexpected message».
                n = skip_record(pending)
                if n:
                    log("HTTPS: dropped stale %d-byte record before "
                        "ClientHello" % n, args)
                    pending = pending[n:]
                else:
                    log("HTTPS: %d byte(s) of garbage before ClientHello, "
                        "dropping one" % len(pending), args)
                    pending = pending[1:]
                continue
            log("HTTPS: ACCEPT session from %s:%d" % (addr[0], addr[1]), args)
            pending = run_session(conn, args.tls_ctx, pending, addr, args)
    except Exception as exc:                     # noqa: BLE001 — стабу сойдёт
        log("HTTPS error from %s:%d: %r" % (addr[0], addr[1], exc), args)
    finally:
        try:
            conn.close()
        except OSError:
            pass


def serve_https(listen, args):
    srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv.bind(listen)
    srv.listen(8)
    log("HTTPS: listening on %s:%d" % listen, args)
    while not args.done.is_set():
        try:
            conn, addr = srv.accept()
        except OSError:
            break
        log("HTTPS: ACCEPT from %s:%d" % (addr[0], addr[1]), args)
        threading.Thread(target=handle_https, args=(conn, addr, args),
                         daemon=True).start()
    srv.close()


# --------------------------------------------------------------------------
# DNS (UDP и TCP — оба, см. dns_tcp в user/curl.c)
# --------------------------------------------------------------------------

def parse_question(pkt):
    """Вернуть (id, имя, qtype, длина заголовка+вопроса) или None."""
    if len(pkt) < 12:
        return None
    qdcount = struct.unpack("!H", pkt[4:6])[0]
    if qdcount < 1:
        return None
    off = 12
    labels = []
    while off < len(pkt):
        n = pkt[off]
        if n == 0:
            off += 1
            break
        if n & 0xC0:                            # указатель экономии — не ждём
            return None
        off += 1
        if off + n > len(pkt):
            return None
        labels.append(pkt[off:off + n].decode("ascii", "replace"))
        off += n
    if off + 4 > len(pkt):
        return None
    qtype, qclass = struct.unpack("!HH", pkt[off:off + 4])
    off += 4
    return struct.unpack("!H", pkt[0:2])[0], ".".join(labels), qtype, off


def build_response(pkt, question_end):
    """Собрать ответ: вопрос копируем как есть, ответ — либо A, либо NXDOMAIN."""
    qid, name, qtype, _ = question_end
    name = name.lower()
    rcode = 0
    answer = b""
    if name not in RESOLVED_NAMES:
        rcode = 3                              # NXDOMAIN: такого хоста нет
    elif qtype == 1:                           # A
        rdata = socket.inet_aton(GUEST_STAB_IP)
        # Имя в ответе — указатель 0xC00C на позицию вопроса: так делают
        # все настоящие серверы (экономия байтов), и именно эту схему
        # обязан уметь разбирать клиент (см. dns_skip_name в curl).
        answer = (b"\xc0\x0c" + struct.pack("!HHIH", 1, 1, 300, 4) + rdata)
    # иначе (не-тип A у существующего имени) — NOERROR с нулём ответов

    flags = 0x8180 | rcode                     # QR|RD|RA + код ошибки
    header = struct.pack("!HHHHHH", qid, flags,
                         1, 1 if answer else 0, 0, 0)
    return header + pkt[12:question_end[3]] + answer


def handle_dns_packet(pkt, tcp, args):
    q = parse_question(pkt)
    if q is None:
        log("DNS: malformed query (%d bytes)" % len(pkt), args)
        return None
    log("DNS %s query name=%s type=%d" % ("TCP" if tcp else "UDP", q[1], q[2]),
        args)
    resp = build_response(pkt, q)
    if tcp:
        return struct.pack("!H", len(resp)) + resp
    return resp


def serve_dns_udp(listen, args):
    srv = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv.bind(listen)
    srv.settimeout(0.5)
    log("DNS: UDP listening on %s:%d" % listen, args)
    while not args.done.is_set():
        try:
            pkt, addr = srv.recvfrom(4096)
        except socket.timeout:
            continue
        except OSError:
            break
        resp = handle_dns_packet(pkt, False, args)
        if resp:
            try:
                srv.sendto(resp, addr)
            except OSError as exc:
                log("DNS: send failed: %r" % exc, args)
    srv.close()


def handle_dns_tcp(conn, addr, args):
    """DNS поверх TCP: несколько 2-байтовых префиксных запросов подряд.

    Здесь действует та же причина, что и в handle_http(): guestfwd держит
    к стабу одно соединение на порт 5353, и рвать его после первого
    ответа — значит оставить запасной путь (DNS-over-TCP) нерабочим.
    """
    def read_exact(n):
        out = b""
        while len(out) < n:
            chunk = conn.recv(n - len(out))
            if not chunk:
                return None
            out += chunk
        return out

    try:
        conn.settimeout(60)
        while True:
            prefix = read_exact(2)
            if prefix is None:
                return
            need = struct.unpack("!H", prefix)[0]
            pkt = read_exact(need)
            if pkt is None:
                return
            resp = handle_dns_packet(pkt, True, args)
            if resp:
                conn.sendall(resp)
    except Exception as exc:                     # noqa: BLE001
        log("DNS/TCP error from %s:%d: %r" % (addr[0], addr[1], exc), args)
    finally:
        try:
            conn.close()
        except OSError:
            pass


def serve_dns_tcp(listen, args):
    srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv.bind(listen)
    srv.listen(4)
    srv.settimeout(0.5)
    log("DNS: TCP listening on %s:%d" % listen, args)
    while not args.done.is_set():
        try:
            conn, addr = srv.accept()
        except socket.timeout:
            continue
        except OSError:
            break
        threading.Thread(target=handle_dns_tcp, args=(conn, addr, args),
                         daemon=True).start()
    srv.close()


# --------------------------------------------------------------------------

def parse_addr(value):
    host, _, port = value.rpartition(":")
    return (host or "127.0.0.1"), int(port)


def spawn(fn, a, args):
    """Запустить демона отдельным потоком.

    Нужен именно этот завёрнутый запуск: поток — daemon, и исключение в
    нём иначе уходит в stderr и теряется (в тестах stderr перенаправлен),
    а мёртвый HTTP-демон выглядит так, будто гость просто «никогда не
    дошёл» — искать такую поломку очень трудно. Здесь падение пишется в
    лог тем же путём, что и обычные события.
    """
    def _run():
        try:
            fn(a, args)
        except Exception as exc:             # noqa: BLE001 — стабу сойдёт
            log("%s: FAILED %r" % (fn.__name__, exc), args)
    threading.Thread(target=_run, daemon=True).start()


def main():
    here = os.path.dirname(os.path.abspath(__file__))
    ap = argparse.ArgumentParser(description="HTTP+DNS+HTTPS stubs for net-test")
    ap.add_argument("--http", default="127.0.0.1:8081")
    ap.add_argument("--dns", default="127.0.0.1:5353")
    ap.add_argument("--https", default="127.0.0.1:8443")
    ap.add_argument("--no-https", action="store_true",
                    help="не поднимать HTTPS (net-test ему не нужен)")
    ap.add_argument("--cert", default=os.path.join(here, "stub_cert.pem"))
    ap.add_argument("--key", default=os.path.join(here, "stub_key.pem"))
    ap.add_argument("--log", default="")
    ap.add_argument("--timeout", type=float, default=180.0)
    args = ap.parse_args()
    args.t0 = time.time()
    args.done = threading.Event()

    http_addr = parse_addr(args.http)
    dns_addr = parse_addr(args.dns)
    https_addr = parse_addr(args.https)

    def watchdog():
        args.done.wait(args.timeout)
        args.done.set()

    threading.Thread(target=watchdog, daemon=True).start()
    spawn(serve_http, http_addr, args)
    spawn(serve_dns_udp, dns_addr, args)
    spawn(serve_dns_tcp, dns_addr, args)
    if not args.no_https:
        # Контекст строим ДО запуска потока: сломанный сертификат обязан
        # уронить стаб сразу и громко, а не через минуту, когда гость
        # наконец дойдёт до первого curl — иначе причина потеряется.
        args.tls_ctx = make_tls_context(args.cert, args.key)
        spawn(serve_https, https_addr, args)

    try:
        while not args.done.is_set():
            time.sleep(0.2)
    except KeyboardInterrupt:
        pass
    args.done.set()
    log("stub: bye", args)
    return 0


if __name__ == "__main__":
    sys.exit(main())
