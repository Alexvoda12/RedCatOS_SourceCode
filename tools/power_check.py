#!/usr/bin/env python3
"""power_check.py — доказывает, что машина делает ровно то, что ей велено:
выключается САМА или, наоборот, остаётся работающей.

Почему не type.py. Он всегда заканчивает прогон командой `quit`, поэтому
обычный прогон НЕ доказывает выключение: QEMU завершается по `quit` от
теста даже тогда, когда гостевый `poweroff` завис бы вечно — и «зависшая»
машина в логе выглядит успешно (ровно так и прятался баг с ACPI: лог
обрывался на строке «ACPI power-off», а QEMU на самом деле не уходил).
Здесь `quit` не шлётся вообще: выйти сам QEMU может только по велению
гостя (или по нашему `quit`, но уже после того, как проверка дала результат).

Два режима:
    --expect off    (по умолчанию) QEMU обязан завершиться сам — так
                    проверяются poweroff и «выключить»;
    --expect stay   QEMU обязан дожить до конца — так проверяются halt и
                    reboot: ОС останавливается или перезагружается, но
                    машину никто не выключает.

Печать команд выполняется раскладкой type.py (emit_command), чтобы два
инструмента не разъезжались в интерпретации команд.

Пример:
    python3 tools/power_check.py --log build/poweroff.log --timeout 25 \\
        --require "reboot: power off requested by pid" \\
        --require "power: ACPI power-off via port" \\
        --forbid  "shutdown ports ignored" \\
        --cmd poweroff

Код выхода: 0 — все проверки прошли, 1 — есть замечания (они печатаются).
"""
import argparse
import os
import subprocess
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import type as typemod           # tools/type.py: emit_command + раскладка US

SETTLE = 2.0    # пауза после «все требования выполнены» в режиме stay:
                # успеть заметить, что система тут же угасла


def parse_args():
    p = argparse.ArgumentParser(
        description="Проверка питания: машина выключается сама или живёт.",
        formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("--log", required=True,
                   help="серийный лог гостя (тот же путь, что -serial file:)")
    p.add_argument("--qemu", default=os.environ.get("QEMU", "qemu-system-i386"),
                   help="бинарник QEMU (по умолчанию $QEMU или qemu-system-i386)")
    p.add_argument("--mem", default=os.environ.get("QEMU_MEM", "128M"),
                   help="память гостя (по умолчанию $QEMU_MEM)")
    p.add_argument("--disk", default="disk.img",
                   help="образ диска для загрузки (по умолчанию disk.img)")
    p.add_argument("--iso", default=None,
                   help="грузиться с этого ISO вместо диска (El Torito)")
    p.add_argument("--wait", type=float, default=3.0,
                   help="ждать загрузку до первой клавиши, с (по умолчанию 3)")
    p.add_argument("--timeout", type=float, default=30.0,
                   help="общий бюджет времени на весь прогон, с")
    p.add_argument("--expect", choices=("off", "stay"), default="off",
                   help="off — QEMU выключается сам; stay — доживает до конца")
    p.add_argument("--require", action="append", default=[], metavar="TEXT",
                   help="без этой строки в логе тест не пройден (можно "
                        "повторять; строка ищется буквально, как в grep -F)")
    p.add_argument("--require-count", action="append", default=[],
                   nargs=2, metavar=("TEXT", "N"),
                   help="строка обязана встретиться не менее N раз")
    p.add_argument("--forbid", action="append", default=[], metavar="TEXT",
                   help="строки с таким видом в логе быть не должно")
    p.add_argument("--cmd", action="append", default=[], required=True,
                   dest="cmds", metavar="COMMAND",
                   help="команда шелла гостя (можно повторять)")
    p.add_argument("--mon-log", default=None,
                   help="куда писать вывод монитора QEMU (по умолчанию ЛОГ.mon)")
    p.add_argument("--quiet", action="store_true",
                   help="печатать только итог")
    return p.parse_args()


def build_qemu(a):
    """Команда запуска: та же схема, что и в целях test/test-power Makefile
    (без окна, серийный лог в файл, монитор на stdin — туда и шлём sendkey)."""
    args = [a.qemu, "-m", a.mem, "-display", "none",
            "-serial", "file:" + a.log, "-monitor", "stdio"]
    if a.iso:
        args += ["-drive", "file=%s,media=cdrom,if=ide" % a.iso, "-boot", "d"]
    else:
        args += ["-drive", "format=raw,file=%s,if=ide" % a.disk]
    return args


def read_log(path):
    try:
        with open(path, "r", errors="replace") as f:
            return f.read()
    except OSError:
        return ""


def missing(a, text):
    """Чего не хватает в логе (только обязательные строки).

    Строки сравниваются БУКВАЛЬНО, как в grep -F: в них попадают скобки и
    дефисы из вывода утилит («shutdown: (-k) ...»), которые в регулярках
    означали бы совсем другое.
    """
    bad = []
    for rx in a.require:
        if rx not in text:
            bad.append("нет строки %r" % rx)
    for rx, n in a.require_count:
        if text.count(rx) < int(n):
            bad.append("%r встретилось меньше %s раз" % (rx, n))
    return bad


def forbidden(a, text):
    """Что в логе быть не должно (сравнение тоже буквальное)."""
    return ["в логе есть запрещённая строка %r" % rx
            for rx in a.forbid if rx in text]


def monitor_write(proc, line):
    """Одна команда HMP в stdin нашего QEMU (там `-monitor stdio`)."""
    proc.stdin.write((line + "\n").encode())
    proc.stdin.flush()


def main():
    a = parse_args()
    start = time.monotonic()
    deadline = start + a.timeout
    mon_path = a.mon_log or (a.log + ".mon")
    issues = []
    took = None
    mon = open(mon_path, "wb")
    proc = subprocess.Popen(build_qemu(a), stdin=subprocess.PIPE,
                            stdout=mon, stderr=subprocess.STDOUT)
    try:
        # --- печать команд раскладкой type.py ----------------------------
        time.sleep(a.wait)                      # ждём гостя до приглашения
        for cmd in a.cmds:
            try:
                typemod.emit_command(cmd, {"--delay": 0.03, "--pause": 0.30},
                                     write=lambda s: monitor_write(proc, s))
            except (BrokenPipeError, OSError):
                break                           # машина умерла посреди печати

        if a.expect == "off":
            # QEMU обязан завершиться САМ: другого источника выхода нет,
            # stdin мы держим открытым до самого конца.
            try:
                rc = proc.wait(timeout=max(deadline - time.monotonic(), 0.1))
            except subprocess.TimeoutExpired:
                issues.append(
                    "машина НЕ выключилась: за %.0f с QEMU всё ещё работает"
                    % a.timeout)
            else:
                if rc != 0:
                    issues.append("QEMU завершился с кодом %d, а не выключился"
                                  % rc)
                else:
                    took = time.monotonic() - start
        else:
            # stay: система должна работать, пока видны все обязательные
            # строки лога (или весь бюджет времени, если строк не требуют).
            while True:
                if proc.poll() is not None:
                    issues.append("машина неожиданно завершилась (код %s) — "
                                  "ожидалась работающая система"
                                  % proc.returncode)
                    break
                if time.monotonic() >= deadline:
                    break
                if (a.require or a.require_count) and \
                        not missing(a, read_log(a.log)):
                    time.sleep(SETTLE)          # дать ей угаснуть при желании
                    if proc.poll() is None:
                        break                   # дожила — требование выполнено
                    continue
                time.sleep(0.5)
            if proc.poll() is None:
                took = time.monotonic() - start
    finally:
        # --- машину убираем в любом случае --------------------------------
        if proc.poll() is None:
            try:
                monitor_write(proc, "quit")
                proc.wait(timeout=10)
            except Exception:
                proc.kill()
                proc.wait()
        mon.close()

    # --- проверка лога ----------------------------------------------------
    text = read_log(a.log)
    issues += missing(a, text) + forbidden(a, text)

    if issues:
        print("POWER [%s]: FAIL" % a.log)
        for s in issues:
            print("  - " + s)
        tail = text.strip().splitlines()[-12:]
        if tail:
            print("  последние строки лога:")
            for line in tail:
                print("    " + line.rstrip())
        return 1

    if not a.quiet:
        print("POWER [%s]: %s OK — %s за %.1f с"
              % (a.log, a.expect,
                 "выключилась сама" if a.expect == "off" else "проработала",
                 took if took is not None else a.timeout))
    return 0


if __name__ == "__main__":
    sys.exit(main())
