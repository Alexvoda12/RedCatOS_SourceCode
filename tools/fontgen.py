#!/usr/bin/env python3
"""fontgen.py — генератор битмапного шрифта для графической консоли RedCatOS.

Уровень 2 (графический режим VBE) лишает нас аппаратного шрифта BIOS: текста
больше нет, есть только пиксели — значит, шрифт ядро должно тащить с собой.
Этот скрипт собирает его в build/font_data.h:

    1. Латиница 0x20..0x7E и Latin-1 0xA0..0xFF — моноширинный TTF,
       узкая клетка 8×16, базовая линия по метрикам шрифта.
    2. Блочные символы (█▀▄▌▐░▒▓) — не растеризуются, а выписываются
       вручную: это ровно те байты CP437, которыми набран пиксель-логотип
       assets/redcatoslogo.txt (0xDB/0xDF/0xDC), только в Unicode.
    3. Все не-ASCII символы, найденные в assets/*.txt (кот!), — из
       шрифта с кана/CJK, широкая клетка 16×16 (2 экранные клетки).
       Набор берётся из самих артов: поправили арт — пересобрали шрифт.
    4. Таблица CP437→Unicode (байты 0x80..0xFF) — чтобы старые арты
       в CP437 и свежие в UTF-8 жили в одном драйвере.

Кодировка результата: строки глифа — по 16 байт, старший бит = левый
пиксель (как в классических шрифтах PC); rows[y][1] используется только
у широких глифов (пиксели 8..15).

Использование:
    python3 tools/fontgen.py --header build/font_data.h
    python3 tools/fontgen.py --preview '＞フミ'   # посмотреть глифы в ASCII
"""
import argparse
import glob
import os
import sys
import unicodedata

from PIL import Image, ImageDraw, ImageFont

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

CELL_H = 16          # высота клетки в пикселях (как в текстовом режиме VGA)
NARROW = 8           # узкий глиф: 8×16, одна экранные клетка
WIDE = 16            # широкий глиф: 16×16, две экранные клетки
THRESH = 100         # антисгезия: ярче — пиксель включён

# Система может лежать в разных путях; главное — моноширинный латинский
# шрифт и шрифт с кана/иероглифами. Переопределяется по переменным
# окружения FONTGEN_MONO / FONTGEN_CJK.
MONO_PATHS = [
    "/usr/share/fonts/liberation/LiberationMono-Regular.ttf",
    "/usr/share/fonts/dejavu/DejaVuSansMono.ttf",
    "/usr/share/fonts/TTF/DejaVuSansMono.ttf",
    "/usr/share/fonts/truetype/dejavu/DejaVuSansMono.ttf",
]
CJK_PATHS = [
    "/usr/share/fonts/noto-cjk/NotoSansCJK-Regular.ttc",
    "/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc",
    "/usr/share/fonts/truetype/noto/NotoSansCJKjp-Regular.otf",
]

ASCII_START, ASCII_END = 0x20, 0x7E     # обычный ASCII
LATIN1_START, LATIN1_END = 0xA0, 0xFF   # Latin-1 Supplement

# Кириллица (Этап 27, GUI на русском): основной блок А..я (0x410..0x44F) плюс
# Ё/ё (0x401/0x451) — они не входят в блок, но в русском тексте обязательны.
# Все узкие (East Asian Width = "N"), берутся из моноширинного шрифта, что и
# латиница — встают на ту же базовую линию. Диапазон жёсткий, а не «из артов»:
# GUI печатает русские строки из кода, они не лежат в assets/*.txt.
CYR_EXTRA = (0x401, 0x451)               # Ё, ё
CYR_START, CYR_END = 0x410, 0x44F       # А..я

# Блоки — синтезируются кодом, без шрифта: это «полуклетки» пиксель-арта.
BLOCKS = (0x2580, 0x2584, 0x2588, 0x258C, 0x2590, 0x2591, 0x2592, 0x2593)

# Незанятый PUA-код: растровый образ для него = .notdef выбранного шрифта,
# с ним сравниваем глиф, чтобы узнать, есть ли символ в шрифте.
NOTDEF_CH = "\ue010"


def find_font(paths, env_key, what):
    """Первый существующий шрифт; понятная ошибка, если ничего нет."""
    p = os.environ.get(env_key)
    if p:
        paths = [p] + paths
    for p in paths:
        if os.path.exists(p):
            return p
    sys.exit(f"fontgen: не найден шрифт для {what} "
             f"(переменная окружения {env_key} или один из: {', '.join(paths)})")


def to_rows(img, width):
    """Пиксельная картинка → 16 пар байт (по 2 байта на строку клетки)."""
    rows = []
    for y in range(CELL_H):
        b0 = b1 = 0
        for x in range(width):
            if img.getpixel((x, y)) > THRESH:
                if x < 8:
                    b0 |= 0x80 >> x
                else:
                    b1 |= 0x80 >> (x - 8)
        rows.append((b0, b1))
    return rows


def render_baseline(font, ch, width):
    """Латиница: глиф ставится по базовой линии, чтобы буквы стояли ровно."""
    img = Image.new("L", (width, CELL_H), 0)
    ImageDraw.Draw(img).text((0, 0), ch, font=font, fill=255)
    return to_rows(img, width)


def render_inked(font, ch, width):
    """Кана/CJK: глиф центрируется по своей «краске» — у восточных шрифтов
    метрики заданы на эм-квадрат, а не на базовую линию, и по метрикам
    он уехал бы за нижнюю границу клетки."""
    probe = ImageDraw.Draw(Image.new("L", (1, 1)))
    bb = probe.textbbox((0, 0), ch, font=font)
    img = Image.new("L", (width, CELL_H), 0)
    w, h = bb[2] - bb[0], bb[3] - bb[1]
    if w > 0 and h > 0:
        x = (width - w) // 2 - bb[0]
        y = (CELL_H - h) // 2 - bb[1]
        ImageDraw.Draw(img).text((x, y), ch, font=font, fill=255)
    return to_rows(img, width)


def _ink(font, ch):
    """Растровый образ символа в пустой картинке (для сравнения глифов)."""
    img = Image.new("L", (32, 32), 0)
    ImageDraw.Draw(img).text((0, 0), ch, font=font, fill=255)
    return img.tobytes()


def glyph_missing(font, ch):
    """True, если символа нет в шрифте: рисуется ровно .notdef.

    Пробельные символы — отдельный случай: пустой рисунок и есть их
    «правильный» рисунок, поэтому их не проверяем, а просто оставляем
    пустыми (для пробела глиф не нужен, но ширина клетки нужна)."""
    if ch.isspace():
        return False
    try:
        return _ink(font, ch) == _ink(font, NOTDEF_CH)
    except Exception:
        return True


def block_rows(cp):
    """Блочные символы: паттерн из «классики» текстового режима PC.

    Здесь удобно держать их в виде кода, а не растеризовать шрифтом:
    залитая клетка — это вовсе не глиф, а заливка, а полуклетка █/▀/▄
    должна лечь ровно в те же 8 пикселей, что и в текстовом режиме."""
    full = [(0xFF, 0x00)] * CELL_H
    if cp == 0x2588:                                   # █ верхняя+нижняя
        return full
    if cp == 0x2580:                                   # ▀ верхняя половина
        return [(0xFF, 0x00)] * (CELL_H // 2) + [(0, 0)] * (CELL_H // 2)
    if cp == 0x2584:                                   # ▄ нижняя половина
        return [(0, 0)] * (CELL_H // 2) + [(0xFF, 0x00)] * (CELL_H // 2)
    if cp == 0x258C:                                   # ▌ левые 4 пикселя
        return [(0xF0, 0x00)] * CELL_H
    if cp == 0x2590:                                   # ▐ правые 4 пикселя
        return [(0x0F, 0x00)] * CELL_H
    # Затенения: повторяющийся паттерн, как в шрифте VGA (25/50/75%).
    shade = {0x2591: (0x44, 0x11), 0x2592: (0xAA, 0x55),
             0x2593: (0xBB, 0xEE)}[cp]
    return [(shade[0], 0x00) if y % 4 in (0, 2) else (shade[1], 0x00)
            for y in range(CELL_H)]


def fallback_rows(width):
    """Рамка 1 пиксель — рисуется, если символа нет ни в шрифте, ни в арте."""
    if width == WIDE:
        return [(0xFF, 0xFF)] + [(0x80, 0x01)] * 14 + [(0xFF, 0xFF)]
    return ([(0x00, 0x00), (0x7E, 0x00)] + [(0x42, 0x00)] * 10
            + [(0x7E, 0x00), (0x00, 0x00), (0x00, 0x00), (0x00, 0x00)])


def needed_from_assets(assets_dir):
    """Все не-ASCII символы из артов: шрифт собирается под реальные тексты.

    Байты CP437 (0xDB и т.п.) в UTF-8 не декодируются — их и не надо: они
    обслуживаются таблицей cp437 и синтезированными блоками."""
    cps = set()
    for path in sorted(glob.glob(os.path.join(assets_dir, "*.txt"))):
        with open(path, "rb") as f:
            text = f.read().decode("utf-8", errors="ignore")
        for ch in text:
            if ord(ch) > 127:
                cps.add(ord(ch))
    return cps


def width_of(cp):
    """W/F (широкие/полнозаполненные) = 2 клетки, всё остальное = 1.

    Ровно та же классификация, что у Unicode East Asian Width, — по ней же
    в текстовых терминалах решается, сколько колонок занимает символ."""
    return WIDE if unicodedata.east_asian_width(chr(cp)) in ("W", "F") else NARROW


def cp437_table():
    """Байты 0x80..0xFF → Unicode. Берём из кодека CP437 хоста: таблицу
    знает он, а нам важен только результат — чтобы арты старых времён
    (CP437) и новые (UTF-8) показывались одним драйвером."""
    return [ord(bytes([b]).decode("cp437")) for b in range(0x80, 0x100)]


def build_glyphs(mono_path, cjk_path):
    """Список {cp, width, rows} для всех нужных кодовых точек."""
    mono = ImageFont.truetype(mono_path, 13)      # 13px: 8 клетка, 16 строк
    cjk = ImageFont.truetype(cjk_path, 16)
    asc, desc = mono.getmetrics()
    yoff = (CELL_H - (asc + desc)) // 2           # глифы по центру клетки

    glyphs = []
    misses = []

    # 1. Латиница (ASCII + Latin-1) — узкие, по базовой линии.
    for cp in list(range(ASCII_START, ASCII_END + 1)) + \
             list(range(LATIN1_START, LATIN1_END + 1)):
        ch = chr(cp)
        if glyph_missing(mono, ch):
            misses.append(cp)
            continue
        glyphs.append({"cp": cp, "width": NARROW,
                       "rows": render_baseline(mono, ch, NARROW)})

    # 1b. Кириллица (Этап 27): русский интерфейс GUI. Тот же моноширинный
    #     шрифт и та же базовая линия, что и у латиницы, — «Привет» и «Hello»
    #     стоят ровно. Ё/ё добавлены отдельно, их нет в блоке 0x410..0x44F.
    for cp in sorted(set(range(CYR_START, CYR_END + 1)) | set(CYR_EXTRA)):
        ch = chr(cp)
        if glyph_missing(mono, ch):
            misses.append(cp)
            continue
        glyphs.append({"cp": cp, "width": NARROW,
                       "rows": render_baseline(mono, ch, NARROW)})

    # 2. Блоки — синтез, шрифт не нужен.
    for cp in BLOCKS:
        glyphs.append({"cp": cp, "width": NARROW, "rows": block_rows(cp)})

    # 3. Символы из артов (кот и всё, что пользователь туда положит).
    #    Узкие берём из того же моноширинного шрифта, что и латиницу, —
    #    тогда кириллица в комментариях артов встаёт на ту же базовую
    #    линию; широкие (кана, иероглифы) — из восточного шрифта.
    for cp in sorted(needed_from_assets(os.path.join(ROOT, "assets"))):
        ch = chr(cp)
        width = width_of(cp)
        if width == NARROW and not glyph_missing(mono, ch):
            glyphs.append({"cp": cp, "width": width,
                           "rows": render_baseline(mono, ch, width)})
            continue
        if glyph_missing(cjk, ch):
            misses.append(cp)
            glyphs.append({"cp": cp, "width": width,
                           "rows": fallback_rows(width)})
            continue
        glyphs.append({"cp": cp, "width": width,
                       "rows": render_inked(cjk, ch, width)})

    glyphs.sort(key=lambda g: g["cp"])
    return glyphs, misses


def preview(glyphs, chars):
    """Показать глифы в терминале: # — пиксель, по одной строке на клетку."""
    want = [ord(c) for c in chars] if chars else \
        [g["cp"] for g in glyphs if g["width"] == WIDE]
    for cp in want:
        g = next((g for g in glyphs if g["cp"] == cp), None)
        if g is None:
            print(f"U+{cp:04X} {chr(cp)} — не входит в набор")
            continue
        print(f"U+{g['cp']:04X} {chr(g['cp'])}  ({g['width']}px "
              f"= {g['width'] // 8} клетки)")
        for (b0, b1) in g["rows"]:
            bits = (f"{b0:08b}"[:g["width"]] if g["width"] == NARROW
                    else f"{b0:08b}{b1:08b}"[:g["width"]])
            print("  " + "".join("#" if c == "1" else "." for c in bits))
        print()


def emit_header(path, glyphs, cp437):
    """Записать build/font_data.h (включается только из kernel/drivers/font.c)."""
    out = []
    out.append("/* font_data.h — АВТО-ГЕНЕРАЦИЯ: tools/fontgen.py, руками не править.")
    out.append(" *")
    out.append(" * Глиф: { кодовая точка, ширина в ПИКСЕЛЯХ, 16 пар байт } —")
    out.append(" * по паре байт на строку клетки, старший бит = левый пиксель.")
    out.append(" * Ширина 8 = 1 клетка, 16 = 2 клетки (широкие: кана, иероглифы).")
    out.append(" */")
    out.append('#include "font.h"')
    out.append("")
    out.append("static const struct font_glyph font_table[] = {")
    for g in glyphs:
        # Пара байт на строку заключается в СВОИ скобки ({ 0x00, 0x00 },):
        # rows объявлен как uint8[16][2], и без вложенных скобок gcc сыплет
        # -Wmissing-braces (предупреждений в сборке быть не должно).
        out.append("    { 0x%04Xu, %d, {" % (g["cp"], g["width"]))
        for i in range(0, 16, 4):
            out.append("        " + ", ".join(
                "{ 0x%02X, 0x%02X }" % g["rows"][r] for r in range(i, i + 4))
                + ",")
        out.append("    } },")
    out.append("};")
    out.append("")
    out.append("/* CP437 (байты 0x80..0xFF) → Unicode: старые арты в кодовой")
    out.append(" * странице IBM и свежие в UTF-8 живут в одном драйвере. */")
    out.append("static const uint16_t font_cp437_high[128] = {")
    for i in range(0, 128, 8):
        out.append("    " + ", ".join("0x%04X" % v
                                      for v in cp437[i:i + 8]) + ",")
    out.append("};")
    out.append("")
    out.append("#define FONT_TABLE_COUNT (sizeof(font_table) / sizeof(font_table[0]))")
    out.append("")
    with open(path, "w") as f:
        f.write("\n".join(out))


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--header", help="куда записать C-заголовок с глифами")
    ap.add_argument("--preview", nargs="?", const="", metavar="СТРОКА",
                    help="показать глифы в терминале (без строки — все широкие)")
    args = ap.parse_args()

    mono = find_font(MONO_PATHS, "FONTGEN_MONO", "латиницы")
    cjk = find_font(CJK_PATHS, "FONTGEN_CJK", "кана/CJK")

    glyphs, misses = build_glyphs(mono, cjk)
    wide = sum(1 for g in glyphs if g["width"] == WIDE)
    print(f"fontgen: {len(glyphs)} глифов ({wide} широких) из {os.path.basename(mono)}"
          f" + {os.path.basename(cjk)}", file=sys.stderr)
    if misses:
        print("fontgen: символы отсутствуют в шрифте (рисуем рамку): "
              + " ".join("U+%04X" % c for c in misses), file=sys.stderr)

    if args.preview is not None:
        preview(glyphs, args.preview)
    if args.header:
        emit_header(args.header, glyphs, cp437_table())
        print(f"fontgen: {args.header} записан", file=sys.stderr)


if __name__ == "__main__":
    main()
