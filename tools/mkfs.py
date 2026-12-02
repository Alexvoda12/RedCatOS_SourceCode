#!/usr/bin/env python3
"""mkfs.py — создаёт SFS-образ корневой файловой системы RedCatOS.

Берёт каталог (rootfs/) на хосте и упаковывает его в образ, который
mkimage.py кладёт на диск по LBA 2048. Ядро читает образ «как есть»:
ФС-код на хосте и в ядре разделают ОДИН формат (kernel/include/sfs.h).

Раскладка образа (блоки по 1024 байта — по 2 сектора):

    блок 0                    суперблок (struct sfs_super)
    блок 1                    битмапа inode
    блок 2                    битмапа блоков
    блок 3..(3+N-1)           таблица inode (64 байта на запись)
    блок data_off..           данные: каталоги и файлы

Почему формат «ext2-подобный», а не что-то проще (например, связный
список файлов): нужен chmod, каталоги как inode-граф и переносимость
идей. Порядок полей struct sfs_inode — ЗЕРКАЛО mkfs/sfs.h: меняете
одно — меняйте оба (в ядре это отловит расхождение магии/размеров).

Использование:
    python3 tools/mkfs.py --root rootfs --size-mb 8 --out build/sfs.img
"""

import argparse
import os
import shutil
import struct
import sys
import tempfile
import zlib

# --- контракт с ядром (kernel/include/sfs.h) -------------------------------
MAGIC = 0x31534653               # 'SFS1'
VERSION = 1
BLOCK_SIZE = 1024                # байт (2 сектора)
INODE_SIZE = 64                  # байт
DENTRY_SIZE = 32                 # байт: имя[28] + ino
NAME_MAX = 27                    # 28-й байт — завершающий нуль
NINODES = 1024                   # статический лимит: проще и предсказуемо
ROOT_INO = 1                     # inode 0 зарезервирован «невалиден»
S_IFREG = 0x8000
S_IFDIR = 0x4000
S_SUID  = 0o4000                  # бит setuid в mode (§12.19): exec
                                  # подменяет uid на владельца (0x800)
DIRECT_BLOCKS = 12
INDIRECT_PTRS = BLOCK_SIZE // 4   # 256 указателей в одном блоке-указателе
MAX_FILE = (DIRECT_BLOCKS + INDIRECT_PTRS) * BLOCK_SIZE   # 268 КиБ


def die(msg: str) -> None:
    print(f"mkfs: ОШИБКА: {msg}", file=sys.stderr)
    sys.exit(1)


class SfsBuilder:
    """Собирает образ в памяти, затем пишет одним куском."""

    def __init__(self, total_size: int):
        if total_size % BLOCK_SIZE:
            die("размер образа должен быть кратен размеру блока")
        self.total_blocks = total_size // BLOCK_SIZE

        # --- раскладка метаданных (вычисляется, а не «захардкожена») ---
        ib_blocks = 1                                   # 1024 inode * 1 бит
        bb_bytes = (self.total_blocks + 7) // 8
        bb_blocks = (bb_bytes + BLOCK_SIZE - 1) // BLOCK_SIZE
        it_blocks = (NINODES * INODE_SIZE + BLOCK_SIZE - 1) // BLOCK_SIZE

        self.inode_bitmap_off = 1
        self.block_bitmap_off = self.inode_bitmap_off + ib_blocks
        self.inode_table_off = self.block_bitmap_off + bb_blocks
        self.data_off = self.inode_table_off + it_blocks

        if self.data_off >= self.total_blocks:
            die("образ слишком мал для метаданных")

        self.image = bytearray(total_size)
        self.inodes = {}                    # ino -> dict(mode/uid/size/...)
        self.block_bitmap = bytearray(bb_bytes)
        self.inode_bitmap = bytearray((NINODES + 7) // 8)
        self.next_block = self.data_off
        self.next_ino = 1

        # --suid (§12.19): пути в образе, которым выставляется 04000
        # (setuid-бинарники su/rudo); src_root — каталог-источник обхода,
        # по нему хостовый путь переводится в путь ФС. Заполняет main().
        self.suid: set = set()
        self.suid_applied: set = set()
        self.src_root = "."

        # Служебные блоки (суперблок, битмапы, таблица inode) заняты всегда.
        for b in range(self.data_off):
            self._mark_block(b)
        self._mark_inode(0)                 # inode 0 = «невалиден»

    # --- примитивы ----------------------------------------------------------
    def _mark_block(self, bno: int) -> None:
        self.block_bitmap[bno // 8] |= 1 << (bno % 8)

    def _mark_inode(self, ino: int) -> None:
        self.inode_bitmap[ino // 8] |= 1 << (ino % 8)

    def _alloc_block(self) -> int:
        if self.next_block >= self.total_blocks:
            die("закончились блоки данных")
        bno = self.next_block
        self.next_block += 1
        self._mark_block(bno)
        return bno

    def _alloc_inode(self) -> int:
        if self.next_ino >= NINODES:
            die("закончились inode")
        ino = self.next_ino
        self.next_ino += 1
        self._mark_inode(ino)
        return ino

    def _put(self, bno: int, data: bytes) -> None:
        if len(data) > BLOCK_SIZE:
            die("данные не влезают в блок")
        off = bno * BLOCK_SIZE
        self.image[off:off + len(data)] = data

    # --- содержимое ---------------------------------------------------------
    def _store_data(self, data: bytes) -> tuple:
        """Кладёт данные в блоки, возвращает (block[12], indirect, size)."""
        if len(data) > MAX_FILE:
            die(f"файл {len(data)} байт больше лимита {MAX_FILE}")
        chunks = [data[i:i + BLOCK_SIZE]
                  for i in range(0, len(data), BLOCK_SIZE)] or [b""]
        if data == b"":
            chunks = []

        blocks = []
        for i in range(DIRECT_BLOCKS):
            if i < len(chunks):
                bno = self._alloc_block()
                self._put(bno, chunks[i])
                blocks.append(bno)
            else:
                blocks.append(0)

        indirect = 0
        rest = chunks[DIRECT_BLOCKS:]
        if rest:
            ptrs = []
            for chunk in rest:
                bno = self._alloc_block()
                self._put(bno, chunk)
                ptrs.append(bno)
            indirect = self._alloc_block()
            self._put(indirect, struct.pack(f"<{len(ptrs)}I", *ptrs))
        return blocks, indirect, len(data)

    def _set_inode(self, ino: int, mode: int, size: int,
                   blocks: list, indirect: int, links: int) -> None:
        self.inodes[ino] = dict(mode=mode, uid=0, size=size,
                                blocks=blocks, indirect=indirect, links=links)

    def add_dir(self, path: str, ino: int, parent_ino: int) -> None:
        """Рекурсивно упаковывает каталог (DFS: содержимое известно сразу)."""
        entries = [(b".", ino), (b"..", parent_ino)]
        subdirs = []
        for name in sorted(os.listdir(path)):
            full = os.path.join(path, name)
            if os.path.isdir(full):
                child = self._alloc_inode()
                self._set_inode(child, S_IFDIR | 0o755, 0, [], 0, 2)
                entries.append((name.encode(), child))
                subdirs.append((full, child, ino))
            else:
                with open(full, "rb") as f:
                    data = f.read()
                blocks, indirect, size = self._store_data(data)
                child = self._alloc_inode()
                # Права берём с хоста: текстовые файлы остаются 644, а
                # бинарники из build/bin — 755 (без +x execve было бы
                # бессмысленно, как только появится проверка прав).
                # --suid (§12.19): указанным путям дописываем 04000 —
                # так в образ попадают setuid-бинарники su/rudo, не
                # трогая права файлов на самом хосте.
                st = os.stat(full).st_mode & 0o777
                fs_path = "/" + os.path.relpath(full, self.src_root) \
                              .replace(os.sep, "/")
                if fs_path in self.suid:
                    st |= S_SUID
                    self.suid_applied.add(fs_path)
                self._set_inode(child, S_IFREG | st, size,
                                blocks, indirect, 1)
                entries.append((name.encode(), child))

        # Сериализуем каталог как обычный файл данных.
        blob = b"".join(
            struct.pack("<28sI", n.ljust(NAME_MAX + 1, b"\x00"), i)
            for n, i in entries)
        blocks, indirect, size = self._store_data(blob)
        nlinks = 2 + sum(1 for e in os.listdir(path)
                         if os.path.isdir(os.path.join(path, e)))
        self._set_inode(ino, S_IFDIR | 0o755, size, blocks, indirect, nlinks)

        for sub, child, parent in subdirs:
            self.add_dir(sub, child, parent)

    # --- запись на диск -----------------------------------------------------
    def flush(self, out_path: str) -> None:
        # Битмапы
        self._put(self.inode_bitmap_off, bytes(self.inode_bitmap))
        self._put(self.block_bitmap_off, bytes(self.block_bitmap))

        # Таблица inode: по 16 записей на блок (1024 / 64).
        # Длина = ровно NINODES * INODE_SIZE, смещение ino-й записи = ino*64
        # (таблица начинается с inode 0, «глобального» смещения блока в
        # посчитанной длине быть не должно — иначе данные перетрутся).
        itable = bytearray(NINODES * INODE_SIZE)
        for ino, rec in self.inodes.items():
            packed = struct.pack("<HHI12III", rec["mode"], rec["uid"],
                                 rec["size"], *rec["blocks"],
                                 rec["indirect"], rec["links"])
            off = ino * INODE_SIZE
            itable[off:off + INODE_SIZE] = packed
        # Таблица может занять несколько блоков — пишем по блочно.
        for i in range(0, len(itable), BLOCK_SIZE):
            bno = self.inode_table_off + i // BLOCK_SIZE
            self._put(bno, bytes(itable[i:i + BLOCK_SIZE]))

        used_inodes = bin(int.from_bytes(self.inode_bitmap, "little")).count("1")
        superblock = struct.pack(
            "<13I", MAGIC, VERSION, BLOCK_SIZE, self.total_blocks,
            NINODES, self.inode_bitmap_off, self.block_bitmap_off,
            self.inode_table_off, self.data_off, ROOT_INO,
            self.total_blocks - self.next_block,          # свободных блоков
            NINODES - used_inodes,                        # свободных inode
            0)                                            # fingerprint — ноль
        self._put(0, superblock)

        # Отпечаток образа (§12.17): crc32 ВСЕГО образа с нулевым полем
        # fingerprint. Меняется при любой правке содержимого — по нему
        # persistence отличает «свой» ISO от чужого и отказывается от
        # устаревшей карты изменений (см. kernel/fs/persist.c).
        fp = zlib.crc32(bytes(self.image)) & 0xFFFFFFFF
        struct.pack_into("<I", self.image, 12 * 4, fp)

        with open(out_path, "wb") as f:
            f.write(self.image)

        print(f"mkfs: {out_path}: {self.total_blocks} blocks x {BLOCK_SIZE}B, "
              f"{NINODES} inodes, used {self.next_block - self.data_off} data "
              f"blocks, {used_inodes} inodes, root ino {ROOT_INO}, "
              f"fingerprint {fp:08x}")


def main() -> None:
    ap = argparse.ArgumentParser(description="SFS-образ RedCatOS из каталога")
    ap.add_argument("--root", required=True, help="каталог-источник (rootfs/)")
    ap.add_argument("--out", required=True, help="выходной образ")
    ap.add_argument("--size-mb", type=int, default=8,
                    help="размер образа в МиБ (по умолчанию 8)")
    ap.add_argument("--install", action="append", default=[],
                    metavar="ПУТЬ=ФАЙЛ",
                    help="дополнительный файл в образ: путь внутри ФС = "
                         "файл на хосте (можно повторять). Так в образ "
                         "попадают бинарники из build/bin/, не лежа "
                         "в rootfs/ как источнике")
    ap.add_argument("--suid", action="append", default=[],
                    metavar="ПУТЬ",
                    help="путь в образе, которому выставить бит setuid "
                         "(04000): su/rudo (§12.19). Если путь в образ "
                         "не попал — образ не собираем")
    args = ap.parse_args()

    if not os.path.isdir(args.root):
        die(f"нет каталога {args.root}")

    builder = SfsBuilder(args.size_mb * 1024 * 1024)
    root = builder._alloc_inode()          # первый выделенный = ROOT_INO = 1
    if root != ROOT_INO:
        die(f"корневой inode {root} != {ROOT_INO}")
    builder._set_inode(root, S_IFDIR | 0o755, 0, [], 0, 2)

    # --install: не мутируем rootfs/ (он «источник истины»), а работаем
    # во временной копии. Обходится как «..» в пути — чужой каталог
    # за пределы копии утащить нельзя.
    root_dir = args.root
    tmp = None
    if args.install:
        tmp = tempfile.TemporaryDirectory(prefix="mkfs-root-")
        shutil.copytree(args.root, tmp.name, dirs_exist_ok=True)
        for spec in args.install:
            if "=" not in spec:
                die(f"--install: ожидается ПУТЬ=ФАЙЛ, получено {spec!r}")
            fs_path, host = spec.split("=", 1)
            parts = fs_path.strip("/").split("/")
            if ".." in parts or not os.path.isfile(host):
                die(f"--install: плохой файл или путь: {spec!r}")
            dest = os.path.join(tmp.name, *parts)
            os.makedirs(os.path.dirname(dest), exist_ok=True)
            shutil.copy2(host, dest)
            print(f"mkfs: install {fs_path} <- {host}")
        root_dir = tmp.name

    builder.src_root = root_dir
    builder.suid = {"/" + p.strip("/") for p in args.suid}
    builder.add_dir(root_dir, root, root)  # «родитель» корня — он сам
    # --suid обязан найти каждый путь: опечатка не должна молча выдать
    # образ без setuid-бинарников (его su/rudo отказались бы поднимать uid).
    missing = builder.suid - builder.suid_applied
    if missing:
        die("--suid: в образ не попали: " + ", ".join(sorted(missing)))
    builder.flush(args.out)
    if tmp:
        tmp.cleanup()


if __name__ == "__main__":
    main()
