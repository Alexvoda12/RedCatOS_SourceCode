#!/usr/bin/env python3
"""type.py — «печать» команд шелла в QEMU через HMP-монитор (sendkey).

Идея headless-теста Этапа 9: QEMU запускается с `-monitor stdio`, и этот
скрипт, подключённый к его stdin пайпом, превращает строки аргументов
в последовательность команд `sendkey`. Гостевая клавиатура (IRQ1) и шелл
не знают, что нажатия пришли не с клавиатуры: это ровно тот же поток
скан-кодов, что и в жизни. Вывод гостя идёт в `-serial file:test.log`,
который дальше проверяют grep'ы в Makefile.

Спецсимволы US-раскладки (это реальные имена клавиш QEMU):
    >   = shift-dot
    <   = shift-comma
    |   = shift-backslash
    пробел = spc, Enter = ret

Использование:
    python3 tools/type.py --wait 3 'echo hi | cat' '{up}{up}'
        --wait  N   — сколько секунд ждать загрузки до первой клавиши
        --delay N   — пауза между нажатиями, сек (эхо шелла успевает)
        --pause N   — пауза после Enter (команда успевает отработать)
        --final N   — пауза после последней команды перед `quit`

Спецтокены вида {up} отправляют клавишу целиком (стрелки истории шелла:
{up} {down} {left} {right}).

{wait N} — клавиша не шлётся, скрипт просто ждёт N секунд. Нужно после
команд, после которых шелл пересоздаётся (exit): init печатает логотип и
мотд, и если печатать в этот момент, гостевая клавиатура (очередь i8042)
не успевает и часть нажатий теряется — тест падает на «склеенных» строках.

{{ — литеральная фигурная скобка в печатаемом тексте (тело функции или
структуры в REPL интерпретатора C, §15); одинарная '}' печатается и так.

Токены ввода мыши (не ставят typed → Enter в конце строки НЕ шлётся,
ведь это не печать):
    {mmove}        — сдвиг мыши через HMP `mouse_move` (пакет движения);
    {mmove back}   — обратно: +40,+25 (возвращает курсор в исходную точку);
    {mov dx dy}    — произвольный сдвиг мыши тем же `mouse_move` (HMP);
    {ldown}        — ЛКМ зажата, {lup} — отпущена (QMP input-send-event,
                     нужен --qmp): так мышью ВЫДЕЛЯЮТ текст — зажатие
                     ставит якорь, движение тянет конец (docs §14.9);
    {rdown}/{rup}  — то же для ПКМ (контекстные меню, Этап 35);
    {shot ПУТЬ}    — снимок экрана: HMP `screendump ПУТЬ` (PPM);
    {wheel up}     — один щелчок колеса вверх через QMP input-send-event
    {wheel down}   — один щелчок вниз     (нужен --qmp с путём к сокету).
Прочие служебные:
    {wait N}       — пауза N секунд, Enter не шлётся;
    {ret}          — ровно один Enter, как отдельное нажатие: шелл по пустой
                     строке ничего не считает, а пустой пароль в login
                     вводится именно Enter'ом (досылочный Enter в конце
                     строки не шлётся — иначе вышло бы два);
    {noenter}      — не досылать Enter в конце этой строки: чистые нажатия
                     (PgUp/PgDn) не должны дёргать шелл — его ответ на пустую
                     строку печатает перевод строки и двигает экран (в тесте
                     со снимками это ломало сравнение кадров).
HMP `mouse_move dx dy dz` для колеса НЕ годится: QEMU шлёт dz осью REL_Z,
которую ps2-мышь не читает (в обработчике только X/Y) — колесо живёт
только в кнопочном пути wheel-up/wheel-down, как и настоящее колесо.

В конце шлётся `quit`: QEMU завершается сам, и make не ждёт таймаута.
Из-за этого type.py НЕ доказывает, что гость действительно выключился:
`quit` в любом случае закрыл бы машину. Для таких проверок есть
tools/power_check.py — он перевызывает emit_command() отсюда, но `quit`
не шлёт никогда.
"""
import sys
import time

# Символ → список клавиш QEMU (модификатор через дефис, как в ctrl-alt-d).
# Раскладка US: US-QWERTY, имена — X11-имена клавиш QEMU (см. `sendkey`).
# Кавычка, слэш, скобки и знаки препинания нужны для команд вроде
# `echo -e 'a\tb'` и `reboot --help`: без них скрипт падал бы на
# «нет клавиши для символа», не дойдя до гостя.
KEYMAP = {
    " ": ["spc"],
    ">": ["shift-dot"],
    "<": ["shift-comma"],
    "|": ["shift-backslash"],
    "/": ["slash"],
    "-": ["minus"],
    ".": ["dot"],
    ",": ["comma"],
    "=": ["equal"],
    ";": ["semicolon"],
    "'": ["apostrophe"],
    "_": ["shift-minus"],
    "\\": ["backslash"],          # и обратный слэш — escape'ы echo -e
    '"': ["shift-apostrophe"],
    ":": ["shift-semicolon"],
    "?": ["shift-slash"],
    "+": ["shift-equal"],
    "!": ["shift-1"],
    "@": ["shift-2"],
    "#": ["shift-3"],
    "$": ["shift-4"],
    "%": ["shift-5"],
    "^": ["shift-6"],
    "&": ["shift-7"],
    "*": ["shift-8"],
    "(": ["shift-9"],
    ")": ["shift-0"],
    "[": ["bracket_left"],
    "]": ["bracket_right"],
    "{": ["shift-bracket_left"],
    "}": ["shift-bracket_right"],
    # Имена клавиш QEMU (QKeyCode) — с подчёркиванием: «bracketleft»
    # даёт «invalid parameter» и символ молча не набирается (QEMU 11).
    "`": ["grave_accent"],
    "~": ["shift-grave_accent"],
}

# Спецтокены {имя} — клавиши, не являющиеся символами (стрелки и т.п.).
SPECIAL = {
    "up": "up",
    "down": "down",
    "left": "left",
    "right": "right",
    "tab": "tab",
    "esc": "esc",
    "pgup": "pgup",            # прокрутка истории консоли (docs §14)
    "pgdn": "pgdn",
    "ret": "ret",              # один Enter (пустой пароль в login, см. док.)
    "bs": "backspace",         # Backspace: sh правит строку тройкой \b \b,
                               # gui-тест стирает набранное (Этап 33)
    # Ctrl+буква: QEMU sendkey разбирает «модификатор через дефис».
    # ctrl-c/ctrl-v — в КОНСОЛИ сочетания ядра (выделение/копипаст,
    # docs §14.9); в GUI (экран заморожен, Этап 32) ядро пропускает байты
    # как данные в /bin/gui — тот решает по выделению СВОЕГО терминала.
    # остальные — из шелла удалены (§12.x): тесты ловят регрессию.
    "ctrl-a": "ctrl-a",
    "ctrl-c": "ctrl-c",
    "ctrl-d": "ctrl-d",
    "ctrl-r": "ctrl-r",        # vim: redo (Этап 37)
    "ctrl-e": "ctrl-e",
    "ctrl-k": "ctrl-k",
    "ctrl-l": "ctrl-l",
    "ctrl-n": "ctrl-n",        # блокнот GUI: новый документ (Этап 36)
    "ctrl-o": "ctrl-o",        # блокнот GUI: открыть
    "ctrl-s": "ctrl-s",        # блокнот GUI: сохранить (Этап 35)
    "ctrl-u": "ctrl-u",
    "ctrl-v": "ctrl-v",
    "ctrl-w": "ctrl-w",
    "ctrl-x": "ctrl-x",        # блокнот GUI: вырезать (Этап 36)
    "ctrl-z": "ctrl-z",        # блокнот GUI: отменить
    "home": "home",            # блокнот GUI: Home/End/PgUp/PgDn/Delete
    "end": "end",
    "del": "delete",
    "shift-left": "shift-left",
    "shift-right": "shift-right",
    "shift-up": "shift-up",
    "shift-down": "shift-down",
    "shift-home": "shift-home",
    "shift-end": "shift-end",
    "ctrl-home": "ctrl-home",  # блокнот GUI: начало/конец документа
    "ctrl-end": "ctrl-end",
    "ctrl-left": "ctrl-left",  # блокнот GUI: по словам
    "ctrl-right": "ctrl-right",
    # Этап 39: русская раскладка. GUI/kbd.c переключает её по Alt+Shift,
    # пока экран заморожен под /bin/gui. sendkey отправляет обе клавиши
    # одним сочетанием; отпускание обрабатывается штатно.
    "alt-shift": "alt-shift",
    # Этап 35: оконные сочетания. Уходят в гостя обычными sendkey;
    # пока экран заморожен под /bin/gui, kbd.c кодирует их «ключами» выше
    # ASCII (0x84/0x85) — TTY модификаторов не знает. В текстовой консоли
    # поведение прежнее: это обычные Tab и Esc.
    "alt-tab": "alt-tab",
    "ctrl-esc": "ctrl-esc",
}


def keys_for(ch):
    """Клавиши для одного символа (раскладка US, без Shift для цифр)."""
    if ch in KEYMAP:
        return KEYMAP[ch]
    if ch.isalpha() and ch.islower():
        return [ch]
    if ch.isalpha():                      # заглавная = Shift + буква
        return ["shift-" + ch.lower()]
    if ch.isdigit():
        return [ch]
    sys.stderr.write(f"type.py: нет клавиши для символа {ch!r}\n")
    sys.exit(2)


def send(cmd):
    print(cmd, flush=True)


def wheel_click(path, button):
    """Один щелчок колеса через QMP input-send-event (кнопка wheel-up/down).

    Сокет живёт у QEMU (флаг -qmp unix:...,server=on,wait=off); соединение
    держим только на время одного щелчка — так проще и надёжнее, чем
    держать открытый QMP на протяжении всего теста.
    """
    import json
    import socket

    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    s.connect(path)
    f = s.makefile("rwb")
    f.readline()                                  # приветствие QMP
    f.write(b'{"execute":"qmp_capabilities"}\n')
    f.flush()
    f.readline()
    for down in (True, False):                    # нажатие и отпускание
        ev = {"execute": "input-send-event",
              "arguments": {"events": [
                  {"type": "btn",
                   "data": {"down": down, "button": button}}]}}
        f.write((json.dumps(ev) + "\n").encode())
        f.flush()
        rep = json.loads(f.readline())
        if "error" in rep:
            sys.stderr.write(f"type.py: QMP {button}: {rep['error']}\n")
            sys.exit(2)
        time.sleep(0.15)
    s.close()


def btn_event(path, button, down):
    """ОДНО событие кнопки мыши (нажатие ИЛИ отпускание) через QMP.

    Отличие от wheel_click: там пара down+up для щелчка, здесь — ровно
    половина: {ldown} держит ЛКМ зажатой между токенами, {lup} отпускает
    (так мышью выделяют текст, docs §14.9). Соединение, как и там, живёт
    только на время одного события.
    """
    import json
    import socket

    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    s.connect(path)
    f = s.makefile("rwb")
    f.readline()                                  # приветствие QMP
    f.write(b'{"execute":"qmp_capabilities"}\n')
    f.flush()
    f.readline()
    ev = {"execute": "input-send-event",
          "arguments": {"events": [
              {"type": "btn", "data": {"down": down, "button": button}}]}}
    f.write((json.dumps(ev) + "\n").encode())
    f.flush()
    rep = json.loads(f.readline())
    if "error" in rep:
        sys.stderr.write(f"type.py: QMP {button}: {rep['error']}\n")
        sys.exit(2)
    s.close()


def emit_command(cmd, opts, write=None):
    """«Печатает» одну строку команды в гостя и жмёт Enter.

    Символы разворачиваются в клавиши QEMU (keys_for), спецтокены вида
    {up} — в клавишу целиком, {wait N} — в паузу без нажатия. Если в строке
    не было ни одной клавиши или задан {noenter}, Enter не шлётся: пустая
    строка не должна дёргать шелл.

    write — куда слать команды монитора (по умолчанию stdout, т.е. stdin
    QEMU, запущенного с `-monitor stdio`). Нужен инструменту, который
    печатает в уже запущенную машину сам: tools/power_check.py переопределяет
    write на stdin своего дочернего QEMU, чтобы не плодить копию раскладки.
    """
    out = send if write is None else write
    i = 0
    typed = False                       # была ли в этой строке хоть одна клавиша
    noenter = False                     # {noenter} — не досылать Enter
    while i < len(cmd):
        if cmd[i] == "{" and i + 1 < len(cmd) and cmd[i + 1] == "{":
            # {{ — литеральная '{' в печатаемом тексте (определения структур
            # и функций в REPL cc). Одинарная '}' и так печатается как клавиша.
            out("sendkey shift-bracket_left")
            time.sleep(opts["--delay"])
            typed = True
            i += 2
            continue
        if cmd[i] == "{":                # спецтокен: {up}, {wait N} и т.п.
            j = cmd.find("}", i)
            if j < 0:
                sys.stderr.write(f"type.py: незакрытый токен в {cmd!r}\n")
                sys.exit(2)
            name = cmd[i + 1:j]
            if name.startswith("wait "):     # {wait N} — пауза без клавиш
                time.sleep(float(name[5:]))
                i = j + 1
                continue
            if name == "noenter":           # {noenter} — Enter в конце не нужен
                noenter = True
                i = j + 1
                continue
            if name == "mmove":              # сдвиг мыши (не печать!)
                out("mouse_move -40 -25")
                time.sleep(opts["--delay"])
                i = j + 1
                continue
            if name == "mmove back":         # обратно в исходную точку
                out("mouse_move 40 25")
                time.sleep(opts["--delay"])
                i = j + 1
                continue
            if name.startswith("shot "):      # снимок экрана (не печать!)
                out("screendump " + name[5:])
                time.sleep(opts["--delay"])
                i = j + 1
                continue
            if name in ("wheel up", "wheel down"):   # щелчок колеса
                if not opts.get("--qmp"):
                    sys.stderr.write(
                        "type.py: {wheel} требует --qmp <путь к сокету>\n")
                    sys.exit(2)
                wheel_click(opts["--qmp"],
                            "wheel-up" if name == "wheel up" else "wheel-down")
                i = j + 1
                continue
            if name in ("ldown", "lup", "rdown", "rup"):  # ЛКМ/ПКМ
                if not opts.get("--qmp"):
                    sys.stderr.write(
                        "type.py: {ldown}/{lup}/{rdown}/{rup} требуют --qmp <путь к сокету>\n")
                    sys.exit(2)
                btn = "left" if name[0] == "l" else "right"
                btn_event(opts["--qmp"], btn, name.endswith("down"))
                time.sleep(opts["--delay"])
                i = j + 1
                continue
            if name.startswith("mov "):          # произвольный сдвиг мыши
                parts = name[4:].split()
                if len(parts) != 2:
                    sys.stderr.write(f"type.py: неправильный токен {{{name}}}\n")
                    sys.exit(2)
                out(f"mouse_move {parts[0]} {parts[1]}")
                time.sleep(opts["--delay"])
                i = j + 1
                continue
            if name not in SPECIAL:
                sys.stderr.write(f"type.py: неизвестный токен {{{name}}}\n")
                sys.exit(2)
            out(f"sendkey {SPECIAL[name]}")
            time.sleep(opts["--delay"])
            # Alt+Tab/Ctrl+Esc/Alt+Shift — команды окну/раскладке, а не
            # печать: досылочный Enter в конце строки не должен уходить
            # в только что выбранное окно или дробить набираемую команду.
            if name not in ("alt-tab", "ctrl-esc", "alt-shift"):
                typed = True
            if name == "ret":
                noenter = True   # {ret} и есть Enter — второй не нужен
            i = j + 1
            continue
        for key in keys_for(cmd[i]):
            out(f"sendkey {key}")
            time.sleep(opts["--delay"])
            typed = True
        i += 1
    if typed and not noenter:      # Enter досылается только «печатным» строкам
        out("sendkey ret")
        time.sleep(opts["--pause"])


def main():
    args = sys.argv[1:]
    opts = {"--wait": 3.0, "--delay": 0.03, "--pause": 0.30, "--final": 2.0,
            "--qmp": None}                    # строковая опция (путь к QMP)
    commands = []
    i = 0
    while i < len(args):
        if args[i] == "--qmp" and i + 1 < len(args):
            opts["--qmp"] = args[i + 1]
            i += 2
        elif args[i] in opts and i + 1 < len(args):
            opts[args[i]] = float(args[i + 1])
            i += 2
        else:
            commands.append(args[i])
            i += 1

    if not commands:
        sys.stderr.write("type.py: не задано ни одной команды\n")
        sys.exit(2)

    time.sleep(opts["--wait"])             # ждём загрузку до приглашения

    for cmd in commands:
        emit_command(cmd, opts)

    time.sleep(opts["--final"])            # последняя команда должна успеть
    send("quit")


if __name__ == "__main__":
    main()
