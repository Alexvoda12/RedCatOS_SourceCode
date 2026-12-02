#!/usr/bin/env python3
"""mkupdate.py — собирает пакет автообновления RedCatOS (Этап 16).

Пакет — это содержимое репозитория обновления, то, что будет отдаваться
гостю с raw.githubusercontent.com:

    VERSION     строка версии дистрибутива (берётся из rootfs/etc/version)
    MANIFEST    по строке на файл: "<sha256> <размер> <путь>"
    files/...   сами файлы, пути повторяют корень ФС гостя
    REMOVE      (Этап 26, опционален) по строке на путь, который пакет
                просит УДАЛИТЬ — из установленных ОС уходят команды,
                выведенные из дистрибутива; пишется только когда есть
                что удалять (--remove, см. ниже)
    README.md   объяснение формата — для людей, открывших репозиторий

Что попадает в пакет: все файлы rootfs/ (это и есть корень ФС, который
mkfs.py кладёт в образ) плюс бинарники, переданные как --install bin/ИМЯ=ФАЙЛ
— ровно те же --install, что и у mkfs.py, чтобы список бинарников
не разъезжался между образом и пакетом обновления. Плюс --kernel
(Этап 25): образ ядра уходит в пакет как boot/kernel.bin — после
установки файлов система сама пишет его в загрузочную область
(kupdate в госте, docs §16.4).

Что НЕ попадает никогда (список дублируется в sysupdate.c — защита в
двух местах, потому что репозиторий чужой):

    etc/update.conf  адрес СВОЕГО репозитория — самообновление конфига
                     приковало бы систему к тому, кто его прислал;
    etc/passwd и др. учётные записи создаёт пользователь, а не пакет.

Эти же пути запрещены и в --remove: пакет не имеет права ни поставить,
ни удалить их — решает владелец системы.

Обходится как «..» в пути mkfs.py: чужой каталог за пределы rootfs/
не утащить.

ВАЖНО про --out: каталог НЕ вычищается целиком (там может лежать git-
клон репозитория!), удаляются только управляемые нами VERSION, MANIFEST,
REMOVE, README.md и files/. Так `make update-bundle UPDATE_DIR=~/redcatos-updates`
обновляет клон на месте, не трогая .git.
"""
import argparse
import hashlib
import os
import shutil
import sys

# Пути (относительно корня ФС), которые пакет НЕ содержит никогда.
# Держать в согласии с g_forbidden в user/sysupdate.c.
FORBIDDEN = {
    "etc/update.conf",
    "etc/passwd",
    "etc/shadow",
    "etc/rudoers",
}

MANAGED = ("VERSION", "MANIFEST", "REMOVE", "README.md", "files")

# Символы, разрешённые в путях REMOVE: ровно то, что принимает
# remove_line_sane() в user/sysupdate.c. Генератор обязан писать файл,
# который наш же парсер сочтёт валидным, иначе пакет сам себе враг.
REMOVE_CHARS = set("abcdefghijklmnopqrstuvwxyz0123456789._/-")


def die(msg):
    print(f"mkupdate: {msg}", file=sys.stderr)
    sys.exit(1)


def sha256_file(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(65536), b""):
            h.update(chunk)
    return h.hexdigest()


def collect_root(root):
    """Все файлы rootfs/ как {путь-в-ФС: файл-на-хосте}, без запрещённых."""
    out = {}
    for dirpath, _dirs, names in os.walk(root):
        for name in names:
            host = os.path.join(dirpath, name)
            if not os.path.isfile(host):
                continue                      # symlink и пр. — мимо
            rel = os.path.relpath(host, root).replace(os.sep, "/")
            if rel in FORBIDDEN:
                print(f"mkupdate: пропущен запрещённый путь: {rel}")
                continue
            out[rel] = host
    return out


def main():
    ap = argparse.ArgumentParser(
        description="собрать пакет автообновления (VERSION/MANIFEST/files)")
    ap.add_argument("--root", required=True, help="каталог-источник (rootfs/)")
    ap.add_argument("--out", required=True, help="куда сложить пакет")
    ap.add_argument("--install", action="append", default=[],
                    metavar="ПУТЬ=ФАЙЛ",
                    help="бинарник в пакет: путь в ФС = файл на хосте "
                         "(те же --install, что у mkfs.py; повторять)")
    ap.add_argument("--kernel", metavar="ФАЙЛ",
                    help="образ ядра (kernel.bin) — уйдёт в пакет как "
                         "boot/kernel.bin (Этап 25)")
    ap.add_argument("--remove", action="append", default=[], metavar="ПУТЬ",
                    help="путь, который пакет просит УДАЛИТЬ (Этап 26): "
                         "уходит в файл REMOVE; повторять на каждый путь")
    args = ap.parse_args()

    if not os.path.isdir(args.root):
        die(f"нет каталога {args.root}")

    files = collect_root(args.root)
    for spec in args.install:
        if "=" not in spec:
            die(f"--install: ожидается ПУТЬ=ФАЙЛ, получено {spec!r}")
        fs_path, host = spec.split("=", 1)
        rel = fs_path.strip("/")
        if ".." in rel.split("/") or not os.path.isfile(host):
            die(f"--install: плохой файл или путь: {spec!r}")
        if rel in FORBIDDEN:
            die(f"--install: {rel} обновляться не может (FORBIDDEN)")
        files[rel] = host
    if args.kernel:
        if not os.path.isfile(args.kernel):
            die(f"--kernel: нет файла {args.kernel}")
        # Путь в госте — ровно тот, что зашит в ядре (sys_kupdate читает
        # /boot/kernel.bin): разъехался путь — обновление ядра не найдётся.
        files["boot/kernel.bin"] = args.kernel

    # --remove (Этап 26): проверяем здесь же, а не в госте, — пакет не
    # должен содержать строк, которые sysupdate отверг бы по ходу дела.
    # Первая защита в двух местах: FORBIDDEN не может стоять ни в
    # манифесте, ни в списке удалений (вторая — is_forbidden в
    # user/sysupdate.c). Дубли выкидываем: две одинаковые строки дали бы
    # второй unlink на уже удалённом файле — ENOENT и код выхода 7.
    removes = []
    for spec in args.remove:
        rel = spec.strip("/")
        if (not rel or ".." in rel.split("/") or len(rel) >= 128 or
                any(c not in REMOVE_CHARS for c in rel)):
            die(f"--remove: путь не похож на путь гостя: {spec!r}")
        if rel in FORBIDDEN:
            die(f"--remove: {rel} удаляться не может (FORBIDDEN)")
        if rel in files:
            die(f"--remove: {rel} есть в самом пакете — ставить и удалять "
                f"одновременно нельзя")
        if rel not in removes:
            removes.append(rel)

    # Версия — одна строка из rootfs/etc/version: тот же файл, который
    # ляжет в образ и который гость сверит с VERSION. Единственный источник
    # правды, поэтому расхождение версии «в репозитории» и «в образе»
    # физически невозможно при сборке через make update-bundle.
    vpath = os.path.join(args.root, "etc", "version")
    try:
        with open(vpath, encoding="utf-8") as f:
            version = f.read().strip()
    except OSError:
        die(f"не удалось прочитать {vpath}")
    if not version or "\n" in version:
        die(f"{vpath}: нужна одна строка с версией, например «16»")

    # Чистим только УПРАВЛЯЕМЫЕ части (каталог может быть git-клоном).
    for name in MANAGED:
        path = os.path.join(args.out, name)
        if os.path.isdir(path):
            shutil.rmtree(path)
        elif os.path.exists(path):
            os.remove(path)
    os.makedirs(os.path.join(args.out, "files"), exist_ok=True)

    total = 0
    lines = []
    for rel in sorted(files):
        src = files[rel]
        dst = os.path.join(args.out, "files", rel)
        os.makedirs(os.path.dirname(dst), exist_ok=True)
        shutil.copy2(src, dst)
        size = os.path.getsize(dst)
        total += size
        lines.append(f"{sha256_file(dst)} {size} {rel}")

    with open(os.path.join(args.out, "VERSION"), "w", encoding="utf-8") as f:
        f.write(version + "\n")
    with open(os.path.join(args.out, "MANIFEST"), "w", encoding="utf-8") as f:
        f.write("\n".join(lines) + "\n")
    # REMOVE пишем только когда есть что удалять: старый репозиторий без
    # этого файла — норма формата (гость трактует отсутствие как «удалять
    # нечего»), а MANAGED выше убирает устаревший файл, если удаления
    # из пакета убрали совсем. sorted — детерминированная история в git.
    if removes:
        with open(os.path.join(args.out, "REMOVE"), "w",
                  encoding="utf-8") as f:
            f.write("\n".join(sorted(removes)) + "\n")
    with open(os.path.join(args.out, "README.md"), "w",
              encoding="utf-8") as f:
        f.write(README_TMPL.format(version=version))

    extra = f", к удалению: {len(removes)}" if removes else ""
    print(f"mkupdate: версия {version}, файлов {len(files)}{extra}, "
          f"байт {total} -> {args.out}")


# README.md генерируется, а не хранится: его содержимое должно всегда
# соответствовать протоколу, а протокол живёт в этом же файле (шапка).
README_TMPL = """# RedCatOS — репозиторий автообновления

Этот репозиторий — то, откуда RedCatOS забирает обновления. Формат
намеренно тривиальный (docs §16 «Автообновление»):

| файл       | что это                                                        |
|------------|----------------------------------------------------------------|
| `VERSION`  | версия дистрибутива одной строкой, например `26`               |
| `MANIFEST` | по строке на файл: `<sha256> <размер> <путь>`                  |
| `files/…`  | сами файлы; пути повторяют корень ФС гостя (`files/bin/sh`)    |
| `REMOVE`   | по строке на путь, который пакет просит УДАЛИТЬ (опционален)   |

Как ОС обновляется (команда `sysupdate`, версия текущая: {version}):

1. качает `VERSION`, сравнивает со своей `/etc/version` — совпали,
   значит, обновлять нечего (проверка идёт при каждой загрузке, если
   в `/etc/update.conf` стоит `auto yes`);
2. различилось — качает `MANIFEST`, сравнивает sha256 всех файлов и
   отбирает только отличающиеся;
3. отличающиеся скачивает во временный каталог, сверяет хэш каждого
   и только после этого записывает на место. Битый кусок обрывает
   обновление до того, как записан хоть один целевой файл;
4. если в пакете был `files/boot/kernel.bin` — образ ядра применяется
   к загрузочной области самой системой (запись тела → сверка чтением
   → заголовок последним). Вступает в силу после перезагрузки;
5. в самом конце удаляются пути из `REMOVE`, если он есть: такие файлы
   ещё существуют локально, а пакет считает, что их быть не должно
   (выведенные из дистрибутива команды). Удаление — после файлов и
   ядра, поэтому прерывание просто оставит лишний файл, который
   удалит любой следующий запуск `sysupdate` — даже когда версии
   уже равны.

Чего обновление не трогает никогда: сам `/etc/update.conf` (иначе
система потеряла бы адрес своего репозитория) и учётные записи
(`/etc/passwd`, `/etc/shadow`, `/etc/rudoers`). Эти пути не могут
стоять и в `REMOVE` — собрать такой пакет mkupdate откажется.
Загрузчик (`boot.bin`, `stage2.bin`) тоже не обновляется — его перезапись
без резервной копии опаснее ядра; новое ядро и загрузчик по-прежнему
приходят только вместе с новым ISO.

## Как пересобрать и запушить пакет

Из дерева исходников RedCatOS:

```sh
make update-bundle UPDATE_DIR=~/redcatos-updates   # этот каталог — клон
cd ~/redcatos-updates
git add -A && git commit -m "update: версия N"
git push
```

`make update-bundle` кладёт в `UPDATE_DIR` только VERSION, MANIFEST,
REMOVE (когда есть), README.md и `files/` — остальное (включая `.git`)
не трогает.
"""


if __name__ == "__main__":
    main()
