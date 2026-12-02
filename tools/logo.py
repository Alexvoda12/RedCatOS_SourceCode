#!/usr/bin/env python3
"""logo.py — превратить пиксель-арт RedCatOS в данные для ядра и init'а.

Вход:  assets/redcatoslogo.txt — сетка из «█» (закрашенный пиксель) и
       пробелов, как в простейшем пиксель-эдиторе.
Выход: заголовок build/logo.h со строками логотипа, которые понимают и
       kernel/kmain.c (баннер до инициализации ФС), и user/init.c
       (приветствие перед каждым приглашением).

КАК УМЕНЬШИТЬ КАРТИНКУ ПОД ЭКРАН VGA
------------------------------------
1. Арт — не картинка с квадратными пикселями, а ТЕКСТ: 160×81 символов.
   Его вид зависит от пропорции клетки среды, где на него смотрят: в
   редакторе/терминале клетка ~0.5 (ширина/высота), и бейдж там КРУГЛЫЙ.
   Клетка VGA — 8×16, та же пропорция 0.5, поэтому колонок берём столько,
   сколько символов в строке арта, отнесённых к строкам:
       cols = rows * ширина_арта / высота_арта            (aspect = 0.5)
   Формула «cols = 2 * rows * w/h» верна для ПИКСЕЛЬНОЙ картинки и дала бы
   75 колонок — бейдж растянулся бы вдвое вширь. Обе ошибки пойманы:
   сначала колонки считались по полуклеткам (151 колонка, «очень широкий
   и очень низкий»), потом по квадратным пикселям (75 колонок, бейдж
   овальный вместо круглого).

2. Основной режим — ПОЛУКЛЕТКИ (▄ ▀ █): клетка делится по горизонтали
   пополам, каждая половина 8×8 — квадратная, как исходный пиксель.
   ВЕРТИКАЛЬНОЕ разрешение удваивается (19 строк клеток = 38 полуклеток)
   без роста высоты вывода. Именно поэтому выбранный вариант даёт вдвое
   больше деталей, чем обычные клетки при тех же 19 строках.
   ВНИМАНИЕ: колонки при этом считают по КЛЕТКАМ, а строки — по
   ПОЛУКЛЕТКАМ; иначе картинка растянет вдвое вширь (такой баг был).

3. Голосование по квадрату: клетка закрашивается, если занято >= threshold
   исходных пикселей. Простой отбор «нечет по n-й строке» рвёт тонкие
   штрихи; голосование их сохраняет, а случайную грязь не размножает.

4. Байты для шрифта BIOS (кодовая страница 437, см. docs §12.8):
     0xDB = █ сплошная клетка, 0xDF = ▀ верхняя половина,
     0xDC = ▄ нижняя половина, 0xB0..0xB2 = ░ ▒ ▓ заливки.
   Unicode-«█» (3 байта UTF-8) шрифт нарисовать не может.

Про читаемость надписи ВНУТРИ арта: буквы «RedCatOS» в исходнике —
~6 пикселей из 71 строки логотипа. На экране 80×25 при сохранении
пропорций весь логотип укладывается в ~40 полуклеток, то есть масштаб
1:1.8 — и буквы превращаются в ~3 пикселя. Это ограничение текстового
режима, а не порога: читаемое имя даёт только обычный шрифт, поэтому
баннер и motd печатают «RedCatOS 0.11» обычными буквами рядом с артом.

Использование:
    python3 tools/logo.py --art assets/redcatoslogo.txt \
                           --rows 19 --header build/logo.h
    python3 tools/logo.py ... --preview /tmp/logo.png   # посмотреть глазами
"""

import argparse
import sys

BLOCK = "█"            # исходный пиксель в арте
CP437 = {              # байты шрифта BIOS для каждого режима
    "block": "\xdb",   # █ — сплошь
    "up":    "\xdf",   # ▀ — верхняя половина клетки
    "down":  "\xdc",   # ▄ — нижняя половина клетки
}
SHADES = [" ", "\xb0", "\xb1", "\xb2", "\xdb"]   # 0/25/50/75/100 %


def load_art(path):
    """Прочитать арт -> список строк из 0/1 с обрезанными пустыми полями."""
    with open(path, encoding="utf-8") as f:
        rows = [[1 if ch != " " else 0 for ch in line.rstrip("\n")]
                for line in f]
    ys = [y for y, r in enumerate(rows) if any(r)]
    xs = [x for y, r in enumerate(rows) for x, v in enumerate(r) if v]
    if not ys or not xs:
        sys.exit(f"{path}: в арте нет ни одного пикселя")
    return [r[min(xs):max(xs) + 1] for r in rows[min(ys):max(ys) + 1]]


def ratios(grid, want_units, cols):
    """Доля занятых исходных пикселей в каждой выходной ячейке.

    want_units — сколько ячеек по вертикали (полуклеток или клеток),
    cols — сколько колонок (см. compute_cols). Одна ячейка покрывает
    квадрат исходных пикселей, доля занятых и есть «голос» за закраску.
    """
    src_h, src_w = len(grid), len(grid[0])
    if cols is None:
        cols = max(1, round(2 * want_units * src_w / src_h))
    out = []
    for j in range(want_units):
        y0, y1 = j * src_h / want_units, (j + 1) * src_h / want_units
        line = []
        for i in range(cols):
            x0, x1 = i * src_w / cols, (i + 1) * src_w / cols
            hit = total = 0
            for y in range(int(y0), max(int(y0) + 1, int(y1))):
                for x in range(int(x0), max(int(x0) + 1, int(x1))):
                    total += 1
                    hit += grid[y][x]
            line.append(hit / total if total else 0.0)
        out.append(line)
    return out


def compute_cols(grid, want_cells, aspect=0.5):
    """Колонок для заданного числа строк клеток — независимо от режима.

    Формула одна для обоих режимов (полуклетка лишь удваивает ячейки по
    вертикали, не меняя геометрию клетки):
        клетка 8×16 и полуклетка 8×8:  физ. ширина/высота = cols/(2*rows).

    Дальше — выбор СМОТРЕЛЬНОЙ СРЕДЫ, а не арифметики:
      aspect = 0.5 (по умолчанию) — «как в текстовике»: клетка редактора
        ~0.5, клетка VGA 8×16 = 0.5, значит арт надо отображать один в
        один по символьной сетке:  cols/(2*rows) = aspect*src_w/src_h
        =>  cols = rows * src_w / src_h.  Круглый бейдж — как в файле.
      aspect = 1.0 — «как картинку с квадратными пикселями»: бейдж
        растянут вдвое вширь (то, чего мы не хотим).
    """
    src_h, src_w = len(grid), len(grid[0])
    return max(1, round(2 * aspect * want_cells * src_w / src_h))


def to_lines(ratios_rows, mode, thr):
    """Плотности -> строки байтов (только символы CP437 + пробел)."""
    out = []
    if mode == "half":
        rows = list(ratios_rows)
        if len(rows) % 2:
            rows.append([0.0] * len(rows[0]))
        for j in range(0, len(rows), 2):
            up, dn = rows[j], rows[j + 1]
            line = []
            for x in range(len(up)):
                a, b = up[x] >= thr, dn[x] >= thr
                line.append(CP437["block"] if a and b else
                            CP437["up"] if a else
                            CP437["down"] if b else " ")
            out.append("".join(line).rstrip())
    elif mode == "blocks":
        for row in ratios_rows:
            out.append("".join(CP437["block"] if v >= thr else " "
                               for v in row).rstrip())
    elif mode == "shades":
        for row in ratios_rows:
            out.append("".join(SHADES[min(4, int(v * 4))] for v in row).rstrip())
    else:
        sys.exit(f"неизвестный режим {mode}")
    return out


def center_lines(lines, width):
    """Добавить пробелы слева, чтобы арт стоял по центру экрана."""
    art_w = max(len(l) for l in lines)
    pad = max(0, (width - art_w) // 2)
    return [" " * pad + l for l in lines]


def write_header(path, lines):
    # Комментарии по-русски, сами строки — только \xdb..\xdc и пробелы
    # (чистый ASCII), чтобы компилятору было всё равно, в какой локали.
    with open(path, "w", encoding="utf-8") as f:
        f.write(
            "/* Файл сгенерирован tools/logo.py из assets/redcatoslogo.txt —\n"
            " * руками не править (править арт и пересобрать). Строки\n"
            " * логотипа: байты кодовой страницы 437 (§12.8), которую\n"
            " * рисует шрифт BIOS: █ — сплошь, ▀/▄ — половины клетки. */\n"
            "#ifndef REDCATOS_LOGO_H\n"
            "#define REDCATOS_LOGO_H\n\n"
            f"#define LOGO_ROWS {len(lines)}\n\n"
            "static const char *const logo_rows[LOGO_ROWS] = {\n")
        for line in lines:
            esc = "".join(f"\\x{ord(ch):02x}" if ch != " " else " "
                          for ch in line)
            f.write(f'    "{esc}",\n')
        f.write("};\n\n#endif /* REDCATOS_LOGO_H */\n")


def write_preview(path, lines, zoom=2):
    """Так логотип будет выглядеть на экране: светло-красный на чёрном."""
    from PIL import Image
    cell = (8, 16)
    cols = max(len(l) for l in lines)
    im = Image.new("RGB", (cols * cell[0] * zoom, len(lines) * cell[1] * zoom),
                   (0, 0, 0))
    px = im.load()
    red = (255, 87, 87)
    cw, ch = cell[0] * zoom, cell[1] * zoom
    for y, line in enumerate(lines):
        for x, gl in enumerate(line):
            fill = []
            if gl == CP437["block"]:
                fill = [(0, 0, cw, ch)]
            elif gl == CP437["up"]:
                fill = [(0, 0, cw, ch // 2)]
            elif gl == CP437["down"]:
                fill = [(0, ch // 2, cw, ch)]
            elif gl == SHADES[1]:
                fill = [(dx, dy, dx + 2, dy + 2) for dy in range(0, ch, 4)
                        for dx in range(0, cw, 4)]
            elif gl == SHADES[2]:
                fill = [(dx, dy, dx + 2, dy + 2) for dy in range(0, ch, 2)
                        for dx in range(cw) if (dx + dy) % 2 == 0]
            elif gl == SHADES[3]:
                fill = [(dx, dy, dx + 2, dy + 2) for dy in range(0, ch, 2)
                        for dx in range(cw) if not (dx % 2 and dy % 2)]
            for x0, y0, x1, y1 in fill:
                for yy in range(y * ch + y0, min(y * ch + y1, ch + y * ch)):
                    for xx in range(x * cw + x0, x * cw + x1):
                        px[xx, yy] = red
    im.save(path)


def main():
    ap = argparse.ArgumentParser(
        description=__doc__,
        formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--art", required=True, help="исходный пиксель-арт (█/пробел)")
    ap.add_argument("--rows", type=int, default=19,
                    help="во сколько СТРОК КЛЕТОК уместить (по умолчанию 19)")
    ap.add_argument("--mode", choices=("half", "blocks", "shades"),
                    default="half", help="полуклетки / клетки / шейдинг")
    ap.add_argument("--threshold", type=float, default=0.30,
                    help="какая доля занятых пикселей делает ячейку закрашенной")
    ap.add_argument("--aspect", type=float, default=0.5,
                    help="пропорция клетки среды, где арт смотрели: 0.5 = "
                         "текстовик/терминал/клетка VGA (бейдж круглый), "
                         "1.0 = картинка с квадратными пикселями")
    ap.add_argument("--center", type=int, default=80,
                    help="центрировать строки в эту ширину (0 — без центровки)")
    ap.add_argument("--header", help="куда записать C-заголовок")
    ap.add_argument("--preview", help="куда записать PNG-предпросмотр")
    a = ap.parse_args()

    art = load_art(a.art)
    cols = compute_cols(art, a.rows, a.aspect)   # колонок: форма ячейки
    units = a.rows * 2 if a.mode == "half" else a.rows   # ячеек по вертикали
    rs = ratios(art, units, cols)
    lines = to_lines(rs, a.mode, a.threshold)
    if a.center:
        lines = center_lines(lines, a.center)
    if a.header:
        write_header(a.header, lines)
    if a.preview:
        write_preview(a.preview, lines)
    if not a.header and not a.preview:
        print("\n".join(lines))


if __name__ == "__main__":
    main()
