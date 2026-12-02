#!/usr/bin/env python3
"""update_stub.py — локальный «репозиторий обновления» для update-test (Этап 16).

Отдаёт по HTTP файлы каталога --root (VERSION, MANIFEST, files/...) — ровно
то, что в жизни отдаёт raw.githubusercontent.com. Гость обращается к
10.0.2.2:9090, QEMU пробрасывает канал guestfwd на этот порт хоста (см.
цель update-test в Makefile), поэтому тестовой сети не нужен ни DNS, ни
интернет: всё локально и воспроизводимо.

ГЛАВНОЕ ПРАВИЛО КАНАЛА — заимствовано из tools/net_stub.py вместе с
уроком, на нём заработанным (см. там комментарий к handle_http):

    QEMU guestfwd открывает к стабу ровно ОДНО TCP-соединение и делает это
    при СТАРТЕ, ещё до загрузки гостя. ВСЕ гостевые запросы к порту идут
    байтами в него. Закрыли канал — и следующий curl молча повис: его
    запрос уйдёт в сокет, которого больше нет, slirp повторного канала
    не открывает.

Поэтому здесь канал НЕ рвётся ни по одному межзапросному промежутку:
между загрузочным обновлением и первым ручным `sysupdate --check` проходит
~13 секунд (type.py печатает команды с паузами), и первый вариант стаба с
10-секундным таймаутом как раз на этом и погиб — update-test показал пять
запросов от загрузки и ни одного дальше. Канал читается до EOF или до
дедлайна --timeout (короткие тики recv, чтобы самостоп успевал сработать).

Второй урок оттуда же: Content-Length обязателен в каждом ответе — без
длины тела curl по RFC ждёт EOF до истечения своего таймаута, а канал мы
как раз не закрываем.

Лог пишется построчно в --log (путь запроса и результат) — по нему
update-test проверяет не только «что увидел гость», но и «что реально
дошло до сервера», а также отрицательно: какие файлы НЕ запрашивались
(обновление обязано качать только различающиеся).
"""
import argparse
import os
import socket
import sys
import threading
import time

LOG_F = None
LOG_LOCK = threading.Lock()
T0 = 0.0
SLOW_S = 5                     # задержка /slow: больше гостевого -m 2


def log(line):
    """Писать в лог и на экран стаба: и то, и другое помогает отлаживать."""
    stamped = "[%9.3f] %s" % (time.time() - T0, line)
    with LOG_LOCK:                      # потоки на соединения не мешают
        print(stamped, flush=True)
        if LOG_F is not None:
            LOG_F.write(stamped + "\n")
            LOG_F.flush()


def read_request(conn, deadline):
    """Один HTTP-запрос до CRLFCRLF.

    None — канал кончился (EOF) или подошёл дедлайн стаба. Тишина в
    канале НЕ повод его закрывать (см. шапку): просто тикаем дальше,
    пока дедлайн не истёк.
    """
    buf = b""
    while b"\r\n\r\n" not in buf:
        if time.time() > deadline:
            return None
        try:
            chunk = conn.recv(4096)
        except socket.timeout:
            continue                    # пауза между запросами гостя
        if not chunk:
            return None                 # slirp закрыл канал: тест кончен  */
        buf += chunk
        if len(buf) > 65536:
            return None
    return buf


def handle(conn, root, deadline):
    """Сerve запросы из канала, пока он жив (один канал на весь тест)."""
    conn.settimeout(1.0)                # короткие тики — живой самостоп
    try:
        while True:
            req = read_request(conn, deadline)
            if req is None:
                return
            try:
                line = req.split(b"\r\n", 1)[0].decode("latin-1")
                method, path, _ver = line.split(" ")
            except ValueError:
                return
            # Путь: только прямые файлы внутри --root, ".." — отказ 403.
            rel = path.lstrip("/")
            parts = rel.split("/")
            if parts == ["slow"]:
                # Эндпоинт «сервер молчит»: нужен для проверки дедлайна
                # curl -m (Этап 16). Ждём дольше гостевого -m, и гость
                # обязан уйти по коду 28, не дождавшись тела. Лог пишем
                # ДО сна: так видно, что запрос дошёл, а молчание —
                # задуманное, а не обрыв канала.
                log("HTTP GET /slow -> sleeping %ds (дедлайн гостя)" % SLOW_S)
                time.sleep(SLOW_S)
                body, code = b"slow body\n", 200
            elif ".." in parts or rel.startswith("/"):
                body, code = b"forbidden\n", 403
            else:
                full = os.path.join(root, *parts) if parts else ""
                try:
                    with open(full, "rb") as f:
                        body = f.read()
                    code = 200
                except OSError:
                    body, code = b"not found\n", 404
            head = ("HTTP/1.1 %d %s\r\n"
                    "Content-Length: %d\r\n"
                    "Connection: close\r\n\r\n"
                    % (code, "OK" if code == 200 else "error",
                       len(body))).encode("latin-1")
            conn.sendall(head + body)
            log("HTTP %s %s -> %d (%d bytes)" % (method, path, code, len(body)))
    except OSError as exc:
        log("HTTP error: %r" % (exc,))
    finally:
        try:
            conn.close()
        except OSError:
            pass


def main():
    global LOG_F, T0
    ap = argparse.ArgumentParser(
        description="стаб репозитория обновления (файлы --root по HTTP)")
    ap.add_argument("--root", required=True, help="каталог пакета обновления")
    ap.add_argument("--port", type=int, default=9090)
    ap.add_argument("--log", default=None, help="файл лога (иначе stdout)")
    ap.add_argument("--timeout", type=float, default=180,
                    help="самозавершение через N секунд (страховка)")
    args = ap.parse_args()

    if not os.path.isdir(args.root):
        print("update_stub: нет каталога %s" % args.root, file=sys.stderr)
        sys.exit(1)
    T0 = time.time()
    deadline = T0 + args.timeout
    if args.log:
        LOG_F = open(args.log, "w", encoding="utf-8")

    srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv.bind(("127.0.0.1", args.port))
    srv.listen(5)
    srv.settimeout(1.0)
    log("update_stub: корень %s, порт %d" % (args.root, args.port))

    try:
        while time.time() < deadline:
            try:
                conn, addr = srv.accept()
            except socket.timeout:
                continue
            log("соединение от %s:%d" % (addr[0], addr[1]))
            # Поток на соединение — как в net_stub: если slirp всё-таки
            # откроет второй канал, первый не должен его дожидаться.
            threading.Thread(target=handle, args=(conn, args.root, deadline),
                             daemon=True).start()
    except KeyboardInterrupt:
        pass
    finally:
        srv.close()
        log("update_stub: выхожу")
        if LOG_F is not None:
            LOG_F.close()


if __name__ == "__main__":
    main()
