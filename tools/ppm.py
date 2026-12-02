#!/usr/bin/env python3
"""ppm.py — пиксельная проверка снимков QEMU (screendump → P6-PPM) для GUI.

Зачем отдельный инструмент: у gui-test (Этап 27) одна картинка — это
640×480×3 = 921 600 байт, и проверять её grep'ом нечем: цвета живут в
бинарных данных. Поэтому здесь набор простых команд, каждая из которых
возвращает exit 1 при провале, а при провале печатает ВСЁ:
координату/бокс, ожидаемый и фактический цвет. Вызывается из рецепта
go-gui-test через `&&` — первое падение ловится автоматически.

Формат P6 (po:text='P6' ... <w> <h> <maxval> <бинарные пиксели RGB>) —
ровно то, что шлёт `screendump` монитора QEMU.

Команды (одна строка Run = одна проверка):
    at X Y R G B [tol]      — цвет по точке, ±tol (по умолч. 0)
    box X Y W H R G B [tol] — весь бокс этого цвета
    count R G B MIN [MAX]   — сколько пикселей ровно этого цвета:
                              минимум MIN (и, если дан MAX, не больше).
                              min=0 трактуем как «хотя бы 1» — на ноль
                              он и упадёт, когда окно не зарисовано.
    none R G B [tol]        — ни одного пикселя в допуске ±tol
                              (по умолч. 0). Обратная сторона count:
                              «окно закрылось, пикселей его фона на
                              столе не осталось». Находка печатает
                              координату первого попадания.

Зачем count без max: «сколько пикселей того-то цвета» — устойчивый
признак «картинка нарисована»: заливка окна терминала даёт 200 000+
пикселей фона (16,16,20) или почти 0, если окно не открылось. Точность
у ±10 от расчёта не нужна, поэтому границы задают широкий диапазон.
"""
import os
import sys


def read_ppm(path):
    """P6-PPM → (w, h, bytes). Хедер: P6', ws, ws, <w>, ws, <h>, ws,
    <maxval>, ws, дальше сырое байтовое изображение RGBRGBRGB..."""
    with open(path, "rb") as f:
        data = f.read()
    if not data.startswith(b"P6"):
        sys.stderr.write(f"ppm.py: {path}: это не P6-PPM\n")
        sys.exit(2)
    # Хедер — текст до первого байта после maxval. Разбор вручную, так
    # как P6 допускает комментарии (# ... до конца строки).
    i = 2
    fields = []
    while len(fields) < 3:
        while i < len(data) and data[i] in b" \t\r\n":
            i += 1
        if i < len(data) and data[i:i + 1] == b"#":
            while i < len(data) and data[i] not in b"\r\n":
                i += 1
            continue
        j = i
        while j < len(data) and data[j] not in b" \t\r\n":
            j += 1
        fields.append(int(data[i:j]))
        i = j
    w, h, maxval = fields
    if maxval != 255:
        sys.stderr.write(f"ppm.py: {path}: maxval {maxval} != 255\n")
        sys.exit(2)
    i += 1                              # один разделитель после maxval
    raw = data[i:i + w * h * 3]
    if len(raw) != w * h * 3:
        sys.stderr.write(
            f"ppm.py: {path}: обрезанный PPM ({len(raw)} байт, "
            f"ожидалось {w * h * 3})\n")
        sys.exit(2)
    return w, h, raw


def fail(msg):
    sys.stderr.write("ppm.py: FAIL — " + msg + "\n")
    sys.exit(1)


def px_at(raw, w, x, y):
    i = (y * w + x) * 3
    return raw[i], raw[i + 1], raw[i + 2]


def main(argv):
    if len(argv) < 3:
        sys.stderr.write(
            f"usage: {argv[0]} <file.ppm> at X Y R G B [tol]\n"
            f"       {argv[0]} <file.ppm> box X Y W H R G B [tol]\n"
            f"       {argv[0]} <file.ppm> count R G B MIN [MAX]\n")
        sys.exit(2)

    path = argv[1]
    cmd = argv[2]
    if not os.path.exists(path):
        sys.stderr.write(f"ppm.py: {path}: файл не найден\n")
        sys.exit(2)

    w, h, raw = read_ppm(path)
    size = w * h
    tol = 0

    # --- 'at' — одна точка: at X Y R G B [tol]
    if cmd == "at":
        if len(argv) not in (8, 9):
            sys.stderr.write(f"{argv[0]}: at требует X Y R G B [tol]\n")
            sys.exit(2)
        x, y, r, g, b = (int(v) for v in argv[3:8])
        if len(argv) == 9:
            tol = int(argv[8])
        if x < 0 or y < 0 or x >= w or y >= h:
            fail(f"at: точка ({x},{y}) вне экрана {w}x{h}")
        pr, pg, pb = px_at(raw, w, x, y)
        if not (abs(pr - r) <= tol and abs(pg - g) <= tol
                and abs(pb - b) <= tol):
            fail(f"at ({x},{y}): ож. ({r},{g},{b}), факт ({pr},{pg},{pb})")
        return

    # --- 'box' — все пиксели бокса: box X Y W H R G B [tol]
    if cmd == "box":
        if len(argv) not in (10, 11):
            sys.stderr.write(f"{argv[0]}: box требует X Y W H R G B [tol]\n")
            sys.exit(2)
        x, y, bw, bh, r, g, b = (int(v) for v in argv[3:10])
        if len(argv) == 11:
            tol = int(argv[10])
        if x < 0 or y < 0 or x + bw > w or y + bh > h:
            fail(f"box: ({x},{y})+{bw}x{bh} вне экрана {w}x{h}")
        for yy in range(y, y + bh):
            for xx in range(x, x + bw):
                pr, pg, pb = px_at(raw, w, xx, yy)
                if not (abs(pr - r) <= tol and abs(pg - g) <= tol
                        and abs(pb - b) <= tol):
                    fail(f"box ({x},{y})+{bw}x{bh}: в ({xx},{yy}) "
                         f"ож. ({r},{g},{b}), факт ({pr},{pg},{pb})")
        return

    # --- 'count' — сколько пикселей цвета: count R G B MIN [MAX]
    if cmd == "count":
        if len(argv) not in (7, 8):
            sys.stderr.write(
                f"{argv[0]}: count требует R G B MIN [MAX]\n")
            sys.exit(2)
        r, g, b, mn = (int(v) for v in argv[3:7])
        mx = int(argv[7]) if len(argv) == 8 else None
        n = 0
        for i in range(0, size * 3, 3):
            if (raw[i] == r and raw[i + 1] == g and raw[i + 2] == b):
                n += 1
        lo = 1 if mn == 0 else mn
        if n < lo:
            fail(f"count ({r},{g},{b}): {n} < min {lo}")
        if mx is not None and n > mx:
            fail(f"count ({r},{g},{b}): {n} > max {mx}")
        return

    # --- 'none' — цвет не встречается нигде: none R G B [tol]
    if cmd == "none":
        if len(argv) not in (6, 7):
            sys.stderr.write(
                f"{argv[0]}: none требует R G B [tol]\n")
            sys.exit(2)
        r, g, b = (int(v) for v in argv[3:6])
        if len(argv) == 7:
            tol = int(argv[6])
        n = 0
        for i in range(0, size * 3, 3):
            if (abs(raw[i] - r) <= tol and abs(raw[i + 1] - g) <= tol
                    and abs(raw[i + 2] - b) <= tol):
                n += 1
        if n:
            fail(f"none ({r},{g},{b}) ±{tol}: найдено {n} пикселей, "
                 f"первый в ({(i // 3) % w}, {(i // 3) // w})")
        return

    sys.stderr.write(f"ppm.py: неизвестная команда «{cmd}»\n")
    sys.exit(2)


if __name__ == "__main__":
    main(sys.argv)
