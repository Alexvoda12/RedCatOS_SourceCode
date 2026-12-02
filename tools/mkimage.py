#!/usr/bin/env python3
"""mkimage.py — собирает загрузочный disk.img RedCatOS.

Раскладка образа (см. docs/01-architecture.md §5.4):

    LBA 0          boot.asm  — MBR, 512 байт, подпись 0x55AA
                   + таблица разделов в 0x1BE..0x1FD (её пишем мы)
    LBA 1..16      stage2.bin — 8 KiB (реальный режим → protected mode)
    LBA 17         заголовок ядра — struct boot_header (16 байт)
    LBA 18..       ядро (kernel.bin), выровнено по секторам
    LBA 2048..     SFS — корень ФС (упаковывается tools/mkfs.py из rootfs/)

Заголовок ядра читается дважды: boot.asm (в real mode, для размера)
и stage2 (магия + адрес entry). Структура согласована с boot/boot.asm
и boot/stage2.asm — менять только во всех трёх местах разом.

Почему в MBR вообще есть таблица разделов
------------------------------------------
Казалось бы, для нашего «суперфлоппи» она не нужна — ФС лежит на
фиксированном LBA 2048 и в разделе никто не ходит. Но её требует
загрузка с CD (El Torito, режим жёсткого диска):

    SeaBIOS, src/cdrom.c:  CDEmu.chs = mbr->partitions[0].last;

эмулируемый диск получает геометрию CHS из ЗАПИСИ РАЗДЕЛА 0, а не из
размера образа. Записи нет → в полях CHS нули → AH=08h возвращает
spt=0 → загрузчик делит LBA на ноль → вечное зависание после баннера
(Этап 12, ровно так падал redcatos.iso). Поэтому раздел 0 — «весь образ»,
а его CHS-last намеренно указывает на ПОСЛЕДНИЙ СЕКТОР ПОСЛЕДНЕГО
ЦИЛИНДРА диска — ровно так, как делают настоящие таблии разделов,
когда раздел доходит до конца диска. Тогда производная геометрия
SeaBIOS (heads = last.head+1, spt = last.sector) совпадает с той,
которой пользовался сам загрузчик.

Использование:
    python3 tools/mkimage.py --boot build/boot.bin --stage2 build/stage2.bin \
            --kernel build/kernel.bin --entry 0x100000 --out disk.img
"""

import argparse
import struct
import sys

LBA = 512

# «Священные» номера секторов — согласованы с boot/boot.asm (equ-константы)
STAGE2_LBA = 1
STAGE2_SECTORS = 16
HEADER_LBA = 17
KERNEL_LBA = 18
FS_LBA = 2048                      # 1 МиБ — выравнивание ФС, как в настоящих ОС

MAGIC = b"EDU1"
MAX_KERNEL = 0x60000               # 384 KiB — предел «низкого» стейджинга 0x20000

HEADER_FMT = "<4sIII"              # magic, entry, size_bytes, size_sectors

# --- таблица разделов MBR (стандарт: 4 записи по 16 байт в 0x1BE..0x1FD) -----
PART_OFF = 0x1BE                   # сюда заканчивается код boot.asm
PART_SIZE = 64                     # 4 × 16 байт; 0x1FE..0x1FF — подпись
PART_TYPE = 0x83                   # 0x83 = «Linux» (ФС своя, ближе всего)
CHS_HEADS = 16                     # геометрия образа для El Torito:
CHS_SPT = 63                       #   16 голов × 63 сектора (классика PC)


def chs_encode(cyl: int, head: int, sector: int) -> bytes:
    """Упаковать CHS в 3 байта формата INT 13h (head, sector|cyl[9:8], cyl[7:0])."""
    if not (0 <= cyl < 1024 and 0 <= head < 256 and 1 <= sector <= 63):
        die(f"CHS вне формата INT 13h: цилиндр={cyl} голова={head} сектор={sector}")
    return bytes([head, sector | ((cyl >> 8) << 6), cyl & 0xFF])


def make_partition_table(image_size: int) -> bytes:
    """Собрать 64 байта таблицы разделов: раздел 0 = весь образ."""
    total = image_size // LBA
    cyl_sectors = CHS_HEADS * CHS_SPT
    cylinders = -(-total // cyl_sectors)             # округление вверх, как BIOS

    first = chs_encode(0, 0, 1)                      # первый сектор диска
    last = chs_encode(cylinders - 1, CHS_HEADS - 1, CHS_SPT)
    # ВАЖНО: last — это CHS последнего сектора ПОСЛЕДНЕГО ЦИЛИНДРА, а не
    # последнего занятого сектора. SeaBIOS из этих двух байт вычисляет
    # головы и сектора трека эмулируемого диска (см. шапку файла).
    entry = (bytes([0x80])                                # 0x80 = активный
             + first + bytes([PART_TYPE]) + last
             + struct.pack("<II", 0, total))              # LBA 0, total секторов
    return entry + b"\0" * (PART_SIZE - len(entry))       # записи 1..3 пусты


def die(msg: str) -> None:
    print(f"mkimage: ОШИБКА: {msg}", file=sys.stderr)
    sys.exit(1)


def read_exact(path: str) -> bytes:
    try:
        with open(path, "rb") as f:
            return f.read()
    except OSError as e:
        die(f"не удалось прочитать {path}: {e}")
        return b""                 # недостижимо


def main() -> None:
    ap = argparse.ArgumentParser(description="Сборка disk.img RedCatOS")
    ap.add_argument("--boot", required=True, help="MBR-образ (boot/boot.asm)")
    ap.add_argument("--stage2", required=True, help="образ stage2 (boot/stage2.asm)")
    ap.add_argument("--kernel", required=True, help="образ ядра (flat binary)")
    ap.add_argument("--entry", default="0x100000",
                    help="виртуальный адрес entry ядра (по умолчанию 0x100000)")
    ap.add_argument("--sfs", default=None,
                    help="образ корневой ФС (tools/mkfs.py) — кладётся на LBA 2048")
    ap.add_argument("--out", required=True, help="выходной образ диска")
    ap.add_argument("--size-mb", type=int, default=16,
                    help="общий размер образа в МиБ (по умолчанию 16)")
    args = ap.parse_args()

    boot = read_exact(args.boot)
    stage2 = read_exact(args.stage2)
    kernel = read_exact(args.kernel)
    sfs = read_exact(args.sfs) if args.sfs else b""
    entry = int(args.entry, 0)

    # --- проверки размеров: лучше упасть здесь, чем зависнуть в QEMU --------
    if len(boot) != LBA:
        die(f"boot.bin должен быть ровно {LBA} байт, получено {len(boot)}")
    if boot[510:512] != b"\x55\xaa":
        die("в boot.bin нет подписи 0x55AA по смещению 510 — BIOS не загрузит")
    if boot[PART_OFF:PART_OFF + PART_SIZE] != b"\0" * PART_SIZE:
        die(f"boot.asm занял байты 0x{PART_OFF:X}..0x{PART_OFF + PART_SIZE - 1:X} — "
            f"это таблица разделов, её пишет только mkimage.py (см. шапку файла)")
    if len(stage2) > STAGE2_SECTORS * LBA:
        die(f"stage2 не влезает в {STAGE2_SECTORS} секторов "
            f"({len(stage2)} > {STAGE2_SECTORS * LBA} байт)")
    if len(kernel) == 0:
        die("образ ядра пустой")
    if len(kernel) > MAX_KERNEL:
        die(f"ядро {len(kernel)} байт больше предела стейджинга {MAX_KERNEL} "
            f"(см. boot.asm, MAX_KERNEL_SIZE) — увеличьте область и здесь тоже")

    kernel_sectors = (len(kernel) + LBA - 1) // LBA
    header = struct.pack(HEADER_FMT, MAGIC, entry, len(kernel), kernel_sectors)

    image_size = args.size_mb * 1024 * 1024
    last_used = (KERNEL_LBA + kernel_sectors) * LBA
    if last_used > FS_LBA * LBA:
        die(f"ядро доходит до LBA {KERNEL_LBA + kernel_sectors}, "
            f"а ФС начинается с LBA {FS_LBA} — ядро перекрывает файловую систему")
    if last_used > image_size:
        die(f"образу не хватает места: нужно ≥ {last_used} байт, "
            f"задано --size-mb {args.size_mb}")
    if sfs and FS_LBA * LBA + len(sfs) > image_size:
        die(f"ФС ({len(sfs)} байт) не помещается на LBA {FS_LBA} в образ "
            f"{args.size_mb} МиБ — увеличьте --size-mb или уменьшите --size-mb у mkfs")
    if sfs and len(sfs) % LBA != 0:
        die(f"образ ФС должен быть кратен {LBA} байт (секторам), "
            f"получено {len(sfs)}")

    # --- таблица разделов в MBR (см. шапку файла: её требует El Torito) -----
    boot = (boot[:PART_OFF]
            + make_partition_table(image_size)
            + boot[PART_OFF + PART_SIZE:])

    # --- запись -------------------------------------------------------------
    # Резервируем весь файл сразу: так образ — «обычный» файл фиксированного
    # размера, а нулевой хвост ФС поедет sparse (для 16 МиБ это неважно).
    with open(args.out, "wb") as out:
        out.truncate(image_size)
        out.seek(0)
        out.write(boot)                                   # LBA 0
        out.seek(STAGE2_LBA * LBA)
        out.write(stage2)                                 # LBA 1..16
        out.seek(HEADER_LBA * LBA)
        out.write(header)                                 # LBA 17
        out.seek(KERNEL_LBA * LBA)
        out.write(kernel)                                 # LBA 18..
        if sfs:
            out.seek(FS_LBA * LBA)                        # 1 МиБ — выравнивание
            out.write(sfs)                                # LBA 2048..

    print(f"mkimage: {args.out}: boot={len(boot)}B stage2={len(stage2)}B "
          f"kernel={len(kernel)}B ({kernel_sectors} секторов) "
          f"sfs={len(sfs)}B entry=0x{entry:08x} size={args.size_mb}MiB")


if __name__ == "__main__":
    main()
