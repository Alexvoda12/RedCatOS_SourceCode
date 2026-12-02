#!/usr/bin/env python3
"""txt2h.py — превратить текстовый файл (ASCII-арт) в C-заголовок.

Зачем: арт должен попасть в бинарник байт-в-байт, но править его в C-коде
неудобно, а держать в репозитории «текст + его копия в виде строк» — источник
рассинхрона. Поэтому арт лежит обычным файлом (assets/*.txt), а заголовок
генерируется при сборке: поправили текст — пересобралось само.

Что гарантирует генератор (и ради чего он написан так, а не «в две строки»):

  * ни один байт не меняется: никаких strip(), фильтрации пустых строк,
    табов и перевода кодировки — каждая строка файла становится строкой
    массива ровно с теми же байтами;
  * байты >= 0x80 и управляющие пишутся в C восьмеричным литералом \\NNN
    (три цифры — максимум, поэтому следующая цифра не «прилипнет» к escape;
    \\xNN такой гарантии не даёт: "\\xE3abc" компилятор прочитает как один
    символ \\xE3a). Это важно для UTF-8: три байта ＞ уходят в ядро как есть;
  * завершающий перевод строки в конце файла — это разделитель строк, а не
    содержимое, он не создаёт лишнюю «пустую» строку.

Использование:
    python3 tools/txt2h.py --name cat --out build/cat.h assets/cat.txt

Выдаёт заголовок вида:
    #define CAT_ROWS 9
    static const char *const cat_rows[CAT_ROWS] = { "...", ... };
"""
import argparse
import sys


def c_string(data: bytes) -> str:
    """Одна строка файла → C-литерал с сохранением всех байт."""
    out = []
    for b in data:
        if b == 0x22:                     # '"' иначе закроет литерал
            out.append('\\"')
        elif b == 0x5c:                   # '\' начал бы escape
            out.append('\\\\')
        elif b < 0x20 or b >= 0x7f:       # управляющие и все не-ASCII
            out.append('\\%03o' % b)      # 3 цифры => escape самодостаточен
        else:
            out.append(chr(b))
    return '"' + ''.join(out) + '"'


def split_lines(data: bytes):
    """Разбить на строки, не теряя и не добавляя байт.

    b'\\n' в конце файла — разделитель последней строки, а не девятая
    пустая строка; если его нет (файл без перевода строки), это тоже ок.
    """
    lines = data.split(b'\n')
    if lines and lines[-1] == b'':
        lines.pop()
    return lines


def main():
    ap = argparse.ArgumentParser(description='текстовый арт → C-заголовок')
    ap.add_argument('input', help='файл с артом (как есть, байт-в-байт)')
    ap.add_argument('--out', required=True, help='куда записать .h')
    ap.add_argument('--name', default='art',
                    help='имя: даёт NAME_ROWS и name_rows[] (по умолчанию art)')
    a = ap.parse_args()

    try:
        with open(a.input, 'rb') as f:
            data = f.read()
    except OSError as e:
        sys.stderr.write(f'txt2h.py: {e}\n')
        return 2

    lines = split_lines(data)
    if not lines:
        sys.stderr.write(f'txt2h.py: {a.input} пуст\n')
        return 2

    name = a.name
    rows_macro = name.upper() + '_ROWS'

    body = ',\n'.join('    ' + c_string(l) for l in lines)
    text = (
        f'/* Сгенерировано tools/txt2h.py из {a.input} — НЕ РЕДАКТИРОВАТЬ.\n'
        f' * Исходник — обычный текстовый файл; править его, а не этот .h.\n'
        f' * Байты строк сохранены точно, не-ASCII (если встретится) уходит\n'
        f' * в \\NNN: {len(lines)} строк, самая длинная — '
        f'{max(len(l) for l in lines)} байт. */\n'
        f'#ifndef {name.upper()}_H\n'
        f'#define {name.upper()}_H\n\n'
        f'#define {rows_macro} {len(lines)}\n\n'
        f'static const char *const {name}_rows[{rows_macro}] = {{\n'
        f'{body}\n'
        f'}};\n\n'
        f'#endif /* {name.upper()}_H */\n'
    )

    # Кодировка файла — utf-8 (в комментариях по-русски); сами строки арта
    # уже чистый ASCII, потому что байты >= 0x80 ушли в \NNN.
    with open(a.out, 'w', encoding='utf-8') as f:
        f.write(text)
    return 0


if __name__ == '__main__':
    sys.exit(main())
