# =============================================================================
# RedCatOS — главный Makefile
# =============================================================================
# Цели:
#   make        — собрать disk.img (загрузчик + ядро)
#   make run    — запустить в QEMU: VGA-окно + лог COM1 в терминале
#   make test   — headless-смоук-тест: проверяем строки в serial-логе
#   make debug  — то же, но QEMU ждёт подключения GDB (-s -S)
#   make clean  — удалить артефакты
#
# Флаги для ядра/C (Этап 3+) объявлены заранее — чтобы весь путь сборки
# был виден в одном месте:
#   -m32              32-битный код (решение §11.1: i386)
#   -ffreestanding    нет/stdc: код не рассчитывает на хостовую libc
#   -fno-stack-protector  канарейки требуют __stack_chk_fail, которого нет
#   -fno-pic          позиционно-независимый код = GOT/PLT, нам не нужен
#   -g                отладочные символы для GDB (make debug)
# =============================================================================

NASM    ?= nasm
CC      ?= gcc
HOSTCC  ?= gcc      # хост-сборка самопроверок TLS и интерпретатора C
STRIP   ?= strip    # user-бинарники: -g не нужен ни тестам, ни отладке
LD      ?= ld
OBJCOPY ?= objcopy
PYTHON  ?= python3
QEMU    ?= qemu-system-i386

BUILD   := build

CFLAGS  := -m32 -ffreestanding -fno-stack-protector -fno-pic -fno-builtin \
           -nostdinc -Wall -Wextra -O2 -g -std=gnu11 \
           -march=i686 -mno-sse -mno-sse2 -mno-mmx -mno-3dnow -msoft-float
# Почему столько -mno-*: gcc x86_64-linux-gnu по умолчанию при -m32 всё равно
# считает базовой моделью x86-64 (с SSE2) и генерирует movd/movaps в XMM-регистры.
# Мы же НИКОГДА не включали CR0.OSFXSR/CR4.OSXMMEXCPT — первая же такая
# инструкция дала бы #UD (invalid opcode). Ядро обязано знать, ЧЕМ оно
# пользуется: только i686 + целочисленный код, без FPU/SSE.
# -msoft-float: операции с плавающей точкой уходят в вызовы (у нас их нет).
LDFLAGS := -m elf_i386 -nostdlib
# 64-битные деление/остаток на i386 gcc реализует вызовами хелперов libgcc
# (__udivdi3, __umoddi3...). Так как линкуем мы напрямую через ld (не через
# gcc-драйвер), libgcc надо подключить самим — иначе undefined reference.
LIBGCC  := $(shell $(CC) -m32 -print-libgcc-file-name)

# --- QEMU -------------------------------------------------------------------
# -serial stdio        : лог COM1 (kprintf, отладка) идёт в наш терминал;
#                        это главный канал наблюдения — см. docs §7
# -drive if=ide        : образ как IDE-диск (на Этапе 5 появится ATA-драйвер)
QEMU_MEM     ?= 128M
QEMU_DISK    ?= disk.img
QEMU_FLAGS   := -m $(QEMU_MEM) -drive format=raw,file=$(QEMU_DISK),if=ide \
                -serial stdio

# --- сеть (Этап 13) ---------------------------------------------------------
# Виртуальная карта RTL8139 на шине SLIRP (встроенный пользовательский TCP/IP
# стек QEMU, НЕ host-мост): у гостя свой адрес 10.0.2.15, шлюз 10.0.2.2,
# наружу трафик уходит уже из процесса QEMU. Всё, что нужно «выйти в
# интернет», живёт ВНУТРИ ОС: /etc/net.conf, ARP, IP, TCP, curl (docs §13).
#
# guestfwd — проброс двух портов гостя на слушающего на хосте (DNS- и
# HTTP-стабы теста net-test). Его НЕТ в обычном run: QEMU соединяется с
# проброшенным адресом уже при старте, и без поднятого стаба просто не
# запустится. В net-test стаб поднимают ДО qemu.
#
# ВАЖНО: карта есть в run, run-iso, net-test и в ISO-смоуках (iso-test,
# iso-disk-test — там она доказывает, что сеть поднимается и при загрузке
# с CD, см. §13). `test`, persistence-test и test-power сознательно
# остаются БЕЗ карты: их логи и grep'ы проверяют файловые и силовые пути,
# и NIC там не нужен.
QEMU_NET     := -netdev user,id=net0 -device rtl8139,netdev=net0
# То же, но карта AMD PCnet (Am79C973) — вторая поддерживаемая карта
# (docs §13): именно она стоит VirtualBox-машине (у того гипервизора
# RTL8139 нет вообще). `make run-pcnet` — посмотреть её в QEMU.
QEMU_NET_PCNET := -netdev user,id=net0 -device pcnet,netdev=net0
# Одна строка без пробелов внутри: аргумент -netdev должен дойти до QEMU
# ЦЕЛИКОМ (с пробелами shell разобьет его на несколько слов, и QEMU
# выдаст загадочное «drive with bus=0, unit=0 exists»). Общий кусок
# вынесен в QEMU_NETDEV_TEST: обе сетевые тесты используют ОДИН И ТОТ ЖЕ
# проброс портов и отличаются только картой (-device ...).
# Хостовая сторона HTTP-проброса — 8081, а не 8080: порт 8080 на хосте
# может быть занят чужим сервисом (такое случалось), а тесты обязаны
# воспроизводиться вечно. Гость видит по-прежнему demo.test:8080 —
# меняется только адрес назначения на хосте (см. также --http ниже).
QEMU_NETDEV_TEST := -netdev user,id=net0,guestfwd=tcp:10.0.2.2:5353-tcp:127.0.0.1:5353,guestfwd=tcp:10.0.2.2:8080-tcp:127.0.0.1:8081
QEMU_NET_TEST := $(QEMU_NETDEV_TEST) -device rtl8139,netdev=net0
QEMU_NET_TEST_PCNET := $(QEMU_NETDEV_TEST) -device pcnet,netdev=net0
# Проброс для https-test: тот же DNS-стаб, но вместо HTTP-порта 8080 —
# HTTPS-порт 8443 (TLS в том же net_stub.py). Отдельная строка, а не
# третий guestfwd в QEMU_NETDEV_TEST, — потому что net-test стаб поднимает
# БЕЗ HTTPS (--no-https не передаётся, но и пробрасывать 8443 ему незачем):
# лишний проброс означал бы, что QEMU соединяется с портом, где никто не
# слушает.
QEMU_NETDEV_HTTPS := -netdev user,id=net0,guestfwd=tcp:10.0.2.2:5353-tcp:127.0.0.1:5353,guestfwd=tcp:10.0.2.2:8443-tcp:127.0.0.1:8443
QEMU_NET_HTTPS := $(QEMU_NETDEV_HTTPS) -device rtl8139,netdev=net0

.PHONY: all run run-iso run-pcnet debug test test-power iso iso-test iso-disk-test persistence-test net-test https-test https-net-test net-test-pcnet mouse-test tls-hosttest gui-test gui-test-legacy explorer-test editor-test vim-test gui-power-test clean

all: $(QEMU_DISK)

# --- загрузчик (NASM: чистый бинарь, без ELF-обвязки) -----------------------
$(BUILD)/boot.bin: boot/boot.asm | $(BUILD)
	$(NASM) -f bin -o $@ $<

$(BUILD)/stage2.bin: boot/stage2.asm | $(BUILD)
	$(NASM) -f bin -o $@ $<

# --- ядро (Этап 3+) ---------------------------------------------------------
# Путь: .c/.asm -> объекты -> kernel.elf (с символами для GDB)
#                          -> kernel.bin (плоский образ, его читает mkimage).
KOBJ_DIR := $(BUILD)/kernel
# -fno-omit-frame-pointer: при -O2 gcc по умолчанию убирает кадровые
# указатели — и тогда в GDB на панике получается «одна строчка bt»: адреса
# возврата лежат в стеке, а цепочку по ним никто не восстанавливает.
# Плата — пара инструкций на вызов; выграша мы платим ИМЕННО в тот момент,
# когда что-то упало (см. отладку двойного освобождения в §12.6).
# -MMD -MP: записывать, какие заголовки использует каждый .c (см. блок
# «зависимости от заголовков» в конце файла) — без этого правка struct'а
# в заголовке пересобирала НЕ все .o, ядро линковалось из объектов с
# РАЗНЫМИ размерами структур.
KFLAGS   := $(CFLAGS) -Ikernel/include -I$(BUILD) -fno-omit-frame-pointer -MMD -MP
# -I$(BUILD): там лежит logo.h — сгенерированный из assets/redcatoslogo.txt
# (см. правило ниже), его включает kmain.c для баннера.

KOBJS := \
	$(KOBJ_DIR)/entry.o \
	$(KOBJ_DIR)/gdt_flush.o \
	$(KOBJ_DIR)/isr.o \
	$(KOBJ_DIR)/kmain.o \
	$(KOBJ_DIR)/gdt.o \
	$(KOBJ_DIR)/idt.o \
	$(KOBJ_DIR)/irq.o \
	$(KOBJ_DIR)/pic.o \
	$(KOBJ_DIR)/pit.o \
	$(KOBJ_DIR)/vga.o \
	$(KOBJ_DIR)/fb.o \
	$(KOBJ_DIR)/font.o \
	$(KOBJ_DIR)/serial.o \
	$(KOBJ_DIR)/kprintf.o \
	$(KOBJ_DIR)/kpanic.o \
	$(KOBJ_DIR)/string.o \
	$(KOBJ_DIR)/pmm.o \
	$(KOBJ_DIR)/vmm.o \
	$(KOBJ_DIR)/heap.o \
	$(KOBJ_DIR)/kbd.o \
	$(KOBJ_DIR)/mouse.o \
	$(KOBJ_DIR)/ata.o \
	$(KOBJ_DIR)/tty.o \
	$(KOBJ_DIR)/kdb.o \
	$(KOBJ_DIR)/power.o \
	$(KOBJ_DIR)/blockdev.o \
	$(KOBJ_DIR)/persist.o \
	$(KOBJ_DIR)/sfs.o \
	$(KOBJ_DIR)/vfs.o \
	$(KOBJ_DIR)/procfs.o \
	$(KOBJ_DIR)/devfs.o \
	$(KOBJ_DIR)/pipe.o \
	$(KOBJ_DIR)/switch.o \
	$(KOBJ_DIR)/sched.o \
	$(KOBJ_DIR)/task.o \
	$(KOBJ_DIR)/syscall.o \
	$(KOBJ_DIR)/elf.o \
	$(KOBJ_DIR)/pci.o \
	$(KOBJ_DIR)/rtl8139.o \
	$(KOBJ_DIR)/pcnet.o \
	$(KOBJ_DIR)/nic.o \
	$(KOBJ_DIR)/net.o \
	$(KOBJ_DIR)/tcp.o \
	$(KOBJ_DIR)/sock.o

# Ищем исходники в подкаталогах ядра, чтобы не перечислять каждый путь.
vpath %.c   kernel kernel/arch kernel/drivers kernel/lib kernel/mm kernel/fs kernel/proc kernel/net
vpath %.asm kernel kernel/arch

$(KOBJ_DIR):
	mkdir -p $@

$(KOBJ_DIR)/%.o: %.c | $(KOBJ_DIR)
	$(CC) $(KFLAGS) -c -o $@ $<

# --- логотип (Этап 12) ------------------------------------------------------
# Пиксель-арт assets/redcatoslogo.txt превращается в заголовок со строками,
# которые печатают и баннер ядра (kmain), и приветствие init'а. Режим по
# умолчанию — полуклетки ▀/▄: клетка 8×16 делится пополам, вертикальное
# разрешение удваивается, и на 19 строк экрана арт укладывается с
# сохранением пропорций (см. комментарий в tools/logo.py).
$(BUILD)/logo.h: assets/redcatoslogo.txt tools/logo.py | $(BUILD)
	$(PYTHON) tools/logo.py --art $< --rows 19 --header $@

# Второй арт — кот из assets/ascii_cat_RedCatOS.txt (его печатает init
# перед motd). Это ОРИГИНАЛЬНЫЙ UTF-8 арт пользователя (＞／＼フミ…): в
# текстовом режиме его глифов в CP437 не было и кот шёл «кашей», а с
# графической консолью (уровень 2, fb.c + font.c) они рисуются по-настоящему.
# Запасной ASCII-вариант лежит в ~/a.txt и в сборку не идёт. Сам файл
# tools/txt2h.py НЕ меняет: ни пробелы, ни кодировку — только оборачивает
# каждую строку в литерал C, байты >= 0x80 уходят как \NNN (в UTF-8 это
# ровно те же три байта на символ). Как и с logo.h: правится текст —
# пересобралось само.
$(BUILD)/cat.h: assets/ascii_cat_RedCatOS.txt tools/txt2h.py | $(BUILD)
	$(PYTHON) tools/txt2h.py --name cat --out $@ $<

# font_data.h — глифы консоли (латиница, Latin-1, блоки █▀▄ и все
# не-ASCII символы из артов — то есть кот). Генератор смотрит сам, какие
# символы нужны: поправили арт → шрифт пересобрался сам (см. fontgen.py).
# Зависимость font.o объявляем здесь же: .d-файлы появляются только после
# ПЕРВОЙ компиляции, а на чистом build/ заголовок нужен раньше.
$(BUILD)/font_data.h: tools/fontgen.py $(wildcard assets/*.txt) | $(BUILD)
	$(PYTHON) tools/fontgen.py --header $@

$(KOBJ_DIR)/font.o: $(BUILD)/font_data.h

# kmain.o включает сгенерированный logo.h — зависимость объявляем явно:
# .d-файлы (список заголовков) появляются только после ПЕРВОЙ компиляции,
# а на чистом build/ заголовок обязан быть создан раньше. Зависимость
# init.o от cat.h стоит ниже, рядом с правилом user/%.o — см. там.
$(KOBJ_DIR)/kmain.o: $(BUILD)/logo.h

$(KOBJ_DIR)/%.o: %.asm | $(KOBJ_DIR)
	$(NASM) -f elf32 -o $@ $<

$(BUILD)/kernel.elf: $(KOBJS) kernel/kernel.ld
	$(LD) $(LDFLAGS) -T kernel/kernel.ld -o $@ $(KOBJS) $(LIBGCC)
	@# Контроль договорённости: stage2 прыгает на 0x100000 — проверяем через
	@# nm, что entry действительно оказался там, а не полагаемся на удачу.
	@test "$$(nm $@ | awk '$$3=="_start"{print $$1}')" = "00100000" || \
	  (echo "ОШИБКА: _start не на 0x100000:"; nm $@ | grep ' _start$$'; exit 1)
	@nm $@ | awk '$$3=="_start"{print "  kernel.elf: _start = 0x"$$1}'

$(BUILD)/kernel.bin: $(BUILD)/kernel.elf
	$(OBJCOPY) -O binary $< $@

# --- libc пользовательских программ (Этап 8) ------------------------------
# Своя «малая libc»: _start, syscall-обёртки, строковые, stdio. Собирается
# ТЕМИ ЖЕ флагами, что ядро (-m32 -ffreestanding -nostdinc), но include'ы —
# свои (libc/include): хостовых заголовков не видит НИКТО, поэтому «наша
# libc» никогда не сворачивается в системную молча.
# SIMPLIFIED: без malloc/SYS_brk — появится с первым нужным потребителем.
LIBC_OBJDIR := $(BUILD)/libc
LIBC_OBJS   := \
	$(LIBC_OBJDIR)/start.o \
	$(LIBC_OBJDIR)/syscall.o \
	$(LIBC_OBJDIR)/string.o \
	$(LIBC_OBJDIR)/stdio.o \
	$(LIBC_OBJDIR)/pwd.o \
	$(LIBC_OBJDIR)/net.o

$(LIBC_OBJDIR):
	mkdir -p $@

$(LIBC_OBJDIR)/%.o: libc/src/%.asm | $(LIBC_OBJDIR)
	$(NASM) -f elf32 -o $@ $<

$(LIBC_OBJDIR)/%.o: libc/src/%.c | $(LIBC_OBJDIR)
	$(CC) $(CFLAGS) -Ilibc/include -MMD -MP -c -o $@ $<

# --- TLS 1.2 для https:// (Этап 13.14) ------------------------------------
# TLS — часть libc, но НЕ входит в LIBC_OBJS: его файловые буферы (rx/hs/
# app/tx ≈ 55 КиБ BSS) нужны только curl, а линковать их в /bin/hello или
# /bin/ls — пустая трата места на диске. Поэтому у $(USER_BINDIR)/curl
# СВОЁ правило линковки (паттерн-правило ниже такое не умеет), а эти
# объекты собираются тем же правилом libc/src/%.c, что и прочая libc.
TLS_OBJS := \
	$(LIBC_OBJDIR)/tls.o    \
	$(LIBC_OBJDIR)/x509.o   \
	$(LIBC_OBJDIR)/p256.o   \
	$(LIBC_OBJDIR)/bignum.o \
	$(LIBC_OBJDIR)/sha256.o \
	$(LIBC_OBJDIR)/sha512.o \
	$(LIBC_OBJDIR)/aes.o    \
	$(LIBC_OBJDIR)/gcm.o

# --- пользовательские программы (Этапы 7-8) --------------------------------
# Путь: .S -> объект (nasm), .c -> объект (gcc + своя libc) -> ET_EXEC по
# user/user.ld (база 0x40000000, ENTRY(_start) из libc/src/start.asm).
# Готовые бинарники складываются в build/bin/, А НЕ в rootfs/ (rootfs —
# «источник», его не должна трогать сборка); mkfs.py забирает их флагом
# --install путь-в-ФС=файл-на-хосте, а su/rudo — ещё и --suid: им
# дописывается бит 04000 setuid (§12.19), иначе они не смогут поднять
# uid при запуске от непривилегированного пользователя.
USER_OBJDIR := $(BUILD)/user
USER_BINDIR := $(BUILD)/bin

# init.o включает сгенерированный cat.h — зависимость объявляем явно:
# .d-файл появляется только после ПЕРВОЙ компиляции, а на чистом build/
# cat.h обязан быть создан раньше компиляции.
# Строка стоит именно ЗДЕСЬ, а не рядом с зависимостью kmain.o: USER_OBJDIR
# объявлен через :=, и до этой строки он раскрылся бы в пустую строку —
# получилась бы мишень "/init.o" в корне ФС, которую make собирал бы по
# этому правилу (поймано: cat.h не создавался и компиляция падала).
$(USER_OBJDIR)/init.o: $(BUILD)/cat.h

$(USER_OBJDIR) $(USER_BINDIR):
	mkdir -p $@

$(USER_OBJDIR)/%.o: user/%.S | $(USER_OBJDIR)
	$(NASM) -f elf32 -o $@ $<

$(USER_OBJDIR)/%.o: user/%.c | $(USER_OBJDIR)
	$(CC) $(CFLAGS) -Ilibc/include -I$(BUILD) -Ikernel/include -MMD -MP -c -o $@ $<
# -Ikernel/include стоит ПОСЛЕДНИМ и нужен ровно одному заголовку:
# kernel/include/version.h — единственный источник версии RedCatOS (его же
# читают kmain и /proc/version). Без него `echo --version` и `reboot
# --version` пришлось бы врать строкой-дубликатом. Порядок каталогов
# важен: в kernel/include есть одноимённые с libc строковые/syscall'овые
# заголовки, и пользовательский код обязан брать ТОЛЬКО свои.

# libc-объекты линкуются напрямую (не архивом): ld вытащит из .a только
# «нужные», а _start никем не вызывается — ENTRY в user.ld не гарантирует
# вытягивание из архива. Явный список надёжнее и нагляднее для учебника.
#
# $(STRIP) обязателен: CFLAGS содержат -g, а лимит файла SFS — 268 КиБ
# ((256+12) блоков по 1 КиБ, tools/mkfs.py MAX_FILE). curl со встроенной
# TLS-криптой весил 292 КиБ и не проходил в образ, stripped — 67 КиБ.
# Символы userland'у нигде не нужны: `make debug` отлаживает ядро
# (build/kernel.elf), а не пользовательские программы.
$(USER_BINDIR)/%: $(USER_OBJDIR)/%.o $(LIBC_OBJS) user/user.ld | $(USER_BINDIR)
	$(LD) -m elf_i386 -T user/user.ld -o $@ $< $(LIBC_OBJS)
	$(STRIP) $@

# curl линкуется с TLS: крипта грузится только в него (см. TLS_OBJS выше).
# Явное правило перекрывает паттерн-правило для этой цели.
$(USER_BINDIR)/curl: $(USER_OBJDIR)/curl.o $(LIBC_OBJS) $(TLS_OBJS) user/user.ld | $(USER_BINDIR)
	$(LD) -m elf_i386 -T user/user.ld -o $@ $< $(LIBC_OBJS) $(TLS_OBJS)
	$(STRIP) $@

# sysupdate (Этап 16) — автообновление: транспорт делегирован /bin/curl
# (запускается дочерним процессом), а из libc нужен только sha256 для
# сверки скачанного с манифестом. TLS-объекты НЕ линкуем: крипта живёт
# в curl, повторно тащить её в второй бинарник — пустой вес на диске.
$(USER_BINDIR)/sysupdate: $(USER_OBJDIR)/sysupdate.o $(LIBC_OBJS) $(LIBC_OBJDIR)/sha256.o user/user.ld | $(USER_BINDIR)
	$(LD) -m elf_i386 -T user/user.ld -o $@ $< $(LIBC_OBJS) $(LIBC_OBJDIR)/sha256.o
	$(STRIP) $@

USER_BINS := $(USER_BINDIR)/hello \
             $(USER_BINDIR)/echo  \
             $(USER_BINDIR)/cat   \
             $(USER_BINDIR)/ls    \
             $(USER_BINDIR)/sh    \
             $(USER_BINDIR)/pwd    \
             $(USER_BINDIR)/mkdir  \
             $(USER_BINDIR)/rmdir  \
             $(USER_BINDIR)/touch  \
             $(USER_BINDIR)/sleep  \
             $(USER_BINDIR)/clear  \
             $(USER_BINDIR)/yes    \
             $(USER_BINDIR)/rm     \
             $(USER_BINDIR)/cp     \
             $(USER_BINDIR)/mv     \
             $(USER_BINDIR)/wc     \
             $(USER_BINDIR)/head   \
             $(USER_BINDIR)/tail   \
             $(USER_BINDIR)/grep   \
             $(USER_BINDIR)/ed     \
             $(USER_BINDIR)/vim    \
             $(USER_BINDIR)/id     \
             $(USER_BINDIR)/systemconf \
             $(USER_BINDIR)/userscontrol \
             $(USER_BINDIR)/login   \
             $(USER_BINDIR)/su      \
             $(USER_BINDIR)/rudo    \
             $(USER_BINDIR)/shutdown \
             $(USER_BINDIR)/reboot  \
             $(USER_BINDIR)/poweroff \
             $(USER_BINDIR)/halt    \
             $(USER_BINDIR)/curl    \
             $(USER_BINDIR)/cc      \
             $(USER_BINDIR)/sysupdate \
             $(USER_BINDIR)/init    \
             $(USER_BINDIR)/gui

# gui (Этап 27) — окно логина + десктоп с меню «Пуск» + терминал поверх
# /bin/sh. Линкуется отдельно от паттерн-правила ниже, потому что тянет
# шрифт: рисуем глифы сами в LFB, «взять» font.o из ядра нельзя (там свой
# набор флагов). Собираем kernel/drivers/font.c ПОД USER-флагами
# (правило font.o стоит ниже) и добавляем этот объект в строку линковки.
$(USER_BINDIR)/gui: $(USER_OBJDIR)/gui.o $(USER_OBJDIR)/font.o $(LIBC_OBJS) user/user.ld | $(USER_BINDIR)
	$(LD) -m elf_i386 -T user/user.ld -o $@ $< $(USER_OBJDIR)/font.o $(LIBC_OBJS)
	$(STRIP) $@
# font_user.o — kernel/drivers/font.c под пользовательскими флагами.
# В kernel/ шрифт ищет в build/font_data.h — путь тот же, но здесь нужен
# -Ilibc/include (stdint.h из libc), а НЕ системные заголовки ядра.
$(USER_OBJDIR)/font.o: kernel/drivers/font.c $(BUILD)/font_data.h | $(USER_OBJDIR)
	$(CC) $(CFLAGS) -Ilibc/include -I$(BUILD) -Ikernel/include -MMD -MP -c -o $@ $<

# --- корневая ФС (Этап 6) ---------------------------------------------------
# rootfs/ — «источник истины»: поправили файл в каталоге — образ пересобрался
# (в prereqs идут все файлы каталога, найденные find'ом). Бинарники Этапа 7+
# добавляются через --install (см. выше).
SFS_IMG    := $(BUILD)/sfs.img
ROOTFS     := rootfs
ROOTFS_DEPS := $(shell find $(ROOTFS) -type f 2>/dev/null)

# Интерпретируемый C: тестовые программки ложатся в образ как /cc-tests/*.c
# (см. cc-test) — гостевая батарея гоняет /bin/cc именно по ним.
CC_TEST_FILES := $(wildcard tests/cc/guest/*.c)

# boot/kernel.bin (Этап 25) ставится в образ той же командой --install,
# каким mkupdate кладёт его в пакет: свежая установка обязана быть
# БАЙТ-В-БАЙТ идентична репозиторию, иначе update-net-test увидит
# «файлов различается: 1» уже на чистом диске.
$(SFS_IMG): tools/mkfs.py $(ROOTFS_DEPS) $(USER_BINS) $(CC_TEST_FILES) \
            $(BUILD)/kernel.bin | $(BUILD)
	$(PYTHON) tools/mkfs.py --root $(ROOTFS) --size-mb 8 --out $@ \
	    $(foreach b,$(USER_BINS),--install bin/$(notdir $(b))=$(b)) \
	    $(foreach t,$(CC_TEST_FILES),--install cc-tests/$(notdir $(t))=$(t)) \
	    --install boot/kernel.bin=$(BUILD)/kernel.bin \
	    --suid bin/su --suid bin/rudo

$(QEMU_DISK): $(BUILD)/boot.bin $(BUILD)/stage2.bin $(BUILD)/kernel.bin \
              $(SFS_IMG) tools/mkimage.py
	$(PYTHON) tools/mkimage.py --boot $(BUILD)/boot.bin \
	    --stage2 $(BUILD)/stage2.bin --kernel $(BUILD)/kernel.bin \
	    --sfs $(SFS_IMG) --entry 0x100000 --out $@

$(BUILD):
	mkdir -p $(BUILD)

# --- запуск -----------------------------------------------------------------
run: $(QEMU_DISK)
	$(QEMU) $(QEMU_FLAGS) $(QEMU_NET)

# Запуск с картой AMD PCnet (Am79C973) — той самой, что есть в
# VirtualBox (docs §13): так можно посмотреть второй драйвер в QEMU.
run-pcnet: $(QEMU_DISK)
	$(QEMU) $(QEMU_FLAGS) $(QEMU_NET_PCNET)

# Загрузка образа в виртуалку «как у всех»: BIOS берёт CD (El Torito), а
# корень ядро находит на ДИСКЕ (слот 0 в переборе ata) — sfs: mounted on
# ata0, поэтому запись файлов работает, а сам ISO остаётся нетронутым.
# Расклад: диск = primary master, CD = primary slave — тот самый, на
# котором поймали баг IDENTIFY (§12.16); в VirtualBox это IDE-0-0 + IDE-0-1.
# Чистый ISO без диска — это read-only live-CD: см. цель iso-test.
# ISO собирается только если его ещё нет: disk.img не пересобирается,
# поэтому то, что ты написал в прошлый раз, переживает перезапуск (как в
# обычной виртуалке). Начисто: make clean && make run-iso.
run-iso: $(QEMU_DISK)
	@test -f $(ISO) || $(MAKE) --no-print-directory iso
	$(QEMU) $(QEMU_FLAGS) $(QEMU_NET) -drive file=$(ISO),media=cdrom,if=ide -boot d

# GDB: в другом терминале  gdb -x scripts/gdbinit
#   -s = слушать tcp::1234, -S = стартовать с остановки (ждём gdb)
debug: $(QEMU_DISK)
	$(QEMU) $(QEMU_FLAGS) -s -S

# --- смоук-тест -------------------------------------------------------------
# Головная (без дисплея) сборка с интерактивным вводом:
#   · serial → build/test.log      (вывод гостя, его проверяют grep'ы);
#   · monitor stdin ← tools/type.py (печатает команды шелла через sendkey:
#     клавиатура гостя видит настоящие IRQ1 — шелл и не подозревает);
#   · команды списка сначала разворачивает MAKE, потом type.py — поэтому
#     доллар в команде пишется как $$: запись '$$d' доходит до гостя как
#     "$d". Просто '$d' make прочитает как переменную $(d), подставит
#     пустоту, а type.py, не найдя ни одной клавиши, не шлёт и Enter:
#     строка исчезает из теста без единой видимой ошибки;
#   · монитор обязан владеть stdio, чтобы читать пайп; stdout монитора
#     уходит в qemu-mon.log (там видны ошибки имен клавиш при отладке).
# Таймаут 120 с: загрузка ~3 с + печать команд Этапа 9/10 ~30 с +
# su/rudo-секция ~15 с (печать + парольные паузы) + самопроверки + запас.
# Ожидаемая цепочка:
#   MBR -> stage2 (PM, paging, e820) -> ядро (GDT/IDT/PIC/PIT)
#        -> pmm/vmm/heap -> hello -> int3 -> ticks
#        -> kbd/tty/ata/KDB -> SFS/VFS (ls, cat) -> процессы (Этап 7)
#        -> утилиты echo/cat/ls на libc (Этап 8)
#        -> /bin/sh: пайп/редирект/история/cd/exit (Этап 9)
#        -> coreutils + учётки: mkdir/rm/mv/wc/head/tail/grep/sleep
#           + userscontrol/login/id (Этап 10) — включая смену uid и
#           приглашение C:\home\bob в вложенном шелле
#        -> ed: построчный редактор (правка файла, h/a/i/d/p/w/q)
#        -> userscontrol (§12.20): list/карточка/add/passwd(интерактивно)/del/
#           rudoers_add, отказ root'у на удаление себя и отказ bob'у на
#           смену пароля, после смены пароля новым hunter3 входят и login, и su
#        -> su/rudo (§12.19): root->alex, отказ до /etc/rudoers, право
#           после (rudoers_add: выдаёт root, отрицательные root/already/
#           nosuch, bob'у извне отказано, alex — сам из rudoers, wc),
#           неверный пароль, alex->root по rudoers, возвраты exit
# Тест пишет в гостевую ФС (echo >, mkdir, rm, userscontrol), а QEMU работает
# с disk.img напрямую — без пересборки от предыдущего прогона в образе
# остаётся след («bob уже существует»). Поэтому каждый запуск идёт с
# ЧИСТЫМ образом: удаляем sfs.img/диск и сразу пересобираем их из rootfs.
# Размер /home в проверке 128 байт (был 96): слот от удалённого delme
# освобождён — в /home снова только bob, — но размер файла каталога SFS
# не ужимает, он уменьшается лишь truncate'ом (§6.4).
# Пересборка сделана внутри рецепта (а не вторым prereq), чтобы удаление и
# сборка не разъехались при make -j.
.PHONY: fresh-image
fresh-image:
	@rm -f $(SFS_IMG) $(QEMU_DISK)

test: fresh-image
	@$(MAKE) --no-print-directory $(QEMU_DISK)
	@mkdir -p $(BUILD)
	@echo "== QEMU smoke test (headless, type.py вводит команды) =="
	@$(PYTHON) tools/type.py --wait 3 \
	    'root'                     \
	    '{ret}'                    \
	    'echo pipe-test | cat'   \
	    'echo saved-42 > /t.txt' \
	    'cat /t.txt'             \
	    'cat < /t.txt'           \
	    'echo more-77 >> /t.txt' \
	    'cat /t.txt'             \
	    'history'                \
	    '{up}{up}'               \
	    'cd /etc'                \
	    'exit'                   \
	    '{wait 1}'               \
	    'mkdir /d1'              \
	    'mkdir /d1/sub'          \
	    'rmdir /d1'              \
	    'rmdir /d1/sub'          \
	    'rmdir /d1'              \
	    'touch /f1.txt'          \
	    'echo stage10-ok > /f1.txt' \
	    'cat /f1.txt'            \
	    'cp /f1.txt /f2.txt'     \
	    'mv /f2.txt /f3.txt'     \
	    'cat /f3.txt'            \
	    'rm /f3.txt /f1.txt'     \
	    'wc /hello.txt'          \
	    'head -n 3 /big.txt'     \
	    'tail -n 3 /big.txt'     \
	    'head -c 2 -n 1 /big.txt > /h1.txt' \
	    'wc -c /h1.txt'          \
	    'tail -n 1 -c 2 /big.txt > /h2.txt' \
	    'wc -c /h2.txt'          \
	    'head -n'                \
	    'tail -c'                \
	    'grep Hello /hello.txt'  \
	    'ed /e1.txt'             \
	    'h'                      \
	    'a'                      \
	    'alpha line'             \
	    'beta line'              \
	    '.'                      \
	    '1i'                     \
	    'top line'               \
	    '.'                      \
	    'p'                      \
	    '$$d'                    \
	    '='                      \
	    'w'                      \
	    'q'                      \
	    'ed /hello.txt'          \
	    'p'                      \
	    'q'                      \
	    'grep top /e1.txt'       \
	    'grep beta /e1.txt'      \
	    'yes stage10yes | head -n 2' \
	    'sleep 1'                \
	    'id'                     \
	    'userscontrol bob hunter2 add' \
	    'login bob'              \
	    'hunter2'                \
	    'id'                     \
	    'pwd'                    \
	    'login'                  \
	    'exit'                   \
	    '{wait 1}'               \
	    'userscontrol list'      \
	    'userscontrol root'      \
	    'userscontrol bob'       \
	    'userscontrol'           \
	    'userscontrol bob hunter2' \
	    'userscontrol bob add'    \
	    'userscontrol list add'   \
	    'userscontrol bob passwd hunter3' \
	    'userscontrol bob passwd' \
	    'hunter3'                \
	    'hunter3'                \
	    'userscontrol delme hunter9 add' \
	    'userscontrol delme del' \
	    'userscontrol delme'     \
	    'userscontrol root del'  \
	    'login bob'              \
	    'hunter3'                \
	    'id'                     \
	    'userscontrol carol rudoers_add' \
	    'userscontrol bob passwd hunter3' \
	    'userscontrol list'      \
	    'exit'                   \
	    '{wait 1}'               \
	    'id'                     \
	    'ls /proc'               \
	    'cat /proc/version'      \
	    'cat /proc/uptime'       \
	    'cat /proc/meminfo'      \
	    'cat /proc/self'         \
	    'ls -l /'                \
	    'ls -l /hello.txt'       \
	    'ls -l /home'            \
	    'help'                   \
	    'dir'                    \
	    'DIR C:\ETC'             \
	    'wc -l C:\ETC\VERSION'   \
	    'echo copy-src > C:\c1.txt' \
	    'copy C:\c1.txt C:\c2.txt'  \
	    'type C:\c2.txt'         \
	    'del C:\c1.txt'          \
	    'del C:\c2.txt'          \
	    'md C:\tmpd'             \
	    'dir C:\'                \
	    'rd C:\tmpd'             \
	    'cls'                    \
	    'su --help'              \
	    'rudo --help'            \
	    'userscontrol alex secret9 add' \
	    'su alex'                \
	    'id'                     \
	    'rudo id'                \
	    'su bob'                 \
	    'hunter3'                \
	    'id'                     \
	    'exit'                   \
	    'exit'                   \
	    'userscontrol alex rudoers_add' \
	    'userscontrol root rudoers_add' \
	    'userscontrol alex rudoers_add' \
	    'userscontrol nosuch rudoers_add' \
	    'userscontrol max9 add'  \
	    'wc -l /etc/rudoers'     \
	    'su alex'                \
	    'rudo id'                \
	    'wrongpw'                \
	    'rudo id'                \
	    'secret9'                \
	    'userscontrol max9 rudoers_add' \
	    'su'                     \
	    'secret9'                \
	    'id'                     \
	    'exit'                   \
	    'exit'                   \
	    'systemconf cursor'         \
	    'systemconf cursor disable' \
	    'systemconf cursor'         \
	    'systemconf cursor badarg'  \
	    'systemconf cursor enable'  \
	    'systemconf cursor'         \
	    'systemconf updates autoupdate'      \
	    'systemconf updates autoupdate yes'  \
	    'grep auto /etc/update.conf'         \
	    'sysupdate --boot'                   \
	    'systemconf updates autoupdate no'   \
	    'systemconf updates autoupdate'      \
	    'grep auto /etc/update.conf'         \
	    'systemconf updates update'          \
	    'systemconf updates badarg'          \
	    'cp /bin /nodir'         \
	    'echo -n no-nl-end'      \
	    'echo -e tab-one\ttwo'   \
	    'echo -e o=\101 h=\x41 caf\u00e9' \
	    'echo -e keep\c-drop'    \
	    'echo -q opt'            \
	    'echo --help'            \
	    'echo --version'         \
	    'sleep 30'               \
	    '{wait 1}'               \
	    '{noenter}{ctrl-c}'      \
	    'echo {ctrl-a}X'         \
	    'echo Z{ctrl-u}Q'        \
	    'echo qq{ctrl-w}X'       \
	    '{noenter}{ctrl-d}'      \
	    'reboot --help'          \
	    'poweroff --help'        \
	    'halt --help'            \
	    'shutdown --help'        \
	    'ls -l /dev'                \
	    'echo dev-goes-nowhere > /dev/null' \
	    'cat /dev/null'             \
	    'mkdir /dev/foo'            \
	    'touch /dev/x'              \
	    'head -c 4 /dev/zero > /zz' \
	    'wc -c /zz'                 \
	    'rm /zz'                    \
	    'cc'                        \
	    'int x = 6 * 7;'            \
	    'printf("cc-smoke: %d\n", x);' \
	    '{ret}'                     \
	    'cc /cc-tests/g1-showcase.c smoke' \
	    'curl --selftest'        \
	    'ls -l /etc/ssl'         \
	    'sysupdate --check'      \
	    '67'                     \
	    'vim --version'          \
	    'shutdown -k now'        \
	    'shutdown -k +5'         \
	    'shutdown'               \
	    2>/dev/null | \
	  timeout 150 $(QEMU) -m $(QEMU_MEM) \
	    -drive format=raw,file=$(QEMU_DISK),if=ide \
	    -display none -serial file:$(BUILD)/test.log -monitor stdio \
	    > $(BUILD)/qemu-mon.log 2>&1 || true
	@grep -q "stage2: protected mode 32-bit" $(BUILD)/test.log && \
	 grep -q "e820 map collected"            $(BUILD)/test.log && \
	 grep -q "pmm:"                          $(BUILD)/test.log && \
	 grep -q "vmm: identity 4K pages"        $(BUILD)/test.log && \
	 grep -q "heap: .* KiB arena"            $(BUILD)/test.log && \
	 grep -q "reused freed block"            $(BUILD)/test.log && \
	 grep -q "hello from kernel"             $(BUILD)/test.log && \
	 grep -q "int3 passed"                   $(BUILD)/test.log && \
	 grep -q "tick 5"                        $(BUILD)/test.log && \
	 grep -q "kbd: PS/2 scancode set 1"      $(BUILD)/test.log && \
	 grep -q "tty: canonical mode"           $(BUILD)/test.log && \
	 grep -q "MBR signature 55aa"            $(BUILD)/test.log && \
	 grep -q 'line captured = "hi"'          $(BUILD)/test.log && \
	 grep -q "eax=11111111"                  $(BUILD)/test.log && \
	 grep -q "sfs: mounted"                  $(BUILD)/test.log && \
	 grep -q 'vfs: read /hello.txt'          $(BUILD)/test.log && \
	 grep -q 'vfs: read /big.txt: .*(match)' $(BUILD)/test.log && \
	 grep -q 'vfs: lookup /nope = -2'        $(BUILD)/test.log && \
	 grep -q "stage 5 done"                  $(BUILD)/test.log && \
	 grep -q "stage 6 done"                  $(BUILD)/test.log && \
	 grep -q "proc: scheduler online"        $(BUILD)/test.log && \
	 grep -q "spawn /bin/hello -> pid 1"     $(BUILD)/test.log && \
	 grep -q "hello from ring 3"             $(BUILD)/test.log && \
	 grep -q "hello from child"              $(BUILD)/test.log && \
	 grep -q "proc: fork 1 -> pid 2"         $(BUILD)/test.log && \
	 grep -q "proc: pid 2 exited with code 0" $(BUILD)/test.log && \
	 grep -q "parent: child reaped"          $(BUILD)/test.log && \
	 grep -q "stage 7 done: reaped pid 1, exit code 0" $(BUILD)/test.log && \
	 grep -q "stage 8: userland utilities"    $(BUILD)/test.log && \
	 grep -q "hello from RedCatOS libc$$"        $(BUILD)/test.log && \
	 grep -q "Hello from RedCatOS SFS!$$"        $(BUILD)/test.log && \
	 grep -qP 'bin/\e\[0m$$'                    $(BUILD)/test.log && \
	 grep -qP 'root/\e\[0m$$'                   $(BUILD)/test.log && \
	 grep -q "stage 8: /bin/ls exited with 0" $(BUILD)/test.log && \
	 grep -q "stage 8 done: echo/cat/ls via libc" $(BUILD)/test.log && \
	 grep -q "stage 11: spawning /bin/init"       $(BUILD)/test.log && \
	 grep -q "init: RedCatOS starting (pid "           $(BUILD)/test.log && \
	 grep -q "rc: filesystem mounted$$"            $(BUILD)/test.log && \
	 grep -q "rc: system ready$$"                  $(BUILD)/test.log && \
	 grep -qF "init: \etc\rc done, spawning \bin\sh" $(BUILD)/test.log && \
	 grep -q "init: shell exited with 0, respawning" $(BUILD)/test.log && \
	 grep -qF 'C:\>'                            $(BUILD)/test.log && \
	 grep -q "pipe-test$$"                        $(BUILD)/test.log && \
	 test "$$(grep -c 'saved-42$$' $(BUILD)/test.log)" = "4" && \
	 test "$$(grep -c 'more-77$$'  $(BUILD)/test.log)" = "2" && \
	 grep -qE "[0-9]+  echo more-77 >> /t.txt"    $(BUILD)/test.log && \
	 grep -qF "C:\etc"                         $(BUILD)/test.log && \
	 grep -q "rmdir: /d1: failed to remove"       $(BUILD)/test.log && \
	 grep -qF "userscontrol: created 'bob' (uid 1000), home \home\bob" $(BUILD)/test.log && \
	 grep -qE "NAME +UID +GID +HOME"               $(BUILD)/test.log && \
	 grep -qE 'root +0 +0 +\\root +\\bin\\sh +none'   $(BUILD)/test.log && \
	 grep -qE 'bob +1000 +1000 +\\home\\bob +\\bin\\sh +set' $(BUILD)/test.log && \
	 grep -q "name: root"                           $(BUILD)/test.log && \
	 grep -q "uid: 0 (gid 0)"                       $(BUILD)/test.log && \
	 grep -q "password: none"                       $(BUILD)/test.log && \
	 grep -q "uid: 1000 (gid 1000)"                 $(BUILD)/test.log && \
	 grep -qF "home: \home\bob"                      $(BUILD)/test.log && \
	 test "$$(grep -c 'password for .bob. changed' $(BUILD)/test.log)" = "2" && \
	 test "$$(grep -c 'usage: userscontrol list'    $(BUILD)/test.log)" = "2" && \
	 grep -q "userscontrol: user 'bob' already exists" $(BUILD)/test.log && \
	 grep -q "userscontrol: 'list' is not a valid user name" $(BUILD)/test.log && \
	 grep -qF "userscontrol: created 'delme' (uid 1001), home \home\delme" $(BUILD)/test.log && \
	 grep -q "userscontrol: removed 'delme' (uid 1001)" $(BUILD)/test.log && \
	 grep -q "userscontrol: user 'delme' not found" $(BUILD)/test.log && \
	 grep -q "userscontrol: cannot remove the root account" $(BUILD)/test.log && \
	 grep -q "userscontrol: only root can change passwords" $(BUILD)/test.log && \
	 test "$$(grep -c 'stage10-ok$$'   $(BUILD)/test.log)" = "2" && \
	 test "$$(grep -c 'stage10yes$$'   $(BUILD)/test.log)" = "2" && \
	 test "$$(grep -c 'uid=0(root) gid=0$$' $(BUILD)/test.log)" = "4" && \
	 grep -q " /hello.txt$$"                      $(BUILD)/test.log && \
	 grep -q "line 02: 0123456789 abcdefghijklmnopqrstuvwxyz" $(BUILD)/test.log && \
	 grep -q "line 59: 0123456789 abcdefghijklmnopqrstuvwxyz" $(BUILD)/test.log && \
	 grep -q "hello.txt:Hello from RedCatOS SFS!$$"  $(BUILD)/test.log && \
	 grep -q "2 /h1.txt$$"                         $(BUILD)/test.log && \
	 grep -q "2 /h2.txt$$"                         $(BUILD)/test.log && \
	 grep -q "head: option '-n' requires an argument" $(BUILD)/test.log && \
	 grep -q "tail: option '-c' requires an argument" $(BUILD)/test.log && \
	 ! grep -q "cannot open '-n'"                  $(BUILD)/test.log && \
	 ! grep -q "cannot open '-c'"                  $(BUILD)/test.log && \
	 grep -q "ed: line editor (h = help, q = quit)" $(BUILD)/test.log && \
	 grep -q "ed: /e1.txt: new file"                $(BUILD)/test.log && \
	 grep -q "append lines after the address"       $(BUILD)/test.log && \
	 grep -q "1:top line"                           $(BUILD)/test.log && \
	 grep -q "2:alpha line"                         $(BUILD)/test.log && \
	 grep -q "3:beta line"                          $(BUILD)/test.log && \
	 grep -qP '^\r2$$'                              $(BUILD)/test.log && \
	 grep -q "ed: /e1.txt: wrote 2 lines"           $(BUILD)/test.log && \
	 grep -q "1:Hello from RedCatOS SFS!"           $(BUILD)/test.log && \
	 grep -q "e1.txt:top line"                      $(BUILD)/test.log && \
	 ! grep -q "e1.txt:beta"                        $(BUILD)/test.log && \
	 test "$$(grep -c 'uid=1000(bob) gid=1000$$' $(BUILD)/test.log)" = "3" && \
	 grep -qF 'C:\home\bob>'               $(BUILD)/test.log && \
	 test "$$(grep -c 'home\\bob$$'    $(BUILD)/test.log)" = "3" && \
	 grep -q "RedCatOS version 0.11"                  $(BUILD)/test.log && \
	 grep -q "MemTotal:"                           $(BUILD)/test.log && \
	 grep -q "uptime$$"                            $(BUILD)/test.log && \
	 grep -qE "Name:[[:space:]]+cat"               $(BUILD)/test.log && \
	 grep -qE "^[^a-zA-Z]*[0-9]+\.[0-9]+$$"        $(BUILD)/test.log && \
	 grep -q -- "drwxr-xr-x   2 root"             $(BUILD)/test.log && \
	 grep -q -- "-rw-r--r--   1 root"             $(BUILD)/test.log && \
	 grep -qE "drwxr-xr-x +3 root +root +128 home" $(BUILD)/test.log && \
	 grep -qF "dir type copy move del cls md rd"  $(BUILD)/test.log && \
	 grep -qP '^\r?big\.txt$$'                    $(BUILD)/test.log && \
	 grep -qP '^\r?resolv\.conf$$'                $(BUILD)/test.log && \
	 grep -qF '1 C:\ETC\VERSION'                   $(BUILD)/test.log && \
	 test "$$(grep -cF 'copy-src' $(BUILD)/test.log)" = "2" && \
	 grep -qP '34mtmpd/\e\[0m$$'                 $(BUILD)/test.log && \
	 grep -qE "drwxr-xr-x +2 root +root +64 bob"  $(BUILD)/test.log && \
	 grep -q "cp: /bin: is a directory"           $(BUILD)/test.log && \
	 grep -q "no-nl-end"                          $(BUILD)/test.log && \
	 grep -qP 'tab-one\ttwo$$'                    $(BUILD)/test.log && \
	 grep -q 'o=A h=A café$$'                     $(BUILD)/test.log && \
	 grep -qP 'keep\['                            $(BUILD)/test.log && \
	 ! grep -q "keep-drop"                        $(BUILD)/test.log && \
	 grep -qP '^\r\-q opt$$'                      $(BUILD)/test.log && \
	 grep -q "Usage: echo"                        $(BUILD)/test.log && \
	 grep -q "echo (RedCatOS) 0.11"               $(BUILD)/test.log && \
	 grep -q "Usage: reboot"                      $(BUILD)/test.log && \
	 grep -q "Usage: poweroff"                    $(BUILD)/test.log && \
	 grep -q "Usage: halt"                        $(BUILD)/test.log && \
	 grep -q "Usage: shutdown"                    $(BUILD)/test.log && \
	 grep -qF "tls selftest: OK"                  $(BUILD)/test.log && \
	 grep -q "cert.pem"                           $(BUILD)/test.log && \
	 grep -q "shutdown: (-k) the system would go down for poweroff$$" $(BUILD)/test.log && \
	 grep -q "shutdown: (-k) the system would go down for poweroff in 5 minute(s)" $(BUILD)/test.log && \
	 grep -q "reboot: power off requested by pid"  $(BUILD)/test.log && \
	 grep -q "power: ACPI power-off via port 0x0604" $(BUILD)/test.log && \
	 grep -q "power: PM1a_CNT = 0x0604 (из ACPI FADT)" $(BUILD)/test.log && \
	 ! grep -q "shutdown ports ignored"          $(BUILD)/test.log && \
	 test "$$(grep -c 'cursor: enabled'  $(BUILD)/test.log)" = "2" && \
	 test "$$(grep -c 'cursor: disabled' $(BUILD)/test.log)" = "1" && \
	 grep -q "mouse pointer and wheel scrolling disabled" $(BUILD)/test.log && \
	 grep -q "mouse pointer and wheel scrolling enabled"  $(BUILD)/test.log && \
	 grep -q "usage: systemconf cursor enable"            $(BUILD)/test.log && \
	 test "$$(grep -c 'updates: autoupdate no' $(BUILD)/test.log)" = "2" && \
	 grep -q "updates: autoupdate enabled"                 $(BUILD)/test.log && \
	 grep -q ":auto yes$$"                                 $(BUILD)/test.log && \
	 grep -q "проверка при загрузке пропущена"              $(BUILD)/test.log && \
	 grep -q "updates: autoupdate disabled"                $(BUILD)/test.log && \
	 grep -q ":auto no$$"                                  $(BUILD)/test.log && \
	 test "$$(grep -cF 'sysupdate: нет связи с репозиторием (curl, код 6)' $(BUILD)/test.log)" = "2" && \
	 grep -qF "sh: 67: command not found"                  $(BUILD)/test.log && \
	 grep -qF "systemconf updates update|autoupdate"       $(BUILD)/test.log && \
	 grep -q "init: first session requires login"        $(BUILD)/test.log && \
	 grep -q "login: root"                               $(BUILD)/test.log && \
	 grep -q "Password: "                                $(BUILD)/test.log && \
	 grep -q "login: only root can switch users"         $(BUILD)/test.log && \
	 grep -q "exited with code 130"                $(BUILD)/test.log && \
	 grep -q "echo X"                              $(BUILD)/test.log && \
	 grep -q "ZQ"                                  $(BUILD)/test.log && \
	 grep -q "qqX"                                 $(BUILD)/test.log && \
	 test "$$(grep -c 'init: shell exited' $(BUILD)/test.log)" = "1" && \
	 grep -qF "Usage: su [user]"                   $(BUILD)/test.log && \
	 grep -qF "Usage: rudo [-u user] command"      $(BUILD)/test.log && \
	 grep -qF "userscontrol: created 'alex' (uid 1001), home \home\alex" $(BUILD)/test.log && \
	 grep -qF 'C:\>'                        $(BUILD)/test.log && \
	 grep -q "uid=1001(alex) gid=1001$$"           $(BUILD)/test.log && \
	 grep -q "rudo: alex is not in the rudoers file" $(BUILD)/test.log && \
	 grep -q "su: password for bob"                $(BUILD)/test.log && \
	 grep -q "su: password for alex"               $(BUILD)/test.log && \
	 grep -q "rudo: password for alex"             $(BUILD)/test.log && \
	 grep -q "rudo: 1 incorrect password attempt"  $(BUILD)/test.log && \
	 grep -qF "userscontrol: only a user from \etc\rudoers can grant rudoers rights" $(BUILD)/test.log && \
	 grep -qF "userscontrol: 'alex' added to \etc\rudoers" $(BUILD)/test.log && \
	 grep -qF "userscontrol: root is always in \etc\rudoers" $(BUILD)/test.log && \
	 grep -qF "userscontrol: user 'alex' is already in \etc\rudoers" $(BUILD)/test.log && \
	 grep -q "userscontrol: user 'nosuch' not found" $(BUILD)/test.log && \
	 grep -q "18 /etc/rudoers$$"                 $(BUILD)/test.log && \
	 grep -qF "userscontrol: 'max9' added to \etc\rudoers" $(BUILD)/test.log && \
	 grep -q "mkdir: /dev/foo: Read-only file system" $(BUILD)/test.log && \
	 grep -q "touch: /dev/x: Read-only file system"   $(BUILD)/test.log && \
	 grep -q "crw-rw-rw-.* 0 null$$"                  $(BUILD)/test.log && \
	 grep -q "crw-rw-rw-.* 0 zero$$"                  $(BUILD)/test.log && \
	 grep -q "4 /zz$$"                               $(BUILD)/test.log && \
	 grep -qF 'cc> int x = 6 * 7;'                   $(BUILD)/test.log && \
	 grep -qF "cc-smoke: 42"                         $(BUILD)/test.log && \
	 grep -qF "sysupdate: авто-проверка выключена"   $(BUILD)/test.log && \
	 grep -qF "sysupdate: нет связи с репозиторием (curl, код 6)" $(BUILD)/test.log && \
	 grep -qF "vim 1.0 (RedCatOS stage 37; Vim-compatible, SIMPLIFIED)" $(BUILD)/test.log && \
	 grep -qF "пока!"                                $(BUILD)/test.log && \
	 grep -qF "cc-g1: args=2 first=smoke"            $(BUILD)/test.log && \
	 grep -qF "cc-g1: fib(10)=55"                    $(BUILD)/test.log && \
	 grep -qF "cc-g1: switch=two"                    $(BUILD)/test.log && \
	 echo "TEST: PASS" || \
	 (echo "TEST: FAIL — build/test.log:"; cat $(BUILD)/test.log; exit 1)

# --- проверка питания вживую ------------------------------------------------
# Команды reboot/poweroff/halt в основном тесте проверяются ТОЛЬКО по выводу
# (--help, shutdown -k): после того как машина реально ушла вниз, проверять
# в том же прогоне уже нечего, а ставить их в середину теста нельзя — они
# перезапустили бы гостя и порвали все остальные проверки.
#
# Главное, что здесь меряется, — не слова в логе, а судьба самой машины.
# type.py заканчивает каждый прогон командой `quit`, поэтому обычный прогон
# НЕ доказывает выключение: QEMU завершился бы по `quit` даже от зависшего
# poweroff. Именно так прятался баг «машина зависла»: в логе обрыв на строке
# «ACPI power-off», все grep'ы зелёные, а QEMU продолжал работать.
# tools/power_check.py `quit` не шлёт вообще — выйти сам он может только по
# велению гостя, и это и есть проверка.
#
# Прогоны:
#   1) poweroff с диска — QEMU обязан выключиться САМ; в логе видно, что
#      PM1a_CNT взят из ACPI FADT прошивки, а не зашит в образ;
#   2) poweroff с CD — тот же путь в окружении «корень только для чтения»
#      (загрузка с El Torito);
#   3) reboot — машина обязана ДОЖИТЬ, а в логе — ДВЕ строки
#      «stage2: protected mode» (одна загрузка даёт ровно одну) плюс
#      dry-run `shutdown -r -k now`;
#   4) halt — ОС останавливается, машина остаётся включённой.
# Отдельная цель, а не часть test: ~30 с к общему времени и своя
# чувствительность к таймингу (гость перезагружается сам).
test-power: $(QEMU_DISK) $(ISO_TEST)
	@echo "== Power test: poweroff с диска: машина должна выключиться САМА =="
	@$(PYTHON) tools/power_check.py --log $(BUILD)/poweroff.log \
	    --qemu $(QEMU) --mem $(QEMU_MEM) --disk $(QEMU_DISK) --timeout 30 \
	    --require "reboot: power off requested by pid" \
	    --require "power: PM1a_CNT = 0x0604 (из ACPI FADT)" \
	    --require "power: ACPI power-off via port 0x0604" \
	    --forbid "shutdown ports ignored" \
	    --cmd root --cmd '{ret}' --cmd poweroff
	@echo "POWER TEST: poweroff OK"
	@echo "== Power test: poweroff с CD: корень только для чтения =="
	@$(PYTHON) tools/power_check.py --log $(BUILD)/cd-poweroff.log \
	    --qemu $(QEMU) --mem $(QEMU_MEM) --iso $(ISO_TEST) --wait 4 --timeout 30 \
	    --require "ata: El Torito image at CD LBA" \
	    --require "sh: a.txt: Read-only file system" \
	    --require "power: ACPI power-off via port 0x0604" \
	    --forbid "shutdown ports ignored" \
	    --cmd root --cmd '{ret}' --cmd 'echo 1 > a.txt' --cmd 'poweroff'
	@echo "POWER TEST: poweroff от CD OK"
	@echo "== Power test: reboot: машина должна перезагрузиться =="
	@$(PYTHON) tools/power_check.py --log $(BUILD)/reboot.log \
	    --qemu $(QEMU) --mem $(QEMU_MEM) --disk $(QEMU_DISK) --timeout 25 \
	    --expect stay \
	    --require "shutdown: (-k) the system would go down for reboot" \
	    --require "reboot: restart requested by pid" \
	    --require "power: reset via port 0x0cf9" \
	    --require-count "stage2: protected mode 32-bit" 2 \
	    --cmd root --cmd '{ret}' --cmd 'shutdown -r -k now' --cmd reboot
	@echo "POWER TEST: reboot OK"
	@echo "== Power test: halt: ОС останавливается, машина остаётся =="
	@$(PYTHON) tools/power_check.py --log $(BUILD)/halt.log \
	    --qemu $(QEMU) --mem $(QEMU_MEM) --disk $(QEMU_DISK) --timeout 20 \
	    --expect stay \
	    --require "shutdown: (-k) the system would go down for halt" \
	    --require "reboot: halt requested by pid" \
	    --require "power: halted" \
	    --cmd root --cmd '{ret}' --cmd 'shutdown -k -H now' --cmd halt
	@echo "POWER TEST: halt OK"

# --- Login / Ctrl+C: две формы ведут себя по-разному -------------------------
# Пользовательский заказ: на НАЧАЛЬНОМ логине (gate-форма от init, §12.18)
# Ctrl+C обязан игнорироваться, а login, запущенный ВНУТРИ сеанса
# (`login root` из шелла, argv-форма) — обязан прерываться и возвращать
# в шелл.
#   1) gate: раньше Ctrl+C УБИВАЛ login с кодом 130, init респавнил шелл и
#      оператор попадал в root БЕЗ пароля. Причина — init у нас НЕ pid 1
#      (стадии 7–8 в kmain забирают pid 1–5, init получает pid 6), поэтому
#      старый гвардий `pid > 1` в task.c:wait_common его не пропускал, и
#      init регистрировал себя foreground-job → прерывание било по его
#      ребёнку — по login. Фикс: исключать по ppid (прямой потомок ядра
#      имеет ppid = 0), а не по угаданному номеру pid.
#   2) сеанс: job_parent записывает сам шелл (его ppid = init ≠ 0), так что
#      Ctrl+C штатно бьёт по дочернему login — здесь это и проверяем.
# Отдельная цель (по образцу test-power): своя последовательность логинов и
# своя чувствительность к таймингу — вплетать в большой test нельзя.
test-login: $(QEMU_DISK)
	@echo "== Login test: Ctrl+C на начальном логине игнорируется =="
	@$(PYTHON) tools/power_check.py --log $(BUILD)/login-gate.log \
	    --qemu $(QEMU) --mem $(QEMU_MEM) --disk $(QEMU_DISK) --timeout 30 \
	    --expect stay \
	    --require "GATE_CTRL_OK" \
	    --forbid "shell exited with 130" \
	    --cmd '{noenter}{ctrl-c}' --cmd '{wait 1}' \
	    --cmd root --cmd '{ret}' --cmd 'echo GATE_CTRL_OK'
	@echo "LOGIN TEST: gate Ctrl+C ignored OK"
	@echo "== Login test: Ctrl+C в сеансе прерывает login и возвращает в шелл =="
	@$(PYTHON) tools/power_check.py --log $(BUILD)/login-sess.log \
	    --qemu $(QEMU) --mem $(QEMU_MEM) --disk $(QEMU_DISK) --timeout 30 \
	    --expect stay \
	    --require "SIGINT -> job" \
	    --require "exited with code 130" \
	    --require "SESSION_CTRL_OK" \
	    --cmd root --cmd '{ret}' --cmd '{wait 1}' \
	    --cmd 'login root' --cmd '{wait 1}' \
	    --cmd '{noenter}{ctrl-c}' --cmd '{wait 1}' \
	    --cmd 'echo SESSION_CTRL_OK'
	@echo "LOGIN TEST: session Ctrl+C works OK"

# --- ISO (Этап 12) -----------------------------------------------------------
# El Torito — стандарт загрузки с CD. Грубая ошибка было бы подключать GRUB
# и делать «второй» путь загрузки: мы кладём в системную область ISO ТОТ ЖЕ
# disk.img, что и для запуска с HDD, а xorriso помечает его флагом
# -hard-disk-boot (эмуляция жёсткого диска: BIOS отдаёт секторы образа по
# обычному INT 13h и запускает наш MBR). Контракт загрузки остаётся один.
#
# Что пришлось починить ради этого (подробно — docs/01-architecture.md §12.6):
#   1) boot.asm: «mov si, msg_err_x; jmp fatal» писалось в одну строку, а в
#      NASM ';' — это КОММЕНТАРИЙ. jmp отбрасывался, все пять обработчиков
#      проваливались в последний, и ЛЮБАЯ ошибка печатала «kernel too big»;
#   2) расширения INT 13h (AH=41h/42h = LBA) SeaBIOS на El Torito-эмулируемом
#      диске НЕ поддерживает → загрузчик переведён на старый CHS (AH=08h +
#      AH=02h); иначе MBR падал с «ERR: no INT13h LBA»;
#   3) геометрию эмулируемого диска SeaBIOS берёт из таблицы разделов MBR
#      (CDEmu.chs = partitions[0].last). Таблицы не было → в полях CHS нули →
#      AH=08h возвращал spt=0 → read_sector делил LBA на ноль и зависал;
#   4) на CD нет IDE-диска: в ata.c появилась ATAPI-ветка (сектор 2048 байт,
#      команды SCSI через PACKET) + разбор El Torito-каталога, чтобы найти,
#      по какому смещению на CD лежит наш «диск».
ISO_DIR := $(BUILD)/iso-root
ISO      := $(BUILD)/redcatos.iso
# Тестовый ISO — ТОТ ЖЕ xorriso-рецепт, но собранный из обычного sfs,
# БЕЗ \etc\gui: CD-семейство тестов (iso-test, iso-disk-test, persistence,
# test-power: poweroff с CD) печатает в текстовый login и грепает серийный
# лог — флаг автозапуска GUI им не подсовывают. Пользовательский redcatos.iso
# (цель iso) содержит флаг: свежая машина прямо после загрузки видит
# карточку логина, а не текстовую консоль.
ISO_TEST_DIR := $(BUILD)/iso-test-root
ISO_TEST     := $(BUILD)/redcatos-test.iso
# .PHONY объявлен здесь, а не в общем списке выше: к той строке ISO_TEST
# ещё не определён, раскрывается в пустоту, и устаревший тестовый ISO
# молча переиспользуется после правок. Тест обязан клонировать СВЕЖИЙ
# disk.img при каждом прогоне.
.PHONY: $(ISO_TEST)

# Очистка — прямо в recipe, а не в prereq `iso: fresh-image`: make строит
# каждый prereq ОДИН РАЗ за запуск, и в цепочке `make test iso-test ...`
# диска перед iso никто не удалял — ISO собиралось из диска, мутированного
# тестом (в /etc/passwd уже жил bob, и на «свежей» CD-загрузке пропадало
# предложение создать первого пользователя). rm в recipe выполняется
# каждый раз, сколько бы целей ни нанизано в одной команде.
# Тестовый клон CD: обычный sfs, БЕЗ \etc\gui (см. комментарий выше).
# Рецепт — прежний: rm sfs/диска в рецепте, а не в prereq, чтобы в цепочке
# `make test iso-test ...` не уйти на мутированный прошлым тестом образ.
$(ISO_TEST):
	@echo "== ISO-TEST: тот же CD, но без \\etc\\gui (для дымовых) =="
	@rm -f $(SFS_IMG) $(QEMU_DISK)
	@$(MAKE) --no-print-directory $(QEMU_DISK)
	@mkdir -p $(ISO_TEST_DIR)
	@cp $(QEMU_DISK) $(ISO_TEST_DIR)/
	@xorriso -as mkisofs -quiet -o $(ISO_TEST) -V REDCATOS \
	    -b disk.img -hard-disk-boot $(ISO_TEST_DIR)
	@echo "ISO-TEST: $(ISO_TEST) — $$(stat -c%s $(ISO_TEST)) байт"

# Юзерский CD: тот же диск, но в sfs добавлен флаг \etc\gui (провокатором
# служит tests/iso/etc-gui, mkfs кладёт его через --install). Итог:
# машина, загруженная с redcatos.iso, сразу открывает карточку логина.
# ВАЖНО: make iso пересобирает и disk.img ЭТОЙ картинкой (с \etc\gui) —
# shell-тесты (iso-disk-test, test-power, update-net-test) гоняют ДО него,
# иначе гость стартует сразу с GUI и сценарии с шеллом не выполняются.
# (docs/01-architecture.md §27.8 — «порядок гонки регресса».)
$(BUILD)/sfs-iso.img: tools/mkfs.py $(ROOTFS_DEPS) $(USER_BINS) $(CC_TEST_FILES) \
            $(BUILD)/kernel.bin tests/iso/etc-gui | $(BUILD)
	$(PYTHON) tools/mkfs.py --root $(ROOTFS) --size-mb 8 --out $@ \
	    $(foreach b,$(USER_BINS),--install bin/$(notdir $(b))=$(b)) \
	    $(foreach t,$(CC_TEST_FILES),--install cc-tests/$(notdir $(t))=$(t)) \
	    --install boot/kernel.bin=$(BUILD)/kernel.bin \
	    --suid bin/su --suid bin/rudo \
	    --install etc/gui=tests/iso/etc-gui

iso: $(BUILD)/sfs-iso.img $(BUILD)/boot.bin $(BUILD)/stage2.bin \
     $(BUILD)/kernel.bin
	@rm -f $(QEMU_DISK)
	@$(PYTHON) tools/mkimage.py --boot $(BUILD)/boot.bin \
	    --stage2 $(BUILD)/stage2.bin --kernel $(BUILD)/kernel.bin \
	    --sfs $(BUILD)/sfs-iso.img --entry 0x100000 --out $(QEMU_DISK)
	@mkdir -p $(ISO_DIR)
	@cp $(QEMU_DISK) $(ISO_DIR)/
	@xorriso -as mkisofs -quiet -o $(ISO) -V REDCATOS \
	    -b disk.img -hard-disk-boot $(ISO_DIR)
	@echo "ISO: $(ISO) — $$(stat -c%s $(ISO)) байт"

# Смоук-тест ISO: грузимся ТОЛЬКО с CD — второго диска нет, все файлы
# ядро обязано взять с самого диска. Отдельная цель от make test: тут другой
# способ загрузки и свои проверки, а гонять всё вместе каждый раз — +10 с.
# CD подключён на ПЕРВЫЙ канал (if=ide, media=cdrom): драйвер ata.c умеет
# только его — // SIMPLIFIED: второй канал и slave не поддерживаются.
# С картой (QEMU_NET): /etc/net.conf лежит на самом CD и читается оттуда же,
# поэтому NIC-проба, адрес и ICMP-самопроверка входят в проверки — сеть
# живёт и на read-only live-CD (для curl этого хватает: писать на CD не надо).
iso-test: $(ISO_TEST)
	@echo "== ISO smoke test (El Torito, только CD) =="
	@$(PYTHON) tools/type.py --wait 4 \
	    'guest'                 \
	    'secret'                \
	    'secret'                \
	    'root'                  \
	    '{ret}'                 \
	    'cat /hello.txt'      \
	    'ls /'                \
	    'cat /proc/version'   \
	    'mkdir /cdtest'       \
	    'ed /ro.txt'          \
	    'a'                   \
	    'ro line'             \
	    '.'                   \
	    'w'                   \
	    'q'                   \
	    'q!'                  \
	    'echo 1 > a.txt'      \
	    'systemconf updates autoupdate'      \
	    'systemconf updates autoupdate yes'  \
	    'exit'                \
	    2>/dev/null | \
	  timeout 60 $(QEMU) -m $(QEMU_MEM) \
	    -drive file=$(ISO_TEST),media=cdrom,if=ide -boot d \
	    $(QEMU_NET) \
	    -display none -serial file:$(BUILD)/iso.log -monitor stdio \
	    > $(BUILD)/qemu-iso-mon.log 2>&1 || true
	@grep -q "stage2: protected mode 32-bit"          $(BUILD)/iso.log && \
	 grep -q "ata: master is ATAPI"                   $(BUILD)/iso.log && \
	 grep -q "ata: El Torito image at CD LBA"         $(BUILD)/iso.log && \
	 grep -q "ata: LBA0 read ok, MBR signature 55aa"  $(BUILD)/iso.log && \
	 grep -q "sfs: mounted on ata0"                   $(BUILD)/iso.log && \
	 grep -q "root: корень на CD-ROM"                 $(BUILD)/iso.log && \
	 grep -q "stage 11: spawning /bin/init"           $(BUILD)/iso.log && \
	 grep -q "init: RedCatOS starting (pid "             $(BUILD)/iso.log && \
	 grep -q "rc: filesystem mounted$$"               $(BUILD)/iso.log && \
	 grep -q "rc: system ready$$"                     $(BUILD)/iso.log && \
	 grep -qF "sysupdate: авто-проверка выключена"    $(BUILD)/iso.log && \
	 grep -qF "init: \etc\rc done, spawning \bin\sh"   $(BUILD)/iso.log && \
	 grep -qF 'C:\>'                           $(BUILD)/iso.log && \
	 grep -q "Hello from RedCatOS SFS!$$"                $(BUILD)/iso.log && \
	 grep -q "RedCatOS version 0.11"                     $(BUILD)/iso.log && \
	 grep -q "CD-ROM read-only"                       $(BUILD)/iso.log && \
	 grep -q "sh: a.txt: Read-only file system"       $(BUILD)/iso.log && \
	 grep -q "mkdir: /cdtest: Read-only file system"  $(BUILD)/iso.log && \
	 grep -q "ed: /ro.txt: new file"                  $(BUILD)/iso.log && \
	 grep -q "ed: /ro.txt: Read-only file system"     $(BUILD)/iso.log && \
	 grep -q "ed: unsaved changes: w first (or q!)"    $(BUILD)/iso.log && \
	 grep -q "updates: autoupdate no"                  $(BUILD)/iso.log && \
	 grep -qF "systemconf: cannot write \etc\update.conf (read-only root?)" $(BUILD)/iso.log && \
	 grep -qF "pci: 00:03.0 10ec:8139"                 $(BUILD)/iso.log && \
	 grep -qF "rtl8139: io="                           $(BUILD)/iso.log && \
	 grep -qF "net: address 10.0.2.15"                 $(BUILD)/iso.log && \
	 grep -qF "net: icmp: echo-reply ok"               $(BUILD)/iso.log && \
	 grep -q "no user accounts yet: a new name creates an account" $(BUILD)/iso.log && \
	 grep -q "creating user 'guest'"                   $(BUILD)/iso.log && \
	 grep -qF "userscontrol: cannot create home directory \home\guest" $(BUILD)/iso.log && \
	 ! grep -q "secret"                                $(BUILD)/iso.log && \
	 grep -q "login: root"                             $(BUILD)/iso.log && \
	 echo "ISO TEST: PASS" || \
	 (echo "ISO TEST: FAIL — build/iso.log:"; cat $(BUILD)/iso.log; exit 1)

# ISO + диск (цель run-iso, headless): грузимся с образа CD, но корень —
# записываемый диск. Ровно тот сценарий, ради которого образ гонят в
# виртуалке: файл создаётся, пишется на диск и (последняя проверка)
# остаётся в disk.img на хосте, то есть переживает перезагрузку.
# Флаги — те же, что в run-iso: проверяется именно то, что запускает цель.
iso-disk-test: $(ISO_TEST)
	@echo "== ISO + disk smoke test (загрузка с CD, корень на диске) =="
	@$(PYTHON) tools/type.py --wait 4 \
	    'root'                  \
	    '{ret}'                 \
	    'ed /w1.txt'          \
	    'a'                   \
	    'cd boots, disk writes' \
	    '.'                   \
	    'w'                   \
	    'q'                   \
	    'grep cd /w1.txt'     \
	    'exit'                \
	    2>/dev/null | \
	  timeout 60 $(QEMU) -m $(QEMU_MEM) \
	    -drive format=raw,file=$(QEMU_DISK),if=ide \
	    -drive file=$(ISO_TEST),media=cdrom,if=ide -boot d \
	    $(QEMU_NET) \
	    -display none -serial file:$(BUILD)/iso-disk.log -monitor stdio \
	    > $(BUILD)/qemu-iso-disk-mon.log 2>&1 || true
	@grep -q "ata: primary master: disk"              $(BUILD)/iso-disk.log && \
	 grep -q "ata: secondary master: CD-ROM"          $(BUILD)/iso-disk.log && \
	 grep -q "sfs: mounted on ata0"                   $(BUILD)/iso-disk.log && \
	 grep -q "stage 11: spawning /bin/init"           $(BUILD)/iso-disk.log && \
	 grep -qF 'C:\>'                           $(BUILD)/iso-disk.log && \
	 grep -q "ed: /w1.txt: new file"                  $(BUILD)/iso-disk.log && \
	 grep -q "ed: /w1.txt: wrote 1 line"              $(BUILD)/iso-disk.log && \
	 grep -q "/w1.txt:cd boots, disk writes"          $(BUILD)/iso-disk.log && \
	 ! grep -q "Read-only file system"                $(BUILD)/iso-disk.log && \
	 ! grep -q "root: корень на CD-ROM"               $(BUILD)/iso-disk.log && \
	 grep -qF "pci: 00:03.0 10ec:8139"                 $(BUILD)/iso-disk.log && \
	 grep -qF "rtl8139: io="                           $(BUILD)/iso-disk.log && \
	 grep -qF "net: address 10.0.2.15"                 $(BUILD)/iso-disk.log && \
	 grep -qF "net: icmp: echo-reply ok"               $(BUILD)/iso-disk.log && \
	 grep -aq "cd boots, disk writes"                 $(QEMU_DISK) && \
	 echo "ISO+DISK TEST: PASS" || \
	 (echo "ISO+DISK TEST: FAIL — build/iso-disk.log:"; cat $(BUILD)/iso-disk.log; exit 1)

# --- live-режим с persistence (docs §12.17) --------------------------------
# Сценарий «как у Kali»: ISO грузится в обычную виртуалку, к которой мастер
# приложил ПУСТОЙ диск. Первая загрузка: система живёт на CD, а изменения
# уезжают в теневую область диска. Вторая загрузка (тот же диск): на CD
# этих изменений нет и быть не может — их выдаёт только persistence.
# Проверяем обе загрузки плюс то, что данные физически лежат в файле диска.
PERSIST_DISK := $(BUILD)/persist.img

persistence-test: $(ISO_TEST)
	@echo "== persistence smoke test (ISO + пустой диск, три загрузки) =="
	@rm -f $(PERSIST_DISK) && truncate -s 32M $(PERSIST_DISK)
	@$(PYTHON) tools/type.py --wait 4 \
	    'root'                  \
	    '{ret}'                 \
	    'ed /p1.txt'          \
	    'a'                   \
	    'live changes stick'  \
	    '.'                   \
	    'w'                   \
	    'q'                   \
	    'exit'                \
	    2>/dev/null | \
	  timeout 60 $(QEMU) -m $(QEMU_MEM) \
	    -drive format=raw,file=$(PERSIST_DISK),if=ide \
	    -drive file=$(ISO_TEST),media=cdrom,if=ide -boot d \
	    -display none -serial file:$(BUILD)/persist1.log -monitor stdio \
	    > $(BUILD)/qemu-persist1-mon.log 2>&1 || true
	@grep -q "persistence: диск пуст"              $(BUILD)/persist1.log && \
	 grep -q "root: live-режим"                   $(BUILD)/persist1.log && \
	 grep -q "ed: /p1.txt: wrote 1 line"          $(BUILD)/persist1.log && \
	 ! grep -q "Read-only file system"            $(BUILD)/persist1.log && \
	 ! grep -q "root: корень на CD-ROM — только"  $(BUILD)/persist1.log && \
	 echo "PERSISTENCE boot 1: OK" || \
	 (echo "PERSISTENCE boot 1 FAIL — build/persist1.log:"; cat $(BUILD)/persist1.log; exit 1)
	@$(PYTHON) tools/type.py --wait 4 \
	    'root'                  \
	    '{ret}'                 \
	    'cat /p1.txt'         \
	    'exit'                \
	    2>/dev/null | \
	  timeout 60 $(QEMU) -m $(QEMU_MEM) \
	    -drive format=raw,file=$(PERSIST_DISK),if=ide \
	    -drive file=$(ISO_TEST),media=cdrom,if=ide -boot d \
	    -display none -serial file:$(BUILD)/persist2.log -monitor stdio \
	    > $(BUILD)/qemu-persist2-mon.log 2>&1 || true
	@grep -q "persistence: карта найдена"          $(BUILD)/persist2.log && \
	 grep -q "root: live-режим"                   $(BUILD)/persist2.log && \
	 grep -q "live changes stick"                 $(BUILD)/persist2.log && \
	 grep -aq "live changes stick"                $(PERSIST_DISK) && \
	 echo "PERSISTENCE boot 2: OK" || \
	 (echo "PERSISTENCE boot 2 FAIL — build/persist2.log:"; cat $(BUILD)/persist2.log; exit 1)
	@echo "== boot 3: карта от ДРУГОГО образа (§12.17: смена ISO) =="
	@# Ломаем отпечаток SFS в заголовке карты (байт по смещению 12 сектора
	@# 1 — поле fingerprint). Так воспроизводится авария «пользователь
	@# заменил ISO»: раньше устаревшая тень отдавала блоки чужой ФС и
	@# /bin пропадал; теперь обязан быть отказ и чистый корень с CD.
	@$(PYTHON) -c "f=open('$(PERSIST_DISK)','r+b');f.seek(524);b=f.read(1);f.seek(524);f.write(bytes([b[0]^0xFF]));f.close()"
	@$(PYTHON) tools/type.py --wait 4 \
	    'root'                  \
	    '{ret}'                 \
	    'ls /'                  \
	    '{ret}'                 \
	    'exit'                  \
	    2>/dev/null | \
	  timeout 60 $(QEMU) -m $(QEMU_MEM) \
	    -drive format=raw,file=$(PERSIST_DISK),if=ide \
	    -drive file=$(ISO_TEST),media=cdrom,if=ide -boot d \
	    -display none -serial file:$(BUILD)/persist3.log -monitor stdio \
	    > $(BUILD)/qemu-persist3-mon.log 2>&1 || true
	@grep -q "persistence: карта от другого образа SFS" $(BUILD)/persist3.log && \
	 grep -q "root: корень на CD-ROM — только чтение"   $(BUILD)/persist3.log && \
	 grep -q "stage 8 done" $(BUILD)/persist3.log && \
	 echo "PERSISTENCE TEST: PASS" || \
	 (echo "PERSISTENCE boot 3 FAIL — build/persist3.log:"; cat $(BUILD)/persist3.log; exit 1)

# --- сетевой тест: DNS + curl против стаба на хосте (docs §13) ---------------
# Цель проверяет стек целиком ИЗНУТРИ гостя: PCI/RTL8139, ARP, IP,
# UDP-резолвер, TCP-состояния, HTTP-клиент curl. Интернет хосту не нужен —
# всё поднимается локально, поэтому тест воспроизводим и в офлайне.
#
# Как это устроено:
#   · tools/net_stub.py слушает на хосте HTTP (127.0.0.1:8081) и DNS
#     (127.0.0.1:5353) и пишет всё в build/net-stub.log;
#   · QEMU с guestfwd пробрасывает 10.0.2.2:5353 и 10.0.2.2:8080 на порты
#     хоста 5353 и 8081 (8081, чтобы не зависеть от занятого чужим
#     сервисом хостового 8080; slirp при этом ещё и сам гонит UDP гостя
#     в loopback хоста,
#     так что DNS работает и без guestfwd — тот остаётся запасным путём);
#   · НЮАНС, найденный опытным путём: QEMU коннектится к пробросу УЖЕ при
#     старте (в логе стаба ACCEPT появляется раньше загрузки гостя) и
#     держит ОДНО соединение на все гостевые запросы. Поэтому стаб:
#       - читает запросы в цикле, не закрывая сокет (иначе второй curl
#         молча повис бы — его байты ушли бы в закрытый канал);
#       - всегда отдаёт Content-Length (закрыть канал он не может, а без
#         длины тела curl по RFC ждёт EOF до 120 секунд);
#   · стаб поднимается ДО QEMU (иначе guestfwd не сможет соединиться),
#     а в конце гаснет kill'ом.
#
# Пауза type.py --pause 2: на каждой команде гость ждёт DNS+TCP+HTTP
# (сотни миллисекунд), и без паузы type.py успел бы набрать `quit` раньше,
# чем гость отработал.
#
#   · гость работает на КОПИИ диска (build/net-test.img): команда пишет
#     /etc/resolv.conf и /got.txt, и без копии эта «правка под тест»
#     осталась бы в disk.img — а там лежит рабочий резолвер для make run;
#     однажды так тест и сломал реальный выход в интернет (curl не резолвил
#     example.com, потому что nameserver указывал на стаб).
#
# Проверки смотрят в ОБА лога: guest (то, что увидел клиент) и stub (то,
# что реально дошло до сервера) — так двухсторонний обмен доказывается, а
# не предполагается.
net-test: $(QEMU_DISK)
	@echo "== net test (RTL8139 + TCP/IP + curl против локального стаба) =="
	@rm -f $(BUILD)/net-stub.log $(BUILD)/net-test.log
	@cp -f $(QEMU_DISK) $(BUILD)/net-test.img
	@sed -n '/^struct sockaddr_in {/,/^};/p' kernel/include/net.h > $(BUILD)/sockaddr-kern.h && \
	 sed -n '/^struct sockaddr_in {/,/^};/p' libc/include/net.h   > $(BUILD)/sockaddr-libc.h && \
	 cmp -s $(BUILD)/sockaddr-kern.h $(BUILD)/sockaddr-libc.h || \
	 { echo "NET TEST: FAIL — struct sockaddr_in разошлась между ядром и libc:"; \
	   diff $(BUILD)/sockaddr-kern.h $(BUILD)/sockaddr-libc.h; exit 1; }
	@$(PYTHON) tools/net_stub.py --http 127.0.0.1:8081 --log $(BUILD)/net-stub.log --timeout 180 \
	    >/dev/null 2>&1 & STUB=$$!; \
	  sleep 1; \
	  $(PYTHON) tools/type.py --wait 4 --pause 2 --final 8 \
	    'root'                                               \
	    '{ret}'                                              \
	    'echo nameserver 10.0.2.2:5353 > /etc/resolv.conf' \
	    'curl -v http://demo.test:8080/hello.txt'          \
	    'curl -s -o /got.txt http://demo.test:8080/missing' \
	    'cat /got.txt'                                      \
	    'curl -L -v http://demo.test:8080/redir'            \
	    'curl -v http://demo.test:8080/chunked'             \
	    'curl -s -X POST -d hello=world http://demo.test:8080/post' \
	    'curl --help'                                       \
	    'curl --version'                                    \
	    'exit'                                              \
	    2>/dev/null | \
	  timeout 120 $(QEMU) -m $(QEMU_MEM) \
	    -drive format=raw,file=$(BUILD)/net-test.img,if=ide \
	    $(QEMU_NET_TEST) \
	    -display none -serial file:$(BUILD)/net-test.log -monitor stdio \
	    > $(BUILD)/qemu-net-mon.log 2>&1 || true; \
	  kill $$STUB 2>/dev/null || true; wait $$STUB 2>/dev/null || true
	@grep -qF "rtl8139: io="                         $(BUILD)/net-test.log && \
	 grep -qF "net: address 10.0.2.15"               $(BUILD)/net-test.log && \
	 grep -qF "net: icmp: echo-reply ok"             $(BUILD)/net-test.log && \
	 grep -qF "Connected to demo.test (10.0.2.2) port 8080" $(BUILD)/net-test.log && \
	 grep -qF "> GET /hello.txt HTTP/1.1"            $(BUILD)/net-test.log && \
	 grep -qF "< HTTP/1.1 200 OK"                    $(BUILD)/net-test.log && \
	 grep -qF "< HTTP/1.1 302 Found"                 $(BUILD)/net-test.log && \
	 grep -qF "Issue another request to this URL: 'http://demo.test:8080/hello.txt'" $(BUILD)/net-test.log && \
	 grep -qF "< Transfer-Encoding: chunked"         $(BUILD)/net-test.log && \
	 grep -qF "chunk-onechunk-twochunk-three"        $(BUILD)/net-test.log && \
	 grep -qF "not found"                            $(BUILD)/net-test.log && \
	 grep -qF "Usage: curl [options...] <url>"       $(BUILD)/net-test.log && \
	 grep -qF "curl 0.11 (RedCatOS) i386-pc-redcatos" $(BUILD)/net-test.log && \
	 grep -qF "DNS UDP query name=demo.test type=1"  $(BUILD)/net-stub.log && \
	 grep -qF "HTTP GET /hello.txt HTTP/1.1"         $(BUILD)/net-stub.log && \
	 grep -qF "HTTP GET /redir HTTP/1.1"             $(BUILD)/net-stub.log && \
	 grep -qF "HTTP POST /post HTTP/1.1"             $(BUILD)/net-stub.log && \
	 echo "NET TEST: PASS" || \
	 (echo "NET TEST: FAIL — build/net-test.log:"; cat $(BUILD)/net-test.log; \
	  echo "--- build/net-stub.log:"; cat $(BUILD)/net-stub.log; exit 1)

# --- HTTPS-тест: TLS 1.2 + верификация сертификата против стаба (docs §13.14) ---
# Тот же принцип, что у net-test (стаб на хосте, копия диска, проверки по
# ОБОИМ логам), но проверяется то, чего в net-test нет вовсе: рукопожатие
# TLS, проверка подписи ServerKeyExchange по сертификату, шифрование HTTP
# и обратная расшифровка. С §13.15 к этому добавилась верификация цепочки:
# стабу выдан ЕГО ЖЕ самоподписанный сертификат (tools/stub_cert.pem — ключ
# от него лежит рядом и не секретен: см. шапку net_stub.py). Детали того,
# как стаб делается якорем доверия, — в блоке про образ ниже.
#
# НЮАНС, из-за которого у теста отдельный проброс порта: QEMU guestfwd
# держит ОДНО TCP-соединение на порт и мультиплексирует в него все
# гостевые соединения. Для голого HTTP это незаметно, а TLS живёт по
# сессиям: байты разных сессий лежат в одном потоке подряд. Поэтому стаб
# держит шифрователь через MemoryBIO и раздаёт сессии сам (см. раздел
# про MemoryBIO в tools/net_stub.py). Проверяется это прямо здесь:
# команда с -L делает ВТОРОЕ соединение, а значит — второе рукопожатие в
# том же канале.
#
# Порядок: запускать после net-test (стаб слушает одни и те же порты
# 8081/5353 хоста, второй экземпляр одновременно не поднимется).
#
# Образ собирается ОТДЕЛЬНО от обычного disk.img: в него добавляется
# /etc/ssl/demo-ca.pem = tools/stub_cert.pem (--install). В обычный образ
# этот файл НЕ попадает — это тестовый артефакт. Так `curl --cacert`
# проверяет самоподписанный стаб ЧЕСТНО (якорь — его же сертификат), а без
# --cacert (системный бандл настоящих корней) обязан отказать с кодом 60.
# Именно этот отказ и доказывает, что проверка ВКЛЮЧЕНА, а не что мы снова
# молча работаем «как -k».
#
# ПОРЯДОК ВАЖЕН: отказной запрос (код 60) НЕ доходит до HTTP — curl рвёт
# сессию сразу после рукопожатия. А канал guestfwd ОБЩИЙ, и стаб делит его
# на сессии по ClientHello; «молчащая» сессия не даёт стабу закрыться, и
# следующий ClientHello пропадает в том же канале (поймано на первом
# прогоне: после отказа повисла следующая команда). Поэтому единственный
# запрос без --cacert стоит ПОСЛЕДНИМ среди сетевых — за ним идут только
# локальные команды. Не поднимайте его выше без правки стаба.
#
# И ЕЩЁ ОДНА ГРАБЛИЦА: ядро кладёт на user-стек не больше 8 аргументов
# (argv[0..7], kernel/proc/elf.c) — лишние МОЛЧА теряются. Поэтому POST-
# запрос ниже идёт без `-X POST` (метод и так переключает `-d`): девятый
# аргумент сдвинул бы URL за границу, и curl вернул бы «usage» (код 2)
# якобы «got more than one URL». Симптом обманчив, причина — лимит ядра.
https-test: $(QEMU_DISK)
	@echo "== https test (TLS 1.2 + верификация сертификата против стаба) =="
	@rm -f $(BUILD)/https-test.img $(BUILD)/sfs-https.img \
	       $(BUILD)/https-stub.log $(BUILD)/https-test.log
	@$(PYTHON) tools/mkfs.py --root $(ROOTFS) --size-mb 8 --out $(BUILD)/sfs-https.img \
	    $(foreach b,$(USER_BINS),--install bin/$(notdir $(b))=$(b)) \
	    --suid bin/su --suid bin/rudo \
	    --install etc/ssl/demo-ca.pem=tools/stub_cert.pem
	@$(PYTHON) tools/mkimage.py --boot $(BUILD)/boot.bin --stage2 $(BUILD)/stage2.bin \
	    --kernel $(BUILD)/kernel.bin --sfs $(BUILD)/sfs-https.img \
	    --entry 0x100000 --out $(BUILD)/https-test.img
	@$(PYTHON) tools/net_stub.py --http 127.0.0.1:8081 --log $(BUILD)/https-stub.log --timeout 180 \
	    >/dev/null 2>&1 & STUB=$$!; \
	  sleep 1; \
	  $(PYTHON) tools/type.py --wait 4 --pause 2 --final 8 \
	    'root'                                                       \
	    '{ret}'                                                      \
	    'echo nameserver 10.0.2.2:5353 > /etc/resolv.conf'           \
	    'curl --selftest'                                            \
	    'curl -v --cacert /etc/ssl/demo-ca.pem https://demo.test:8443/hello.txt' \
	    'curl -s --cacert /etc/ssl/demo-ca.pem -o /dev/null https://demo.test:8443/hello.txt' \
	    'curl -k -v -o /dev/null https://demo.test:8443/hello.txt'   \
	    'curl -L -v --cacert /etc/ssl/demo-ca.pem https://demo.test:8443/redir' \
	    'curl -v --cacert /etc/ssl/demo-ca.pem https://demo.test:8443/chunked' \
	    'curl -v -I --cacert /etc/ssl/demo-ca.pem https://demo.test:8443/hello.txt' \
	    'curl -s -d hello=world --cacert /etc/ssl/demo-ca.pem https://demo.test:8443/post' \
	    'curl -s --cacert /etc/ssl/demo-ca.pem -o /got.txt https://demo.test:8443/missing' \
	    'cat /got.txt'                                               \
	    'curl -v --cacert /etc/ssl/demo-ca.pem -o /dev/null https://demo.test:8443/missing' \
	    'curl -v https://demo.test:8443/hello.txt'                   \
	    'echo tail > /dev/null'                                      \
	    'curl --version'                                             \
	    'exit'                                                       \
	    2>/dev/null | \
	  timeout 150 $(QEMU) -m $(QEMU_MEM) \
	    -drive format=raw,file=$(BUILD)/https-test.img,if=ide \
	    $(QEMU_NET_HTTPS) \
	    -display none -serial file:$(BUILD)/https-test.log -monitor stdio \
	    > $(BUILD)/qemu-https-mon.log 2>&1 || true; \
	  kill $$STUB 2>/dev/null || true; wait $$STUB 2>/dev/null || true
	@grep -qF "tls selftest: OK"                            $(BUILD)/https-test.log && \
	 grep -qF "Connected to demo.test (10.0.2.2) port 8443" $(BUILD)/https-test.log && \
	 grep -qF "* SSL connection using TLSv1.2 / ECDHE-RSA-AES128-GCM-SHA256" $(BUILD)/https-test.log && \
	 grep -qF "* SSL certificate verify ok"                 $(BUILD)/https-test.log && \
	 grep -qF "curl: (60) SSL certificate problem: unable to get local issuer certificate" $(BUILD)/https-test.log && \
	 grep -qF "* certificate not verified (-k given)"      $(BUILD)/https-test.log && \
	 grep -qF "> GET /hello.txt HTTP/1.1"                   $(BUILD)/https-test.log && \
	 grep -qF "< HTTP/1.1 200 OK"                           $(BUILD)/https-test.log && \
	 grep -qF "Hello from RedCatOS SFS!"                    $(BUILD)/https-test.log && \
	 grep -qF "< HTTP/1.1 302 Found"                        $(BUILD)/https-test.log && \
	 grep -qF "Issue another request to this URL: 'https://demo.test:8443/hello.txt'" $(BUILD)/https-test.log && \
	 grep -qF "< Transfer-Encoding: chunked"                $(BUILD)/https-test.log && \
	 grep -qF "chunk-onechunk-twochunk-three"               $(BUILD)/https-test.log && \
	 grep -qF "< HTTP/1.1 404 Not Found"                    $(BUILD)/https-test.log && \
	 grep -qF "not found"                                   $(BUILD)/https-test.log && \
	 grep -qF "TLSv1.2 ca-native"                           $(BUILD)/https-test.log && \
	 grep -qF "HTTPS: handshake ok cipher=ECDHE-RSA-AES128-GCM-SHA256 version=TLSv1.2 sni='demo.test'" $(BUILD)/https-stub.log && \
	 grep -qF "HTTPS GET /hello.txt HTTP/1.1"               $(BUILD)/https-stub.log && \
	 grep -qF "HTTPS GET /redir HTTP/1.1"                   $(BUILD)/https-stub.log && \
	 grep -qF "HTTPS GET /chunked HTTP/1.1"                 $(BUILD)/https-stub.log && \
	 grep -qF "HTTPS POST /post HTTP/1.1"                   $(BUILD)/https-stub.log && \
	 grep -qF "HTTPS GET /missing HTTP/1.1"                 $(BUILD)/https-stub.log && \
	 echo "HTTPS TEST: PASS" || \
	 (echo "HTTPS TEST: FAIL — build/https-test.log:"; cat $(BUILD)/https-test.log; \
	  echo "--- build/https-stub.log:"; cat $(BUILD)/https-stub.log; exit 1)

# --- https-net-test: HTTPS В НАСТОЯЩИЙ ИНТЕРНЕТ (docs §13.15) ---------------
# Единственная цель, которой НУЖЕН интернет (поэтому её нет в `make test`):
# SLIRP даёт гостю выход наружу и свой DNS (10.0.2.3), и curl обязан
# скачать файл по https:// с ПРОВЕРКОЙ сертификата до корня. Это приёмка
# задачи: «curl должен суметь скачать https://opencode.ai/v2/install».
#
# Почему именно opencode.ai/v2/install: короткий стабильный файл с известной
# первой строкой (`#!/usr/bin/env bash`), а его цепочка покрыта нашим
# пиннингом (WE1, §13.15). Точное число байт НЕ проверяем — контент может
# меняться; проверяем shebang, что файл скачался непустым, и что верификация
# прошла (`* SSL certificate verify ok`). Отдельно — негативный случай:
# self-signed.badssl.com (якоря нет) обязан дать код 60, не скачав ничего.
# И контрольный `-k`: без проверки тот же файл качается, а в -v честно
# написано `certificate not verified (-k given)`.
#
# Гость работает на КОПИИ диска: curl пишет /install.sh, оригинал не трогаем.
#
# ПОЧЕМУ `{wait 30}`: запрос наружу идёт через SLIRP и занимает ~20 секунд
# (DNS + TCP + TLS). type.py печатает команды по своему таймеру и в конце
# шлёт монитору `quit`: если он уйдёт вперёд, QEMU закроется ПОКА гость ещё
# качает, и поздние команды пропадут из лога (первый прогон так и сорвался
# на badssl). {wait} держит печать вровень с гостем — пока один запрос
# выполняется, следующая строка ещё не напечатана, и клавиатурная очередь
# не переполняется. Список команд держим коротким ещё и потому, что здесь
# идут РЕАЛЬНЫЕ секунды, а не мгновенный локальный стаб.
https-net-test: $(QEMU_DISK)
	@echo "== https net test (HTTPS в интернет + проверка сертификата) =="
	@rm -f $(BUILD)/https-net-test.img $(BUILD)/https-net-test.log
	@cp -f $(QEMU_DISK) $(BUILD)/https-net-test.img
	@$(PYTHON) tools/type.py --wait 5 --pause 3 --final 15 \
	    'root'                                                            \
	    '{ret}'                                                           \
	    'curl -v https://opencode.ai/v2/install -o /install.sh'           \
	    '{wait 30}'                                                       \
	    'head /install.sh'                                                \
	    'wc -c /install.sh'                                               \
	    'curl -k -v -o /dev/null https://opencode.ai/v2/install'          \
	    '{wait 30}'                                                       \
	    'curl -v https://self-signed.badssl.com/'                         \
	    '{wait 30}'                                                       \
	    'exit'                                                            \
	    2>/dev/null | \
	  timeout 220 $(QEMU) -m $(QEMU_MEM) \
	    -drive format=raw,file=$(BUILD)/https-net-test.img,if=ide \
	    $(QEMU_NET) \
	    -display none -serial file:$(BUILD)/https-net-test.log -monitor stdio \
	    > $(BUILD)/qemu-https-net-mon.log 2>&1 || true
	@grep -qF "* SSL certificate verify ok"                 $(BUILD)/https-net-test.log && \
	 grep -qF "Connected to opencode.ai"                    $(BUILD)/https-net-test.log && \
	 grep -qF "< HTTP/1.1 200 OK"                           $(BUILD)/https-net-test.log && \
	 grep -qF "#!/usr/bin/env bash"                         $(BUILD)/https-net-test.log && \
	 grep -qF "certificate not verified (-k given)"         $(BUILD)/https-net-test.log && \
	 grep -qF "curl: (60) SSL certificate problem"          $(BUILD)/https-net-test.log && \
	 echo "HTTPS NET TEST: PASS" || \
	 (echo "HTTPS NET TEST: FAIL — build/https-net-test.log:"; cat $(BUILD)/https-net-test.log; exit 1)

# --- сетевой тест на PCnet: тот же стек, другая карта (docs §13) ------------
# Второй регрессионный тест: ОДИН И ТОТ ЖЕ стек, но на карте AMD PCnet
# (Am79C973) — единственной «старой» карте VirtualBox (у того гипервизора
# RTL8139 нет вообще). Проверяет, что драйвер pcnet.c проходит весь путь
# так же, как rtl8139.c: PCI 1022:2000 → паспортная строка `pcnet: io=` →
# ARP/ICMP (самотест net_init) → DNS через гостевой проброс → TCP/HTTP.
#
# Список команд сознательно КОРОЧЕ, чем у net-test: протокольные пути
# (состояния TCP, chunked, redirect, POST-ответы) покрыты там — тут
# проверяется именно ЖЕЛЕЗО и обмен кольцами в обе стороны (гость пишет
# в лог, стаб подтверждает, что байты реально дошли: DNS + POST).
#
# Запускать ПОСЛЕ net-test, не параллельно: стаб слушает ОДНИ И ТЕ ЖЕ
# порты хоста (8081/5353), второй экземпляр одновременно не поднимется.
# Гость работает на копии диска (build/net-test-pcnet.img) — та же
# причина, что и у net-test: команда правит /etc/resolv.conf под стаб.
net-test-pcnet: $(QEMU_DISK)
	@echo "== net test (PCnet/Am79C973 + TCP/IP + curl против локального стаба) =="
	@cp -f $(QEMU_DISK) $(BUILD)/net-test-pcnet.img
	@$(PYTHON) tools/net_stub.py --http 127.0.0.1:8081 --log $(BUILD)/net-stub-pcnet.log --timeout 180 \
	    >/dev/null 2>&1 & STUB=$$!; \
	  sleep 1; \
	  $(PYTHON) tools/type.py --wait 4 --pause 2 --final 8 \
	    'root'                                                       \
	    '{ret}'                                                      \
	    'echo nameserver 10.0.2.2:5353 > /etc/resolv.conf'              \
	    'curl -v http://demo.test:8080/hello.txt'                        \
	    'curl -s -X POST -d hello=world http://demo.test:8080/post'      \
	    'exit'                                                           \
	    2>/dev/null | \
	  timeout 120 $(QEMU) -m $(QEMU_MEM) \
	    -drive format=raw,file=$(BUILD)/net-test-pcnet.img,if=ide \
	    $(QEMU_NET_TEST_PCNET) \
	    -display none -serial file:$(BUILD)/net-test-pcnet.log -monitor stdio \
	    > $(BUILD)/qemu-net-pcnet-mon.log 2>&1 || true; \
	  kill $$STUB 2>/dev/null || true; wait $$STUB 2>/dev/null || true
	@grep -qF "pcnet: io="                           $(BUILD)/net-test-pcnet.log && \
	 grep -qF "net: address 10.0.2.15"               $(BUILD)/net-test-pcnet.log && \
	 grep -qF "net: icmp: echo-reply ok"             $(BUILD)/net-test-pcnet.log && \
	 grep -qF "Connected to demo.test (10.0.2.2) port 8080" $(BUILD)/net-test-pcnet.log && \
	 grep -qF "< HTTP/1.1 200 OK"                    $(BUILD)/net-test-pcnet.log && \
	 grep -qF "DNS UDP query name=demo.test type=1"  $(BUILD)/net-stub-pcnet.log && \
	 grep -qF "HTTP POST /post HTTP/1.1"             $(BUILD)/net-stub-pcnet.log && \
	 echo "NET TEST PCNET: PASS" || \
	 (echo "NET TEST PCNET: FAIL — build/net-test-pcnet.log:"; cat $(BUILD)/net-test-pcnet.log; \
	  echo "--- build/net-stub-pcnet.log:"; cat $(BUILD)/net-stub-pcnet.log; exit 1)

# --- мышь и прокрутка истории консоли (docs §14) ---------------------------
# Один прогон ловит СЕМЬ обещаний фичи:
#   1) мышь нашлась: диалог с 8042 прошёл до конца — в логе `ps2: mouse ok`
#      (иначе IRQ12 не поднимается и движений не будет вообще);
#   2) пакет движения дошёл и разобран: `ps2: pointer packet` — одноразовый
#      след первого пакета (IRQ12 доставлена, байты сошлись по признаку
#      0x08, направление скомпилировано) — иначе в headless никто не видит,
#      что стрелка вообще ездит. След уходит ТОЛЬКО в COM1 (klog_serial):
#      на движении мыши экран не должен получить ни строчки;
#   3) колесо вверх уводит в историю ровно на SCROLL_STEP строк:
#      `scroll view back 3/` (колесо шлётся через QMP input-send-event —
#      HMP mouse_move dz в QEMU мёртв: ps2-обработчик читает только оси
#      X/Y, а колесо живёт в кнопочном пути wheel-up/wheel-down);
#   4) PgUp показывает строки, уехавшие с экрана: `scroll view back N/M`
#      с двузначным N (N = 30 = страница с нуля);
#   5) PgDn возвращает к живому выводу: строка с N = 0, но БЕЗ пометки
#      «(output resumed)» — её ставит только приход нового вывода, а не
#      клавиша (строка заканчивается на «lines»);
#   6) между снимками mt-a/mt-b — только движение мыши (туда-обратно),
#      колесо вверх и PgDn: никакого Enter и никакого вывода на экран
#      (следы — в COM1, серийник экран не трогает). cmp кадров — байт-в-байт:
#      арт кота и приглашение на месте, мусорных строк нет. Это прямая
#      регрессия бага «прокрутка вверх-вниз портит консоль»;
#   7) активность возвращает вид домой сама: последний {pgup} + Enter —
#      вывод из-под истории даёт `back 0/… lines (output resumed)`.
#   8) выделение мышью и буфер обмена (docs §14.9): ЛКМ тянется по
#      СВЕЖЕМУ приглашению на последней строке экрана (после {pgup} + его
#      авто-Enter вид уже домой, prompt отпечатан на row29: экран 640×480,
#      клетка 8×16 → клик на (2,470) = клетка (0,29), тянем до col13 —
#      приглашение с Этапа 20 короткое («C:\>»), выделение покрывает его
#      целиком плюс пустые клетки справа). Ctrl+C копирует выделенное в
#      буфер ядра, Ctrl+V вставляет его в набранную руками строку
#      «echo MARK-».
#      Проверка — grep 'MARK-C:\>': строка печатается только
#      если выделение попало в ячейки текста И копипаст дошёл целиком.
#      Между отпусканием ЛКМ и Ctrl+C НЕ должно быть ни вывода, ни
#      щелчков: любой вывод снимает выделение — отсюда все {wait}.
# Цепочка самопроверяющаяся: колесо заканчивается на view=6 (голая
# «back 0/» колесу недоступна), PgDn (страница) с клампом даёт ровно
# голый `back 0/` — двузначный N и пометка достижимы только через PgUp и
# Enter соответственно. Ни промах колеса, ни промах клавиш не пройдут
# grep'ам, колесо не маскирует PgDn, PgDn не маскирует колесо.
# Примечание: {noenter} обязателен — Enter на пустой строке шелл печатает
# перевод строки и двигает экран (сравнение кадров его не переживёт).
# {wait 1} после {ret}: пауза после Enter тут не работает ({ret} — noenter),
# и первый снимок мог поймать экран в узкое окно между выводом klog
# «proc: ... exec /bin/sh» (ядро) и отрисовкой промпта (шелл) — mt-a и mt-b
# расходились. Секунда выдержки убирает гонку.
mouse-test: $(QEMU_DISK)
	@echo "== mouse test (PS/2 мышь + прокрутка истории консоли) =="
	@rm -f $(BUILD)/mouse-test.log $(BUILD)/mouse-qmp.sock \
	       $(BUILD)/mt-a.ppm $(BUILD)/mt-b.ppm
	@$(PYTHON) tools/type.py --wait 4 --pause 1 --final 3 \
	    --qmp $(BUILD)/mouse-qmp.sock                      \
	    'root'                                             \
	    '{ret}{wait 1}'                                    \
	    '{shot build/mt-a.ppm}{wait 1}'                    \
	    '{mmove}{wait 1}'                                  \
	    '{wheel up}{wheel up}{wait 1}'                     \
	    '{mmove back}{wait 1}'                             \
	    '{noenter}{pgdn}{wait 1}'                          \
	    '{shot build/mt-b.ppm}{wait 1}'                    \
	    '{pgup}'                                           \
	    '{wait 1}'                                         \
	    '{mov -106 77}{mov -106 77}{mov -106 76}{wait 1}' \
	    '{ldown}{wait 1}'                                  \
	    '{mov 60 0}{mov 48 0}{wait 1}'                     \
	    '{lup}{wait 1}'                                    \
	    '{noenter}{ctrl-c}'                                \
	    '{noenter}echo MARK-'                              \
	    '{noenter}{ctrl-v}'                                \
	    '{ret}{wait 1}' | \
	  timeout 60 $(QEMU) -m $(QEMU_MEM) \
	    -drive format=raw,file=$(QEMU_DISK),if=ide \
	    -qmp unix:$(BUILD)/mouse-qmp.sock,server=on,wait=off \
	    -display none -serial file:$(BUILD)/mouse-test.log -monitor stdio \
	    > $(BUILD)/qemu-mouse-mon.log 2>&1 || true
	@grep -qF "ps2: mouse ok"                              $(BUILD)/mouse-test.log && \
	 grep -qF "ps2: pointer packet"                        $(BUILD)/mouse-test.log && \
	 grep -qE "console: [0-9]+x[0-9]+ cells, scrollback 128 lines" $(BUILD)/mouse-test.log && \
	 grep -qE "scroll view back 3/[0-9]+ lines"            $(BUILD)/mouse-test.log && \
	 grep -qE "scroll view back [1-9][0-9]*/[0-9]+ lines"  $(BUILD)/mouse-test.log && \
	 grep -qE "scroll view back 0/[0-9]+ lines$$"          $(BUILD)/mouse-test.log && \
	 grep -qE "scroll view back 0/[0-9]+ lines \(output resumed\)" $(BUILD)/mouse-test.log && \
	 grep -qF 'MARK-C:\>'                      $(BUILD)/mouse-test.log && \
	 cmp -s $(BUILD)/mt-a.ppm $(BUILD)/mt-b.ppm            && \
	 echo "MOUSE TEST: PASS" || \
	 (echo "MOUSE TEST: FAIL — build/mouse-test.log:"; \
	  md5sum $(BUILD)/mt-*.ppm 2>/dev/null; cat $(BUILD)/mouse-test.log; exit 1)

# --- gui-test (Этапы 31-36): оконный менеджер (меню/док/окна) + выделение --
# Что проверяем (картинка + serial, полный «круг» GUI). Якоря Этапа 27а
# «конфетка»: стол стал градиентным (небо 34,40,62 → пол 14,16,28, цвет
# точки зависит от y, поэтому точки проверяются с tol=2), кот-маскот
# (178,42,46) переехал в верхний правый угол, панели и меню — (36,40,60):
#   1) окно логина: тёмная карточка (36,40,60), красная шапка (150,32,32),
#      два белых поля (240,240,240), «root» в поле (10,10,10) набран
#      вручную, кнопка ▼ у поля логина (карточка (52,58,78)); открытие ▼
#      показывает список из /etc/passwd (gt-udrop: root под мышью — hot
#      (88,96,126), bob карточкой), клик bob ставит «bob» в поле и фокус
#      в пароль (gt-upicked); имя по-прежнему можно набрать руками;
#   2) после логина — десктоп: панель задач (18,20,30), красная нить
#      (190,40,40): 1280 (линия 2px) + 72 (полоска кнопки), кот (178,42,46);
#   3) «Пуск» открывает меню: панель (36,40,60), карточки пунктов
#      (52,58,78) — 5 строк-кнопок ТЕРМИНАЛ/ПЕРЕЗАГРУЗКА/ВЫКЛЮЧИТЬ/ОСТАНОВ/
#      ВЫЙТИ ИЗ GUI, 3 строки-метки (Приложения/Питание/Сеанс) без кнопок;
#      кнопка «Пуск» под курсором светлеет до (88,96,126);
#   4) «Терминал» запускает дочерний sh В ОКНЕ: заголовок (150,32,32),
#      фон контента (16,16,20), светлый обвод (200,205,218);
#   5) КЛЮЧЕВОЙ РЕГРЕСС ЭТАПА 29: повторный «Пуск» при ЖИВОМ окне — окно
#      остаётся на столе (меню поверх), тест lt-menu-over-term бьёт по
#      счётчикам bg (16,16,20) и панели (36,40,60) одновременно;
#   6) клик по столу закрывает меню; кнопка □ разворачивает окно на весь
#      стол (serial: maximized), – сворачивает в док (стол БЕЗ окон,
#      плитка «sh» в доке (52,58,78)), клик по плитке возвращает окно;
#   7) угол-грип тянется мышью: правый край окна сдвигается с 609 на 625
#      (at-проверка рамки (200,205,218) на новом месте);
#   8) второе окно ложится на первое (стек до 3), свёртка верхнего
#      открывает нижнее; hover «Выключить» светит карточку (88,96,126)
#      более чем на ту же кнопку Пуска — и НЕ кликается (машина жива);
#   9) «Выйти из GUI» закрывает все окна (serial: terminal closed ×2) и
#      сам gui: «gui: bye».
# Этап 32 добавил (пункт 10): выделение текста мышью в терминальном
# окне + Ctrl+C/Ctrl+V:
#  10) драг мышью по строке вывода «GUI-ALIVE-42» — инверсное выделение
#      (gt-sel: светлых (235,235,235) на ~1000+ больше базы gt-term-out);
#      Ctrl+C копирует его в КАРМАННЫЙ клипборд gui (serial: «gui:
#      clipboard: 12 bytes») и снимает выделение (gt-selcopy — света как
#      у базы); Ctrl+V вставляет байты в строку после набранного «echo »
#      (gt-pasted: собранная строка), Enter исполняет — вторая строка
#      GUI-ALIVE-42 на экране (gt-pasted2), в serial 4 вхождения текста.
#      Маршрут байтов честно двусторонний: ядро (kbd.c) при замороженной
#      консоли (vga_screen_frozen, ioctl KIOCGUI/GUI_ON Этапа 27) НЕ
#      перехватывает ctrl-сочетания в кольцо данных, gui сам решает:
#      есть выделение окна → копирование, нет → сырой 0x03 в sh окна.
#      Консольный путь ядра не тронут — mouse-test/test-login живут.
# Этап 33 добавил (пункты 11-12): курсор-подчёркивание в терминальном
# окне (как в ядре: 8×2 px на дне клетки) и ресайз за любой край/угол:
#  11) без Enter набрано «echo CURSOR» — курсор-линия 8×2 стоит за
#      'R' (gt-cur: at-проверка на (164,152)); 11 backspace стирают
#      строку — курсор вернулся к промпту (gt-cur2: at (76,152));
#      Enter не нажимался — команда не исполнялась, serial не тронут;
#  12) правый край окна тянется мышью (gt-edgeE: рамка 625→637), низ
#      (gt-edgeS: рамка 427→443, панель задач не тронута), левый-верхний
#      угол (gt-edgeNW: x/w и y/h правятся сразу — рамки 30→20 и 52→42,
#      старые места = фон/титулбар); после каждого драга окно возвращают
#      тем же краем/углом — gt-two бьёт рамку (625,240): геометрия
#      восстановлена точно, счётчики окон не поплыли.
# Этап 34 добавил (пункт 13): курсор-иконки ресайза, как у Windows:
#      при наведении на край/угол окна и в тяге курсор меняется на
#      двустороннюю стрелку (SIZENS/SIZEWE/SIZENWSE/SIZENESW с хотспотом
#      в центре): в gt-resize/gt-edgeE/gt-edgeS/gt-edgeNW указатель
#      отдыхаёт на угле/краю — спрайты в кадрах перерисованы, формы
#      приёмки 'at' на этих кадрах выбраны ВНЕ зоны спрайта.
# Таймаут 360 с: загрузка ~3 с + логин ×2 (смена юзера создаёт сеанс заново)
# + ~75 мышиных событий (клик ▼, выбор root/bob, драг выделения, драги
# краёв/углов ×6) + окна.
# Этап 31 добавил: userscontrol bob del/add ДО gui (индемпотентно —
# disk.img персистентен), кнопка ▼ у поля «Логин», выпадающий список
# пользователей (gt-udrop: root hot, bob карточка), выбор bob мышью
# (gt-upicked: поле = bob, фокус на пароль), повторное открытие списка
# и выбор root (набор root руками до этого всё ещё виден в gt-login).
# Этап 36: Ctrl+S в безымянном «Блокноте» больше не сохраняет сразу —
# сначала открывается Save As (gt-saveas: шапка диалога и белое поле),
# затем Enter пишет notes.txt и даёт тост (gt-saved). Подробная приёмка
# редактора — отдельный editor-test, чтобы не удлинять этот сценарий.
# Историческая приёмка GUI Этапов 27-38. Она рассчитана на старую карточку
# входа с полем имени и на экран 640×480; после Этапа 39 (тёмная тема,
# 1024×768, вход только по паролю) оставлена для сравнения и НЕ входит
# в актуальную приёмку. Текущая — gui-test ниже.
gui-test-legacy: $(QEMU_DISK)
	@echo "== gui test (историческая приёмка Этапов 31-36) =="
	@rm -f $(BUILD)/gui-test.log $(BUILD)/gui-qmp.sock \
	       $(BUILD)/gt-*.ppm
	@$(PYTHON) tools/type.py --wait 4 --pause 1 --final 3 \
	    --qmp $(BUILD)/gui-qmp.sock                        \
	    'root'                                             \
	    '{ret}{wait 1}'                                    \
	    'userscontrol bob del{wait 1}'                     \
	    'userscontrol bob add{wait 2}'                     \
	    '/bin/gui{wait 2}'                                 \
	    '{noenter}root{wait 1}'                            \
	    '{shot build/gt-login.ppm}{wait 1}'                \
	    '{mov 128 -29}{wait 1}'                            \
	    '{ldown}{wait 1}{lup}{wait 2}'                     \
	    '{mov -104 31}{wait 1}'                            \
	    '{shot build/gt-udrop.ppm}{wait 1}'                \
	    '{mov 0 26}{wait 1}'                               \
	    '{ldown}{wait 1}{lup}{wait 2}'                     \
	    '{shot build/gt-upicked.ppm}{wait 1}'              \
	    '{mov 104 -57}{wait 1}'                            \
	    '{ldown}{wait 1}{lup}{wait 2}'                     \
	    '{mov -104 31}{wait 1}'                            \
	    '{ldown}{wait 1}{lup}{wait 2}'                     \
	    '{mov -24 -2}{wait 1}'                             \
	    '{ret}{ret}{wait 2}'                               \
	    '{shot build/gt-desktop.ppm}'                      \
	    '{mov -100 90}{mov -100 90}{mov -62 46}{wait 1}'   \
	    '{ldown}{wait 1}{lup}{wait 2}'                     \
	    '{shot build/gt-menu.ppm}'                         \
	    '{mov 24 -80}{mov 24 -104}{wait 1}'                 \
	    '{ldown}{wait 1}{lup}{wait 2}'                     \
	    '{mov 0 40}{wait 1}'                               \
	    '{shot build/gt-term.ppm}'                         \
	    'echo GUI-ALIVE-42{wait 2}'                        \
	    '{shot build/gt-term-out.ppm}'                     \
	    '{mov -70 -226}{ldown}{wait 1}'                    \
	    '{mov 88 0}{wait 1}'                               \
	    '{lup}{wait 2}'                                    \
	    '{shot build/gt-sel.ppm}{wait 1}'                  \
	    '{ctrl-c}{wait 2}'                                 \
	    '{shot build/gt-selcopy.ppm}{wait 1}'              \
	    '{mov 0 90}{wait 1}'                               \
	    '{noenter}echo {wait 1}'                           \
	    '{ctrl-v}{wait 2}'                                 \
	    '{shot build/gt-pasted.ppm}{wait 1}'               \
	    '{ret}{wait 2}'                                    \
	    '{shot build/gt-pasted2.ppm}'                      \
	    '{noenter}echo CURSOR{wait 1}'                     \
	    '{shot build/gt-cur.ppm}{wait 1}'                  \
	    '{noenter}{bs}{bs}{bs}{bs}{bs}{bs}{bs}{bs}{bs}{bs}{bs}{wait 1}' \
	    '{shot build/gt-cur2.ppm}{wait 1}'                 \
	    '{mov -21 136}{wait 1}'                            \
	    '{mov -24 80}{mov -24 64}{wait 1}'                 \
	    '{ldown}{wait 1}{lup}{wait 2}'                     \
	    '{shot build/gt-menu-over-term.ppm}'               \
	    '{mov 100 -80}{mov 100 -80}{mov 92 -66}{mov 50 0}' \
	    '{wait 1}{ldown}{wait 1}{lup}{wait 2}'             \
	    '{shot build/gt-dismiss.ppm}'                      \
	    '{mov -100 -176}{wait 1}'                          \
	    '{ldown}{mov -24 28}{wait 1}{lup}{wait 2}'         \
	    '{shot build/gt-move.ppm}'                         \
	    '{mov 24 -2}{wait 1}'                              \
	    '{ldown}{mov 24 -23}{wait 1}{lup}{wait 2}'         \
	    '{mov 200 0}{mov 58 -3}{wait 1}'                   \
	    '{ldown}{wait 1}{lup}{wait 2}'                     \
	    '{shot build/gt-max.ppm}'                          \
	    '{mov 11 -52}{wait 1}{ldown}{wait 1}{lup}{wait 2}' \
	    '{shot build/gt-min.ppm}'                          \
	    '{mov -160 160}{mov -160 160}{mov -133 134}{wait 1}' \
	    '{ldown}{wait 1}{lup}{wait 2}'                     \
	    '{shot build/gt-restore.ppm}'                      \
	    '{mov 160 -160}{mov 160 -160}{mov 151 -133}{wait 1}' \
	    '{ldown}{wait 1}{lup}{wait 2}'                     \
	    '{mov -4 160}{mov -3 160}{mov 0 89}{wait 1}'       \
	    '{ldown}{mov 8 0}{mov 8 0}{wait 1}{lup}{wait 2}'   \
	    '{shot build/gt-resize.ppm}'                       \
	    '{mov 6 -186}{wait 1}'                             \
	    '{ldown}{mov 12 0}{wait 1}{lup}{wait 2}'           \
	    '{shot build/gt-edgeE.ppm}{wait 1}'                \
	    '{ldown}{mov -12 0}{wait 1}{lup}{wait 2}'          \
	    '{mov -303 189}{wait 1}'                           \
	    '{ldown}{mov 0 16}{wait 1}{lup}{wait 2}'           \
	    '{shot build/gt-edgeS.ppm}{wait 1}'                \
	    '{ldown}{mov 0 -16}{wait 1}{lup}{wait 2}'          \
	    '{mov -284 -368}{wait 1}'                          \
	    '{ldown}{mov -10 -10}{wait 1}{lup}{wait 2}'        \
	    '{shot build/gt-edgeNW.ppm}{wait 1}'               \
	    '{ldown}{mov 10 10}{wait 1}{lup}{wait 2}'          \
	    '{mov 581 365}{wait 1}'                            \
	    '{mov -160 20}{mov -160 20}{mov -160 4}{mov -82 0}' \
	    '{wait 1}{ldown}{wait 1}{lup}{wait 2}'             \
	    '{mov 24 -80}{mov 24 -104}{wait 1}'                 \
	    '{ldown}{wait 1}{lup}{wait 2}'                     \
	    '{mov 0 40}{wait 1}'                               \
	    '{shot build/gt-two.ppm}'                          \
	    '{mov 160 -80}{mov 160 -80}{mov 138 -98}{wait 1}'  \
	    '{ldown}{wait 1}{lup}{wait 2}'                     \
	    '{shot build/gt-behind.ppm}'                       \
	    '{mov -160 90}{mov -160 90}{mov -160 90}{mov -26 132}' \
	    '{wait 1}{ldown}{wait 1}{lup}{wait 2}'             \
	    '{mov 24 -60}{mov 24 -24}{wait 1}'                 \
	    '{shot build/gt-powerhover.ppm}'                   \
	    '{mov 0 40}{wait 1}'                               \
	    '{ldown}{wait 1}{lup}{wait 3}'                     \
	    '{shot build/gt-switch.ppm}'                       \
	    '{noenter}root{wait 1}'                            \
	    '{ret}{ret}{wait 2}'                               \
	    '{mov 160 -160}{mov 54 -22}{wait 1}'               \
	    '{shot build/gt-desktop2.ppm}'                     \
	    '{shot build/gt-clock.ppm}{wait 1}'                \
	    '{mov -100 90}{mov -100 90}{mov -62 46}{wait 1}'   \
	    '{ldown}{wait 1}{lup}{wait 2}'                     \
	    '{mov 24 -80}{mov 24 -104}{wait 1}'                 \
	    '{ldown}{wait 1}{lup}{wait 2}'                     \
	    '{mov 0 40}{wait 1}'                               \
	    '{mov 214 -260}{wait 1}'                           \
	    '{ldown}{wait 0.1}{lup}{wait 0.1}{ldown}{wait 0.1}{lup}{wait 1}' \
	    '{shot build/gt-dblmax.ppm}'                       \
	    '{mov 0 -50}{wait 1}'                              \
	    '{ldown}{wait 0.1}{lup}{wait 0.1}{ldown}{wait 0.1}{lup}{wait 1}' \
	    '{shot build/gt-dblrest.ppm}'                      \
	    '{mov 0 50}{wait 1}'                               \
	    '{ldown}{wait 0.2}{mov -318 38}{wait 1}'           \
	    '{shot build/gt-snapprev.ppm}{wait 0.2}'           \
	    '{lup}{wait 1}'                                    \
	    '{shot build/gt-snapleft.ppm}'                     \
	    '{mov 148 -88}{wait 1}'                            \
	    '{ldown}{wait 0.2}{mov 170 60}{wait 1}{lup}{wait 1}' \
	    '{shot build/gt-unsnap.ppm}'                       \
	    '{ldown}{wait 0.2}{mov 0 -70}{wait 1}'             \
	    '{shot build/gt-topprev.ppm}{wait 0.2}'            \
	    '{lup}{wait 1}'                                    \
	    '{shot build/gt-snaptop.ppm}'                      \
	    '{mov 0 10}{wait 1}'                               \
	    '{ldown}{wait 0.1}{lup}{wait 0.1}{ldown}{wait 0.1}{lup}{wait 1}' \
	    '{shot build/gt-restore2.ppm}'                     \
	    '{mov -214 60}{wait 1}'                            \
	    '{rdown}{wait 0.2}{rup}{wait 1}'                   \
	    '{shot build/gt-ctxwin.ppm}'                       \
	    '{mov 400 240}{wait 1}'                            \
	    '{ldown}{wait 0.2}{lup}{wait 1}'                   \
	    '{mov 114 -12}{wait 1}'                            \
	    '{rdown}{wait 0.2}{rup}{wait 1}'                   \
	    '{shot build/gt-ctxdesk.ppm}'                      \
	    '{mov -120 30}{wait 1}'                            \
	    '{ldown}{wait 0.2}{lup}{wait 2}'                   \
	    '{shot build/gt-edit.ppm}'                         \
	    'Hello REDCAT{noenter}{wait 1}'                    \
	    '{ctrl-s}{wait 1}{noenter}'                        \
	    '{shot build/gt-saveas.ppm}{wait 1}'               \
	    '{ret}{wait 2}'                                    \
	    '{shot build/gt-saved.ppm}{wait 1}'                \
	    '{alt-tab}{wait 0.5}{mov 5 5}{wait 0.5}'           \
	    '{shot build/gt-alttab.ppm}'                       \
	    '{alt-tab}{wait 1}'                                \
	    '{ctrl-d}{wait 1}{noenter}'                        \
	    '{shot build/gt-editclosed.ppm}'                   \
	    'cat \big.txt{wait 2}'                             \
	    '{wheel up}{wheel up}{wheel up}{wait 1}'           \
	    '{shot build/gt-scrolled.ppm}'                     \
	    'echo NEWOUT{wait 2}'                              \
	    '{shot build/gt-indicator.ppm}'                    \
	    '{mov 85 91}{wait 1}'                              \
	    '{ldown}{wait 0.2}{lup}{wait 1}'                   \
	    '{shot build/gt-tail.ppm}'                         \
	    '{mov 15 -226}{wait 1}'                            \
	    '{ldown}{wait 0.2}{mov 0 -116}{wait 0.5}{lup}{wait 1}' \
	    '{shot build/gt-scrollbar.ppm}'                    \
	    'rm /root/.gui-live{wait 1}'                       \
	    'ed /hello.txt{wait 3}'                            \
	    '{shot build/gt-ed-open.ppm}'                      \
	    '{mov -300 150}{wait 0.5}{mov -247 232}{wait 1}'   \
	    '{ldown}{wait 1}{lup}{wait 2}'                     \
	    '{mov 24 -60}{mov 24 -24}{wait 1}'                 \
	    '{mov 0 60}{wait 1}'                               \
	    '{ldown}{wait 1}{lup}{wait 3}'                     \
	    'cat notes.txt{wait 2}'                            | \
	  timeout 480 $(QEMU) -m $(QEMU_MEM) \
	    -drive format=raw,file=$(QEMU_DISK),if=ide \
	    -qmp unix:$(BUILD)/gui-qmp.sock,server=on,wait=off \
	    -display none -serial file:$(BUILD)/gui-test.log -monitor stdio \
	    > $(BUILD)/qemu-gui-mon.log 2>&1 || true
	@test $$(grep -cF "gui: login ok user=root"            $(BUILD)/gui-test.log) -ge 2 && \
	 grep -qF "gui: terminal started"                      $(BUILD)/gui-test.log && \
	 grep -qF "GUI-ALIVE-42"                               $(BUILD)/gui-test.log && \
	 test "$$(grep -caF "GUI-ALIVE-42" $(BUILD)/gui-test.log)" -ge 3 && \
	 grep -qF "gui: clipboard: 12 bytes"                   $(BUILD)/gui-test.log && \
	 grep -qF "gui: window 0: maximized"                   $(BUILD)/gui-test.log && \
	 grep -qF "gui: window 0: restored"                    $(BUILD)/gui-test.log && \
	 grep -qF "gui: terminal closed"                       $(BUILD)/gui-test.log && \
	 grep -qF "gui: session: user switch"                  $(BUILD)/gui-test.log && \
	 grep -qF "gui: bye"                                   $(BUILD)/gui-test.log && \
	 grep -qF "gui: editor started (untitled)"             $(BUILD)/gui-test.log && \
	 grep -qF "gui: editor: dialog save in /"             $(BUILD)/gui-test.log && \
	 grep -qF "gui: editor: saved 12 bytes to /notes.txt"  $(BUILD)/gui-test.log && \
	 grep -qF "gui: editor closed"                         $(BUILD)/gui-test.log && \
	 grep -qF "ed: Notepad request: /hello.txt"            $(BUILD)/gui-test.log && \
	 grep -qF "gui: editor requested: /hello.txt"          $(BUILD)/gui-test.log && \
	 grep -qF "gui: editor: opened 203 bytes from /hello.txt" $(BUILD)/gui-test.log && \
	 grep -qF "gui: alt-tab: focus 0"                      $(BUILD)/gui-test.log && \
	 grep -qF "gui: rclick: window 0 at "                  $(BUILD)/gui-test.log && \
	 grep -qF "gui: rclick: desktop at "                   $(BUILD)/gui-test.log && \
	 grep -qF "gui: context: desktop item 1"               $(BUILD)/gui-test.log && \
	 grep -qF "gui: window 0: snapped left"                $(BUILD)/gui-test.log && \
	 grep -qF "gui: window 0: snapped top"                 $(BUILD)/gui-test.log && \
	 grep -qF "gui: window 0: unsnapped"                   $(BUILD)/gui-test.log && \
	 grep -qF "gui: scrollbar: drag start"                 $(BUILD)/gui-test.log && \
	 grep -qF "gui: new-output: back to tail"              $(BUILD)/gui-test.log && \
	 grep -qF "Hello REDCAT"                               $(BUILD)/gui-test.log && \
	 $(PYTHON) tools/ppm.py $(BUILD)/gt-desktop.ppm        \
	    at 100 430 16 19 32 2 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/gt-desktop.ppm        \
	    at 300 200 26 30 48 2 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/gt-desktop.ppm        \
	    count 18 20 30  14000 15400 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/gt-desktop.ppm        \
	    count 190 40 40 1250 1450 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/gt-desktop.ppm        \
	    count 178 42 46 1450 2000 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/gt-desktop2.ppm       \
	    at 100 430 16 19 32 2 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/gt-desktop2.ppm       \
	    at 300 200 26 30 48 2 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/gt-desktop2.ppm       \
	    count 18 20 30  14000 15400 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/gt-desktop2.ppm       \
	    count 52 58 78  1400 2050 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/gt-login.ppm          \
	    count 36 40 60  29500 33500 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/gt-login.ppm          \
	    count 240 240 240 7400 8300 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/gt-login.ppm          \
	    count 150 32 32  2650 3050 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/gt-login.ppm          \
	    count 52 58 78  250 450 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/gt-login.ppm          \
	    at 40 440 16 18 31 2 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/gt-switch.ppm         \
	    count 36 40 60  29500 33500 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/gt-switch.ppm         \
	    count 240 240 240 7400 8300 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/gt-switch.ppm         \
	    count 150 32 32  2650 3050 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/gt-switch.ppm         \
	    count 52 58 78  250 450 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/gt-switch.ppm         \
	    at 40 440 16 18 31 2 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/gt-udrop.ppm          \
	    count 36 40 60  25500 28200 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/gt-udrop.ppm          \
	    count 52 58 78  4100 5000 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/gt-udrop.ppm          \
	    count 88 96 126  3600 4700 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/gt-udrop.ppm          \
	    count 235 235 235  380 800 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/gt-upicked.ppm        \
	    count 36 40 60  30000 33000 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/gt-upicked.ppm        \
	    count 240 240 240 7400 8600 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/gt-upicked.ppm        \
	    count 150 32 32  2650 3050 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/gt-upicked.ppm        \
	    count 52 58 78  250 450 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/gt-menu.ppm           \
	    count 52 58 78  16000 17500 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/gt-menu.ppm           \
	    count 36 40 60  23000 25500 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/gt-menu.ppm           \
	    count 88 96 126  1500 1850 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/gt-menu.ppm           \
	    count 224 66 66  40 110 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/gt-menu.ppm           \
	    count 200 205 218  120 260 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/gt-term.ppm           \
	    count 150 32 32  10200 11200 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/gt-term.ppm           \
	    count 16 16 20  198000 213000 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/gt-term.ppm           \
	    count 200 205 218  1700 2100 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/gt-term-out.ppm       \
	    count 16 16 20  198000 208500 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/gt-term-out.ppm       \
	    count 235 235 235  900 1450 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/gt-sel.ppm            \
	    count 235 235 235  1800 2600 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/gt-sel.ppm            \
	    count 16 16 20  198000 209000 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/gt-selcopy.ppm        \
	    count 235 235 235  1400 1900 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/gt-pasted.ppm         \
	    count 235 235 235  2000 2500 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/gt-pasted2.ppm        \
	    count 235 235 235  1500 2300 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/gt-cur.ppm            \
	    at 156 184 235 235 235 2 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/gt-cur.ppm            \
	    count 235 235 235  1900 2600 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/gt-cur2.ppm           \
	    at 68 184 235 235 235 2 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/gt-cur2.ppm           \
	    count 235 235 235  1500 2300 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/gt-menu-over-term.ppm \
	    count 16 16 20  165000 170500 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/gt-menu-over-term.ppm \
	    count 36 40 60  23000 25500 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/gt-dismiss.ppm        \
	    none 36 40 60 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/gt-dismiss.ppm        \
	    count 16 16 20  198000 209000 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/gt-dismiss.ppm        \
	    count 52 58 78  2250 2600 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/gt-move.ppm           \
	    at 6 240 200 205 218 2 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/gt-move.ppm           \
	    at 30 240 16 16 20 2 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/gt-move.ppm           \
	    at 100 85 150 32 32 2 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/gt-move.ppm           \
	    at 100 64 31 37 57 2 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/gt-move.ppm           \
	    at 586 240 15 17 28 3 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/gt-max.ppm            \
	    count 150 32 32  11200 12300 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/gt-max.ppm            \
	    count 16 16 20  266000 277000 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/gt-min.ppm            \
	    none 16 16 20 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/gt-min.ppm            \
	    at 300 200 26 30 48 2 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/gt-min.ppm            \
	    count 52 58 78  2300 2650 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/gt-min.ppm            \
	    at 124 466 52 58 78 2 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/gt-restore.ppm        \
	    count 150 32 32  11200 12300 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/gt-resize.ppm         \
	    at 625 240 200 205 218 2 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/gt-resize.ppm         \
	    at 609 240 16 16 20 2 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/gt-resize.ppm         \
	    at 626 240 15 17 28 3 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/gt-edgeE.ppm          \
	    at 637 100 200 205 218 2 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/gt-edgeE.ppm          \
	    at 625 240 16 16 20 2 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/gt-edgeS.ppm          \
	    at 200 443 200 205 218 2 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/gt-edgeS.ppm          \
	    at 200 427 16 16 20 2 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/gt-edgeS.ppm          \
	    at 200 460 18 20 30 2 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/gt-edgeNW.ppm         \
	    at 20 240 200 205 218 2 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/gt-edgeNW.ppm         \
	    at 30 240 16 16 20 2 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/gt-edgeNW.ppm         \
	    at 320 42 200 205 218 2 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/gt-edgeNW.ppm         \
	    at 320 52 150 32 32 2 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/gt-two.ppm            \
	    at 625 240 200 205 218 2 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/gt-two.ppm            \
	    count 150 32 32  10100 11100 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/gt-two.ppm            \
	    count 52 58 78  2900 3250 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/gt-behind.ppm         \
	    count 150 32 32  10000 11100 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/gt-behind.ppm         \
	    count 52 58 78  2900 3250 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/gt-powerhover.ppm     \
	    at 150 385 88 96 126 2 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/gt-powerhover.ppm     \
	    count 88 96 126  2950 3400 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/gt-clock.ppm          \
	    at 543 460 150 155 170 0 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/gt-dblmax.ppm         \
	    at 100 8 150 32 32 2 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/gt-dblmax.ppm         \
	    at 320 300 16 16 20 2 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/gt-dblrest.ppm        \
	    at 100 62 150 32 32 2 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/gt-dblrest.ppm        \
	    at 100 200 16 16 20 2 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/gt-snapprev.ppm       \
	    at 100 200 167 37 37 2 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/gt-snapprev.ppm       \
	    at 400 200 26 30 48 2 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/gt-snapleft.ppm       \
	    at 4 8 150 32 32 2 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/gt-snapleft.ppm       \
	    at 100 200 16 16 20 2 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/gt-snapleft.ppm       \
	    at 400 200 26 30 48 2 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/gt-unsnap.ppm         \
	    at 100 72 150 32 32 2 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/gt-unsnap.ppm         \
	    at 100 200 16 16 20 2 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/gt-topprev.ppm        \
	    at 100 200 167 37 37 2 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/gt-topprev.ppm        \
	    at 600 300 167 37 37 2 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/gt-snaptop.ppm        \
	    at 100 8 150 32 32 2 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/gt-snaptop.ppm        \
	    at 100 100 16 16 20 2 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/gt-restore2.ppm       \
	    at 100 72 150 32 32 2 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/gt-restore2.ppm       \
	    at 100 200 16 16 20 2 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/gt-restore2.ppm       \
	    at 620 300 22 25 41 2 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/gt-ctxwin.ppm         \
	    at 200 80 88 96 126 2 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/gt-ctxwin.ppm         \
	    at 107 105 36 40 60 2 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/gt-ctxdesk.ppm        \
	    at 480 308 88 96 126 2 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/gt-ctxdesk.ppm        \
	    at 475 335 36 40 60 2 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/gt-edit.ppm           \
	    at 100 62 150 32 32 2 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/gt-edit.ppm           \
	    at 100 100 255 255 255 2 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/gt-saveas.ppm         \
	    at 450 100 150 32 32 2 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/gt-saveas.ppm         \
	    at 500 315 255 255 255 2 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/gt-saved.ppm          \
	    at 538 432 36 40 60 2 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/gt-saved.ppm          \
	    at 100 62 150 32 32 2 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/gt-alttab.ppm         \
	    at 210 205 36 40 60 2 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/gt-alttab.ppm         \
	    at 212 225 88 96 126 2 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/gt-alttab.ppm         \
	    at 212 245 52 58 78 2 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/gt-editclosed.ppm     \
	    at 320 200 16 16 20 2 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/gt-editclosed.ppm     \
	    at 620 300 22 25 41 2 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/gt-indicator.ppm      \
	    at 584 424 190 40 40 2 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/gt-indicator.ppm      \
	    at 605 100 38 38 42 2 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/gt-tail.ppm           \
	    at 584 424 16 16 20 2 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/gt-scrollbar.ppm      \
	    at 605 430 38 38 42 2 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/gt-scrollbar.ppm      \
	    at 605 90 150 155 170 2 && \
	 echo "GUI TEST: PASS" || \
	 (echo "GUI TEST: FAIL — build/gui-test.log:"; \
	  md5sum $(BUILD)/gt-*.ppm 2>/dev/null; cat $(BUILD)/gui-test.log; exit 1)

# --- gui-test (Этап 41): актуальная карточка входа и новый десктоп ---------
# Компактная приёмка после интеграции: тёмная тема, вход только по паролю,
# мышиный клик по «Пуск» на нижней панели, клавиатурное меню, «Настройки»,
# русская раскладка, защита от второго GUI, остановка/статус/повторный
# запуск через systemconf. Историческая 121-проверочная приёмка Этапов
# 27–38 осталась выше под именем gui-test-legacy: она привязана к старой
# карточке входа и 640×480.
gui-test: $(QEMU_DISK)
	@echo "== gui test (Этап 41: панель, меню, тема, настройки, процесс) =="
	@rm -f $(BUILD)/gui41-test.log $(BUILD)/gui41-qmp.sock \
	       $(BUILD)/gt41-*.ppm
	@$(PYTHON) tools/type.py --wait 4 --pause 1 --final 3 \
	    --qmp $(BUILD)/gui41-qmp.sock                    \
	    'root'                                           \
	    '{ret}{wait 2}'                                  \
	    '/bin/gui{wait 5}'                               \
	    '{shot build/gt41-login.ppm}{wait 1}'            \
	    '{ret}{wait 5}'                                  \
	    '{shot build/gt41-desktop.ppm}{wait 1}'          \
	    '{mov -127 127}{mov -127 127}{mov -127 116}{mov -73 0}{wait 1}' \
	    '{shot build/gt41-start.ppm}{wait 1}'            \
	    '{ldown}{wait .2}{lup}{wait 2}'                  \
	    '{shot build/gt41-menu.ppm}{wait 1}'             \
	    '{down}{down}{down}{down}{ret}{wait 3}'          \
	    '{shot build/gt41-settings.ppm}{wait 1}'         \
	    '{esc}{wait 2}'                                  \
	    '{ctrl-esc}{wait 2}'                             \
	    '{down}{ret}{wait 3}'                            \
	    '{shot build/gt41-term.ppm}{wait 1}'             \
	    'echo {noenter}'                                 \
	    '{alt-shift}{wait 1}'                            \
	    'ghbdtn'                                         \
	    '{wait 2}'                                       \
	    '{alt-shift}{wait 1}'                            \
	    'systemconf process status gui{wait 1}'          \
	    'systemconf process start gui{wait 2}'           \
	    'systemconf process stop gui'                    \
	    '{wait 4}'                                       \
	    '{shot build/gt41-stopped.ppm}{wait 1}'          \
	    'systemconf process status gui{wait 1}'          \
	    'systemconf process start gui{wait 5}'           \
	    '{shot build/gt41-restarted.ppm}{wait 1}'        \
	    '{ret}{wait 5}'                                  \
	    '{shot build/gt41-second.ppm}{wait 1}'           \
	    2>/dev/null | timeout 105 $(QEMU) -m $(QEMU_MEM) \
	    -drive format=raw,file=$(QEMU_DISK),if=ide \
	    -qmp unix:$(BUILD)/gui41-qmp.sock,server=on,wait=off \
	    -display none -serial file:$(BUILD)/gui41-test.log -monitor stdio \
	    > $(BUILD)/qemu-gui41-mon.log 2>&1 || true
	@tr -d '\r' < $(BUILD)/gui41-test.log > $(BUILD)/gui41-test.txt && \
	 test "$$(grep -cF 'gui: login ok user=root' $(BUILD)/gui41-test.txt)" = 2 && \
	 grep -qF 'gui: terminal started' $(BUILD)/gui41-test.txt && \
	 grep -qF 'привет' $(BUILD)/gui41-test.txt && \
	 grep -qF 'gui: running' $(BUILD)/gui41-test.txt && \
	 grep -qF 'systemconf: gui is already running' $(BUILD)/gui41-test.txt && \
	 grep -qF 'gui: not running' $(BUILD)/gui41-test.txt && \
	 grep -qF 'gui: stop requested' $(BUILD)/gui41-test.txt && \
	 ! grep -qF 'gui: login denied' $(BUILD)/gui41-test.txt && \
	 test -s $(BUILD)/gt41-login.ppm && \
	 test -s $(BUILD)/gt41-desktop.ppm && \
	 test -s $(BUILD)/gt41-start.ppm && \
	 test -s $(BUILD)/gt41-menu.ppm && \
	 test -s $(BUILD)/gt41-settings.ppm && \
	 test -s $(BUILD)/gt41-term.ppm && \
	 test -s $(BUILD)/gt41-stopped.ppm && \
	 test -s $(BUILD)/gt41-restarted.ppm && \
	 test -s $(BUILD)/gt41-second.ppm && \
	 $(PYTHON) tools/ppm.py $(BUILD)/gt41-desktop.ppm \
	    at 512 750 26 6 9 2 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/gt41-settings.ppm \
	    at 400 300 158 26 32 2 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/gt41-settings.ppm \
	    at 400 350 22 8 11 2 && \
	 echo "GUI TEST: PASS" || \
	 (echo "GUI TEST: FAIL — build/gui41-test.log:"; \
	  tail -100 $(BUILD)/gui41-test.log; exit 1)

# --- explorer-test (Этап 38): настоящий проводник ---------------------------
# Сценарий идёт путями пользователя: «Пуск» → Проводник, кнопки Назад/Вверх/
# Обновить, двойной щелчок, клавиши. Проверяются три ассоциации:
#   · .sh               → Терминал и `sh -s` (скрипт, затем живой prompt);
#   · известный .txt    → Блокнот;
#   · имя без расширения→ вопрос «Чем открыть?» с Блокнотом, Терминалом
#                          и Отменой. Отмена — отдельным щелчком, чтобы
#                          доказать её серийным логом, а не только картинкой.
# В фикстурах /root лежат demo.sh, readme (без расширения), sub/inside.txt.
explorer-test: $(QEMU_DISK)
	@echo "== explorer test (Проводник Этапа 38) =="
	@rm -f $(BUILD)/explorer-test.log $(BUILD)/explorer-qmp.sock \
	       $(BUILD)/ext-*.ppm
	@$(PYTHON) tools/type.py --wait 4 --pause 1 --final 3 \
	    --qmp $(BUILD)/explorer-qmp.sock                   \
	    'root'                                             \
	    '{ret}{wait 1}'                                    \
	    '/bin/gui{wait 2}'                                 \
	    '{noenter}root{wait 1}'                            \
	    '{ret}{ret}{wait 2}'                               \
	    '{mov -500 -500}{wait 0.5}'                        \
	    '{mov 50 100}{wait 0.2}{mov 8 100}{wait 0.2}{mov 0 100}{wait 0.2}{mov 0 100}{wait 0.2}{mov 0 66}{wait 0.5}' \
	    '{ldown}{wait 0.2}{lup}{wait 0.8}'                 \
	    '{shot build/ext-menu.ppm}'                        \
	    '{mov 0 -80}{wait 0.2}{mov 0 -64}{wait 0.4}'       \
	    '{ldown}{wait 0.2}{lup}{wait 2}'                   \
	    '{shot build/ext-start.ppm}'                       \
	    '{mov 100 -100}{wait 0.2}{mov 74 -146}{wait 0.4}'  \
	    '{ldown}{wait 0.2}{lup}{wait 1}'                   \
	    '{mov -132 44}{wait 0.3}'                          \
	    '{ldown}{wait 0.1}{lup}{wait 0.1}{ldown}{wait 0.1}{lup}{wait 2}' \
	    '{shot build/ext-sub.ppm}'                         \
	    '{mov 8 -44}{wait 0.4}{ldown}{wait 0.2}{lup}{wait 1}' \
	    '{mov -56 0}{wait 0.4}{ldown}{wait 0.2}{lup}{wait 1}' \
	    '{shot build/ext-back.ppm}'                        \
	    '{mov 56 0}{wait 0.4}{ldown}{wait 0.2}{lup}{wait 1}' \
	    '{mov -8 94}{wait 0.3}'                            \
	    '{ldown}{wait 0.1}{lup}{wait 0.1}{ldown}{wait 0.1}{lup}{wait 2}' \
	    '{shot build/ext-notepad.ppm}'                     \
	    '{noenter}{ctrl-d}{wait 1}'                        \
	    '{up}{up}{noenter}'                                \
	    '{ret}{wait 2}'                                    \
	    '{shot build/ext-script.ppm}'                      \
	    '{noenter}{ctrl-d}{wait 1}'                        \
	    '{down}{noenter}'                                  \
	    '{ret}{wait 2}'                                    \
	    '{shot build/ext-choose.ppm}'                      \
	    '{ret}{wait 2}'                                    \
	    '{shot build/ext-note.ppm}'                        \
	    '{noenter}{ctrl-d}{wait 1}'                        \
	    '{ret}{wait 2}'                                    \
	    '{down}{noenter}'                                  \
	    '{ret}{wait 2}'                                    \
	    '{shot build/ext-script-readme.ppm}'               \
	    '{noenter}{ctrl-d}{wait 1}'                        \
	    '{ret}{wait 2}'                                    \
	    '{mov 100 123}{wait 0.4}'                          \
	    '{ldown}{wait 0.2}{lup}{wait 1}'                   \
	    '{shot build/ext-cancel.ppm}'                      \
	  | timeout 150 $(QEMU) -m $(QEMU_MEM) \
	    -drive format=raw,file=$(QEMU_DISK),if=ide \
	    -qmp unix:$(BUILD)/explorer-qmp.sock,server=on,wait=off \
	    -display none -serial file:$(BUILD)/explorer-test.log -monitor stdio \
	    > $(BUILD)/qemu-explorer-mon.log 2>&1 || true
	@grep -qF "gui: explorer started in /root"             $(BUILD)/explorer-test.log && \
	 grep -qF "gui: explorer: refresh /root"              $(BUILD)/explorer-test.log && \
	 grep -qF "gui: explorer: navigate /root/sub"         $(BUILD)/explorer-test.log && \
	 grep -qF "gui: explorer: navigate /root"             $(BUILD)/explorer-test.log && \
	 grep -qF "gui: explorer: back /root/sub"             $(BUILD)/explorer-test.log && \
	 grep -qF "gui: explorer: open text /root/welcome.txt" $(BUILD)/explorer-test.log && \
	 grep -qF "gui: explorer: open script /root/demo.sh"   $(BUILD)/explorer-test.log && \
	 grep -qF "gui: explorer: chooser /root/readme"        $(BUILD)/explorer-test.log && \
	 test "$$(grep -caF "gui: explorer: chooser /root/readme" $(BUILD)/explorer-test.log)" -ge 3 && \
	 grep -qF "gui: explorer: open text /root/readme"      $(BUILD)/explorer-test.log && \
	 grep -qF "gui: explorer: open script /root/readme"    $(BUILD)/explorer-test.log && \
	 grep -qF "gui: explorer: chooser canceled"            $(BUILD)/explorer-test.log && \
	 grep -qF "sh: script /root/demo.sh"                   $(BUILD)/explorer-test.log && \
	 grep -qF "EXPLORER-SCRIPT-OK"                         $(BUILD)/explorer-test.log && \
	 grep -qF "sh: script /root/readme"                    $(BUILD)/explorer-test.log && \
	 grep -qF "CHOOSER-TERMINAL-OK"                        $(BUILD)/explorer-test.log && \
	 grep -qF "gui: editor: opened 55 bytes from /root/welcome.txt" $(BUILD)/explorer-test.log && \
	 grep -qF "gui: editor: opened 25 bytes from /root/readme"      $(BUILD)/explorer-test.log && \
	 test "$$(grep -caF "gui: terminal closed" $(BUILD)/explorer-test.log)" -ge 2 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/ext-start.ppm         \
	    at 100 50 150 32 32 2 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/ext-start.ppm         \
	    at 300 100 0 120 215 2 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/ext-start.ppm         \
	    at 400 76 255 255 255 2 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/ext-start.ppm         \
	    at 300 125 248 248 250 2 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/ext-start.ppm         \
	    at 31 114 196 132 24 2 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/ext-start.ppm         \
	    at 31 135 58 62 74 2 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/ext-start.ppm         \
	    at 300 415 232 234 240 2 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/ext-start.ppm         \
	    at 10 10 34 40 61 2 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/ext-sub.ppm           \
	    at 31 115 58 62 74 2 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/ext-sub.ppm           \
	    at 300 100 0 120 215 2 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/ext-notepad.ppm       \
	    at 100 62 150 32 32 2 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/ext-notepad.ppm       \
	    at 300 100 255 255 255 2 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/ext-script.ppm        \
	    at 100 62 150 32 32 2 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/ext-script.ppm        \
	    at 300 100 16 16 20 2 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/ext-choose.ppm        \
	    at 320 150 150 32 32 2 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/ext-choose.ppm        \
	    at 450 225 0 120 215 2 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/ext-choose.ppm        \
	    at 450 190 255 255 255 2 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/ext-note.ppm          \
	    at 100 62 150 32 32 2 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/ext-note.ppm          \
	    at 300 100 255 255 255 2 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/ext-script-readme.ppm \
	    at 100 62 150 32 32 2 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/ext-script-readme.ppm \
	    at 300 100 16 16 20 2 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/ext-cancel.ppm        \
	    at 300 155 0 120 215 2 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/ext-cancel.ppm        \
	    at 320 340 248 248 250 2 && \
	 echo "EXPLORER TEST: PASS" || \
	 (echo "EXPLORER TEST: FAIL — build/explorer-test.log:"; \
	  md5sum $(BUILD)/ext-*.ppm 2>/dev/null; \
	  cat $(BUILD)/explorer-test.log; exit 1)

# --- editor-test (Этап 36): подробная приёмка «Блокнота» -------------------
# gui-test проверяет совместимость: запуск, Save As, тост, Alt+Tab, закрытие.
# Здесь — то, что в длинном сценарии было бы шумно: выделение мышью,
# Ctrl+A/X/V/Z, перенос по словам и честный вопрос о несохранённом тексте.
# Только клавиши и мышь, как у пользователя; Enter после служебных команд
# подавляется {noenter}, иначе type.py сам нажмёт его и сломает сценарий.
editor-test: $(QEMU_DISK)
	@echo "== editor test (Блокнот Этапа 36) =="
	@rm -f $(BUILD)/editor-test.log $(BUILD)/editor-qmp.sock \
	       $(BUILD)/edt-*.ppm
	@$(PYTHON) tools/type.py --wait 4 --pause 1 --final 3 \
	    --qmp $(BUILD)/editor-qmp.sock                     \
	    'root'                                             \
	    '{ret}{wait 1}'                                    \
	    '/bin/gui{wait 2}'                                 \
	    '{noenter}root{wait 1}'                            \
	    '{ret}{ret}{wait 2}'                               \
	    '{mov -500 -500}{wait 0.5}'                        \
	    '{mov 50 100}{wait 0.2}{mov 8 100}{wait 0.2}{mov 0 100}{wait 0.2}{mov 0 100}{wait 0.2}{mov 0 66}{wait 0.5}' \
	    '{ldown}{wait 0.2}{lup}{wait 0.8}'                 \
	    '{mov 0 -70}{wait 0.2}{mov 0 -70}{wait 0.2}{mov 0 -24}{wait 0.5}' \
	    '{ldown}{wait 0.2}{lup}{wait 2}'                   \
	    '{shot build/edt-start.ppm}'                       \
	    '{mov 42 -202}{wait 0.3}{ldown}{wait 0.2}{lup}{wait 0.5}' \
	    'one two{noenter}{wait 0.5}'                       \
	    '{mov 50 0}{wait 0.5}{ldown}{wait 1}'              \
	    '{mov -50 0}{wait 1}{mov -50 0}{wait 1}{lup}{wait 1}' \
	    '{shot build/edt-drag.ppm}'                        \
	    '{ctrl-a}{wait 0.5}{noenter}'                      \
	    '{shot build/edt-selection.ppm}'                   \
	    '{ctrl-x}{wait 0.5}{noenter}'                      \
	    '{ctrl-v}{wait 0.5}{noenter}'                      \
	    '{ctrl-z}{wait 0.5}{noenter}'                      \
	    'ok{noenter}{wait 0.5}'                            \
	    '{ctrl-s}{wait 1}{noenter}'                        \
	    '{shot build/edt-saveas.ppm}{wait 1}'              \
	    '{ret}{wait 2}'                                    \
	    '{shot build/edt-saved.ppm}'                       \
	    '012345678901234567890123456789012345678901234567890123456789012345678901234567890123456789{noenter}{wait 0.5}' \
	    '{mov 98 -16}{wait 0.4}{ldown}{wait 0.2}{lup}{wait 0.6}' \
	    '{mov 4 20}{wait 0.3}{ldown}{wait 0.2}{lup}{wait 0.8}' \
	    '{shot build/edt-nowrap.ppm}'                      \
	    '{mov -4 -20}{wait 0.4}{ldown}{wait 0.2}{lup}{wait 0.6}' \
	    '{mov 4 20}{wait 0.3}{ldown}{wait 0.2}{lup}{wait 0.8}' \
	    '{shot build/edt-wrap.ppm}'                        \
	    '{ctrl-w}{wait 1}{noenter}'                        \
	    '{shot build/edt-ask.ppm}'                         \
	    '{mov -100 -100}{wait 0.2}{mov -52 -4}{wait 0.3}'  \
	    '{mov 100 100}{wait 0.2}{mov 100 100}{wait 0.2}{mov 100 93}{wait 0.2}{mov 56 0}{wait 0.4}' \
	    '{ldown}{wait 0.2}{lup}{wait 1}'                   \
	    '{shot build/edt-closed.ppm}'                      \
	  | timeout 180 $(QEMU) -m $(QEMU_MEM) \
	    -drive format=raw,file=$(QEMU_DISK),if=ide \
	    -qmp unix:$(BUILD)/editor-qmp.sock,server=on,wait=off \
	    -display none -serial file:$(BUILD)/editor-test.log -monitor stdio \
	    > $(BUILD)/qemu-editor-mon.log 2>&1 || true
	@grep -qF "gui: editor started (untitled)"             $(BUILD)/editor-test.log && \
	 grep -qF "gui: editor: dialog save in /"             $(BUILD)/editor-test.log && \
	 grep -qF "gui: editor: saved 2 bytes to /notes.txt"  $(BUILD)/editor-test.log && \
	 grep -qF "gui: editor: prompt save changes"          $(BUILD)/editor-test.log && \
	 grep -qF "gui: editor closed"                        $(BUILD)/editor-test.log && \
	 $(PYTHON) tools/ppm.py $(BUILD)/edt-start.ppm        \
	    at 100 62 150 32 32 2 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/edt-start.ppm        \
	    at 100 100 255 255 255 2 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/edt-selection.ppm    \
	    count 0 120 215 200 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/edt-saveas.ppm       \
	    at 450 100 150 32 32 2 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/edt-saveas.ppm       \
	    at 500 315 255 255 255 2 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/edt-nowrap.ppm       \
	    at 100 404 240 240 240 2 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/edt-wrap.ppm         \
	    at 100 404 255 255 255 2 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/edt-ask.ppm          \
	    at 450 180 150 32 32 2 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/edt-ask.ppm          \
	    at 252 293 0 120 215 2 && \
	 $(PYTHON) tools/ppm.py $(BUILD)/edt-closed.ppm       \
	    at 320 200 26 30 48 2 && \
	 echo "EDITOR TEST: PASS" || \
	 (echo "EDITOR TEST: FAIL — build/editor-test.log:"; \
	  md5sum $(BUILD)/edt-*.ppm 2>/dev/null; cat $(BUILD)/editor-test.log; exit 1)

# --- vim-test: полноэкранный редактор Этапа 37 ---------------------------------
# Проверяем не «экран красиво нарисован», а реальные байты на диске после
# настоящих клавиш: операторы/count/motion, поиск, :s, undo/redo, точку,
# visual, регистр, Home/End/Delete и отказ :q для грязного буфера.
vim-test: $(QEMU_DISK)
	@echo "== vim test (полноэкранный редактор Этапа 37) =="
	@rm -f $(BUILD)/vim-test.log $(BUILD)/vim-test.txt
	@$(PYTHON) tools/type.py --wait 4 --delay 0.045 --pause 0.65 --final 4 \
	    'root'                                                     \
	    '{ret}{wait 1}'                                            \
	    'vim --version'                                            \
	    'touch /root/.gui-live'                                    \
	    'vim /hello.txt'                                           \
	    'rm /root/.gui-live'                                       \
	    'echo line1 > /vim.txt'                                    \
	    'echo line2 >> /vim.txt'                                   \
	    'echo line3 >> /vim.txt'                                   \
	    'vim /vim.txt'                                             \
	    '{noenter}G' '{noenter}A' '{noenter}!' '{noenter}{esc}'    \
	    '{noenter}gg' '{noenter}dd' '{noenter}p'                   \
	    ':%s/line/LINE/g'                                          \
	    ':wq'                                                      \
	    'cat /vim.txt'                                             \
	    'vim /vim.txt'                                             \
	    '/LINE3'                                                   \
	    '{noenter}x' '{noenter}.'                                  \
	    '{noenter}u' '{noenter}u'                                  \
	    '{noenter}{ctrl-r}' '{noenter}{ctrl-r}'                    \
	    ':wq'                                                      \
	    'cat /vim.txt'                                             \
	    'echo abcdef > /vis.txt'                                   \
	    'vim /vis.txt'                                             \
	    '{noenter}0' '{noenter}v' '{noenter}l' '{noenter}l'        \
	    '{noenter}y' '{noenter}$$' '{noenter}p'                     \
	    ':wq'                                                      \
	    'cat /vis.txt'                                             \
	    'echo abc > /key.txt'                                      \
	    'vim /key.txt'                                             \
	    '{noenter}A' '{noenter}d' '{noenter}{home}'                \
	    '{noenter}X' '{noenter}{end}' '{noenter}Y'                 \
	    '{noenter}{esc}' ':wq'                                     \
	    'cat /key.txt'                                             \
	    'vim /key.txt'                                             \
	    '{noenter}0' '{noenter}{del}' ':wq'                        \
	    'cat /key.txt'                                             \
	    'echo one > /dg.txt'                                       \
	    'echo two >> /dg.txt'                                      \
	    'echo three >> /dg.txt'                                    \
	    'vim /dg.txt' '{noenter}j' '{noenter}dgg' ':wq'            \
	    'cat /dg.txt'                                              \
	    'echo keep > /keep.txt'                                    \
	    'vim /keep.txt'                                            \
	    '{noenter}i' '{noenter}X' '{noenter}{esc}'                 \
	    ':q'                                                       \
	    ':q!'                                                      \
	    'cat /keep.txt'                                            \
	    'exit'                                                     \
	  | timeout 150 $(QEMU) -m $(QEMU_MEM) \
	    -drive format=raw,file=$(QEMU_DISK),if=ide \
	    -display none -serial file:$(BUILD)/vim-test.log -monitor stdio \
	    > $(BUILD)/qemu-vim-mon.log 2>&1 || true
	@tr -d '\r' < $(BUILD)/vim-test.log > $(BUILD)/vim-test.txt && \
	 grep -qF "vim 1.0 (RedCatOS stage 37; Vim-compatible, SIMPLIFIED)" $(BUILD)/vim-test.txt && \
	 grep -qF "vim: use ed in the graphical session (Notepad)" $(BUILD)/vim-test.txt && \
	 grep -qF "vim: opened /vim.txt (17 bytes, 3 lines)"     $(BUILD)/vim-test.txt && \
	 grep -qx "LINE2"                                        $(BUILD)/vim-test.txt && \
	 grep -qx "LINE1"                                        $(BUILD)/vim-test.txt && \
	 grep -qx "LINE3!"                                       $(BUILD)/vim-test.txt && \
	 grep -qx "NE3!"                                         $(BUILD)/vim-test.txt && \
	 grep -qF "substituted"                                  $(BUILD)/vim-test.txt && \
	 grep -qx "abcdefabc"                                    $(BUILD)/vim-test.txt && \
	 grep -qx "XabcdY"                                       $(BUILD)/vim-test.txt && \
	 grep -qx "abcdY"                                        $(BUILD)/vim-test.txt && \
	 grep -qx "three"                                        $(BUILD)/vim-test.txt && \
	 grep -qx "keep"                                         $(BUILD)/vim-test.txt && \
	 grep -qF "E37: No write since last change"              $(BUILD)/vim-test.txt && \
	 grep -qF "vim: bye (1 lines, 5 bytes, modified)"         $(BUILD)/vim-test.txt && \
	 echo "VIM TEST: PASS" || \
	 (echo "VIM TEST: FAIL — build/vim-test.log:"; tail -80 $(BUILD)/vim-test.log; exit 1)

# --- gui-power-test (Этап 40, опционально): питание ПУБЛИЧНО --------------
# gui-test НЕ трогает пункты питания (машина теста обязана дожить до конца
# сценария). Этот таргет отдельной сессией делает ровно то, что gui-test
# не мог: логин → «Пуск» → стрелками «Выключить» → Enter → \bin\poweroff.
# Доказательство — СЕРИАЛ: честный trace gui и ACPI power-off ядра, после
# которого QEMU завершается сам — quit не шлём, «повисший» poweroff ловится.
gui-power-test: $(QEMU_DISK)
	@echo "== gui power test: пункт «Выключить» в меню gui =="
	@rm -f $(BUILD)/gui-power.log $(BUILD)/gui-power.log.mon
	@$(PYTHON) tools/power_check.py \
	    --qemu "$(QEMU)" --mem "$(QEMU_MEM)" --disk "$(QEMU_DISK)" \
	    --log $(BUILD)/gui-power.log --timeout 45 --expect off \
	    --require "gui: menu -> poweroff" \
	    --require "power: ACPI power-off via port 0x0604" \
	    --cmd 'root' --cmd '{ret}{wait 2}' \
	    --cmd '/bin/gui{wait 5}' --cmd '{ret}{wait 5}' \
	    --cmd '{ctrl-esc}{wait 2}' --cmd '{up}{up}{ret}' \
	    --quiet && \
	 echo "GUI POWER TEST: PASS" || \
	 (echo "GUI POWER TEST: FAIL — build/gui-power.log:"; \
	  cat $(BUILD)/gui-power.log; exit 1)

# --- самопроверка TLS на хосте (Этап 13.14) --------------------------------
# Крипта (`tls.c` + x509/p256/bignum/sha256/aes/gcm) собирается ГОСТЕВЫМ gcc
# и гоняет KAT-векторы: sha256/hmac/aes/gcm/bignum/p256/ecdsa/ecdh/rsa/x509.
# Это тот же код, что уходит в /bin/curl, — просто компилируется под хост
# (-DEDU_STDINC_HOST, см. libc/include/stdint.h), поэтому баг крипты виден
# за секунды, без QEMU. Сеть не нужна: `make tls-hosttest`.
tls-hosttest:
	@echo "== TLS selftest (хост-сборка крипты, KAT-векторы) =="
	@mkdir -p $(BUILD)
	@$(HOSTCC) -O2 -Wall -Wextra -Werror -fno-builtin -DEDU_STDINC_HOST \
	    -Ilibc/include -o $(BUILD)/tls_hosttest tools/tls_hosttest.c \
	    libc/src/tls.c libc/src/x509.c libc/src/p256.c libc/src/bignum.c \
	    libc/src/sha256.c libc/src/sha512.c libc/src/aes.c libc/src/gcm.c && \
	  ./$(BUILD)/tls_hosttest selftest && \
	  echo "TLS HOSTTEST: PASS" || \
	  (echo "TLS HOSTTEST: FAIL"; exit 1)

# --- самопроверка интерпретатора C на хосте (Этап 15) ------------------------
# user/cc.c собирается хостовым gcc с -DCC_HOST и гоняет tests/cc/*.c,
# сверяя stdout с эталоном *.out; neg/*.c обязаны упасть (код 2 — разбор,
# 3 — runtime). REPL проверяется пайпом: пустая строка завершает сеанс.
# Это тот же код, что уходит в /bin/cc, — баг парсера или VM виден за
# секунды, без QEMU. Образ и сеть не нужны: `make cc-hosttest`.
cc-hosttest:
	@echo "== CC selftest (хост-сборка интерпретатора C) =="
	@mkdir -p $(BUILD)
	@$(HOSTCC) -DCC_HOST -O2 -Wall -Wextra -Werror -o $(BUILD)/cc_host user/cc.c
	@set -e; for f in tests/cc/[0-9]*.c; do \
	    b=$${f%.c}; \
	    $(BUILD)/cc_host "$$f" > $(BUILD)/cc-host.out 2>&1; \
	    diff -u "$$b.out" $(BUILD)/cc-host.out; \
	    echo "  ok  $$f"; \
	done
	@set -e; for f in tests/cc/neg/*.c; do \
	    if $(BUILD)/cc_host "$$f" > /dev/null 2>&1; then \
	        echo "CC HOSTTEST: FAIL — $$f не упал"; exit 1; fi; \
	    echo "  ok  $$f (падает, как и должен)"; \
	done
	@printf 'int x = 6 * 7;\nx\nprintf("cc-repl: ok %%d\\n", x);\nint i = 0; while (i < 3) i++;\ni\n\n' \
	    | $(BUILD)/cc_host > $(BUILD)/cc-host-repl.out 2>&1; \
	grep -qF "cc> 42" $(BUILD)/cc-host-repl.out && \
	grep -qF "cc-repl: ok 42" $(BUILD)/cc-host-repl.out && \
	grep -qF "cc> 3" $(BUILD)/cc-host-repl.out && \
	grep -qF "пока!" $(BUILD)/cc-host-repl.out || \
	{ echo "CC HOSTTEST: FAIL — REPL:"; cat $(BUILD)/cc-host-repl.out; exit 1; }
	@echo "  ok  REPL (выражения, while, printf, выход по пустой строке)"
	@echo "CC HOSTTEST: PASS"

# --- cc-test: /bin/cc В QEMU (Этап 15) ---------------------------------------
# Гостевая приёмка: файловый режим по /cc-tests/*.c (в образ их кладёт
# CC_TEST_FILES, см. правило SFS_IMG), негативные случаи — runtime (код 3)
# и ошибка разбора (код 2), — и REPL, куда type.py печатает определения:
# литеральная '{' набирается как {{ (см. tools/type.py). В `make test`
# входят только дымовые cc-команды — эта цель прогоняет полную батарею.
cc-test: $(QEMU_DISK)
	@echo "== cc test (интерпретатор C в QEMU: файл + REPL + негатив) =="
	@rm -f $(BUILD)/cc-test.img $(BUILD)/cc-test.log
	@cp -f $(QEMU_DISK) $(BUILD)/cc-test.img
	@$(PYTHON) tools/type.py --wait 5 --pause 1 --final 8 \
	    'root'                                                          \
	    '{ret}'                                                         \
	    'ls /cc-tests'                                                  \
	    'cc /cc-tests/g1-showcase.c test-arg'                           \
	    'cc /cc-tests/g2-fail.c'                                        \
	    'cc /cc-tests/g3-parse-fail.c'                                  \
	    'cc /cc-tests/nosuch.c'                                         \
	    'cc'                                                            \
	    'int x = 6 * 7;'                                                \
	    'x'                                                             \
	    'int a[3] = {{1,2,3}; a[1]'                                     \
	    'struct P {{ int a; int b; };'                                  \
	    'struct P p; p.a = 3; p.b = 4;'                                 \
	    'p.a + p.b'                                                     \
	    'printf("cc-repl: ok\n");'                                      \
	    '{ret}'                                                         \
	    2>/dev/null | \
	  timeout 180 $(QEMU) -m $(QEMU_MEM) \
	    -drive format=raw,file=$(BUILD)/cc-test.img,if=ide \
	    -display none -serial file:$(BUILD)/cc-test.log -monitor stdio \
	    > $(BUILD)/qemu-cc-mon.log 2>&1 || true
	@tr -d '\r' < $(BUILD)/cc-test.log > $(BUILD)/cc-test.txt && \
	grep -qF "g1-showcase.c"                     $(BUILD)/cc-test.txt && \
	grep -qF "cc-g1: args=2 first=test-arg"      $(BUILD)/cc-test.txt && \
	grep -qF "cc-g1: fib(10)=55"                 $(BUILD)/cc-test.txt && \
	grep -qF "cc-g1: sum1..100=5050"             $(BUILD)/cc-test.txt && \
	grep -qF "cc-g1: point=30,12 size=8"         $(BUILD)/cc-test.txt && \
	grep -qF "cc-g1: str=RedCatOS len=8"         $(BUILD)/cc-test.txt && \
	grep -qF "cc-g1: table=20"                   $(BUILD)/cc-test.txt && \
	grep -qF "cc-g1: switch=two"                 $(BUILD)/cc-test.txt && \
	grep -qF "cc-g1: done"                       $(BUILD)/cc-test.txt && \
	grep -qF "runtime error: деление на ноль"    $(BUILD)/cc-test.txt && \
	grep -qF "goto не поддерживается"            $(BUILD)/cc-test.txt && \
	grep -qF "cc: не удалось открыть /cc-tests/nosuch.c" $(BUILD)/cc-test.txt && \
	grep -qF 'cc> int x = 6 * 7;'                $(BUILD)/cc-test.txt && \
	grep -qx "42"                                $(BUILD)/cc-test.txt && \
	grep -qx "2"                                 $(BUILD)/cc-test.txt && \
	grep -qF 'cc> struct P { int a; int b; };'   $(BUILD)/cc-test.txt && \
	grep -qx "7"                                 $(BUILD)/cc-test.txt && \
	grep -qF 'cc> printf("cc-repl: ok\n");'      $(BUILD)/cc-test.txt && \
	grep -qF "cc-repl: ok"                       $(BUILD)/cc-test.txt && \
	grep -qF "пока!"                             $(BUILD)/cc-test.txt && \
	echo "CC TEST: PASS" || \
	(echo "CC TEST: FAIL — build/cc-test.log:"; tail -60 $(BUILD)/cc-test.log; exit 1)

# --- пакет автообновления (Этап 16) -----------------------------------------
# Собирает VERSION/MANIFEST/REMOVE/files/ из текущего дерева: rootfs/ +
# свежие бинарники из build/bin. Каталог по умолчанию — build/update-repo,
# но для пуша в GitHub указывают КЛОН репозитория:
#   make update-bundle UPDATE_DIR=~/redcatos-updates
#   cd ~/redcatos-updates && git add -A && git commit -m "update: 16" && git push
# mkupdate.py чистит в UPDATE_DIR только управляемые нами файлы — .git
# и прочее чужое не трогает, поэтому каталогом безопасно быть клоном.
# --remove (Этап 26): v26 — обновление-«удаление»: 67 (команда-вес, §19.2)
# выведена из дистрибутива, и REMOVE уводит её из уже установленных ОС.
# vim возвращён в v37 (docs §28), поэтому его больше НЕ удаляем: пакет
# ставит новый bin/vim поверх легаси-заглушки. Пути не должны попадать
# в install и remove одновременно — mkupdate это проверяет.
UPDATE_DIR ?= $(BUILD)/update-repo

update-bundle: $(USER_BINS) $(BUILD)/kernel.bin tools/mkupdate.py
	@$(PYTHON) tools/mkupdate.py --root $(ROOTFS) --out $(UPDATE_DIR) \
	    --kernel $(BUILD)/kernel.bin \
	    --remove bin/67 \
	    $(foreach b,$(USER_BINS),--install bin/$(notdir $(b))=$(b))

# --- update-test: автообновление ПРОТИВ ЛОКАЛЬНОГО РЕПОЗИТОРИЯ (docs §16) ---
# Герметичный приёмочный тест всего цикла. Устройство:
#   · пакет обновления собирается из СВЕЖЕГО дерева (update-bundle);
#   · тестовый образ намеренно ОТСТАЁТ от пакета в ровно четырёх файлах:
#     etc/version (15 против текущего релиза), etc/motd, hello.txt и
#     boot/kernel.bin (образ ядра, Этап 25 — его применение проверяется
#     klog-грepами ниже) — см. tests/update/; остальные файлы побайтово
#     те же, и это
#     проверяется НЕГАТИВНЫМИ grep'ами по логу стаба: несовпадающие
#     файлы НЕ должны качаться;
#   · после честного обновления сценарий ЛОМАЕТ диск (rm /hello.txt) и
#     требует самопочинки: версии совпадают, но хэши расходятся —
#     sysupdate обязан увидеть расхождение и доделать файл (§18.5);
#   · в образ дополнительно ставится легаси-файл bin/67 (заглушка из
#     tests/update/, §19.2): пакет УДАЛИТ его через REMOVE, и это
#     проверяется по-настоящему — файл есть до обновления и исчезает
#     после. bin/vim наоборот — старая заглушка v26 заменяется новым
#     полноэкранным редактором v37 (docs §28), а не удаляется;
#     самопочинка удаления проверяется так же, как у файлов: после
#     удаления bin/67 создаётся заново (touch), и любой следующий запуск
#     sysupdate обязан его доделать;
#   · "auto yes" в тестовом /etc/update.conf включает загрузочный путь
#     (rc → sysupdate --boot): обновление происходит ПЕРЕД шеллом —
#     то есть ровно так, как это будет у настоящего пользователя;
#   · стаб tools/update_stub.py отдаёт пакет на порту 9090, QEMU
#     пробрасывает его guestfwd'ом; URL с IP, а не с именем — без DNS
#     и без интернета: тест работает офлайн и воспроизводим.
# Проверяются ОБА лога: гость (что увидел пользователь и что записалось
# на диск) и стаб (что реально запрашивалось — включая отрицательные
# проверки «не запрашивалось»).
# ВАЖНО: --wait 40, а не 5. До шелла rc успевает применить ядро:
# kupdate пишет 226 секторов PIO и на это уходит ~15 с, поэтому первая
# подсказка появляется около 28-й секунды. Если начать печатать раньше,
# команды улягутся в буфер клавиатуры, переполнят его — и часть строк
# пропадёт (поймано на прогоне: `sysupdate` + `cat` склеились в `scat`).
UPDATE_IMG := $(BUILD)/update-test.img

update-test: update-bundle
	@echo "== update test (автообновление против локального репозитория) =="
	@rm -f $(UPDATE_IMG) $(BUILD)/update-stub.log $(BUILD)/update-test.log \
	       $(BUILD)/update-sfs.img
	@$(PYTHON) tools/mkfs.py --root $(ROOTFS) --size-mb 8 \
	    --out $(BUILD)/update-sfs.img \
	    $(foreach b,$(USER_BINS),--install bin/$(notdir $(b))=$(b)) \
	    $(foreach t,$(CC_TEST_FILES),--install cc-tests/$(notdir $(t))=$(t)) \
	    --suid bin/su --suid bin/rudo \
	    --install etc/update.conf=tests/update/update.conf \
	    --install etc/version=tests/update/version-old.txt \
	    --install etc/motd=tests/update/motd-old.txt \
	    --install hello.txt=tests/update/hello-old.txt \
	    --install bin/67=tests/update/legacy-67.txt  \
	    --install bin/vim=tests/update/legacy-vim.txt
	@$(PYTHON) tools/mkimage.py --boot $(BUILD)/boot.bin \
	    --stage2 $(BUILD)/stage2.bin --kernel $(BUILD)/kernel.bin \
	    --sfs $(BUILD)/update-sfs.img --entry 0x100000 --out $(UPDATE_IMG)
	@$(PYTHON) tools/update_stub.py --root $(UPDATE_DIR) \
	    --log $(BUILD)/update-stub.log --timeout 180 \
	    >/dev/null 2>&1 & STUB=$$!; \
	  sleep 1; \
	  $(PYTHON) tools/type.py --wait 40 --pause 2 --final 8 \
	    'root'                                                     \
	    '{ret}'                                                    \
	    'cat /etc/motd'                                            \
	    'cat /hello.txt'                                           \
	    'cat /etc/version'                                         \
	    'sysupdate --check'                                        \
	    'sysupdate'                                                \
	    'vim --version'                                            \
	    'rm /hello.txt'                                            \
	    'sysupdate --check'                                        \
	    'sysupdate'                                                \
	    'cat /hello.txt'                                           \
	    'sysupdate'                                                \
	    'touch /bin/67'                                            \
	    'sysupdate'                                                \
	    'curl -s -S -m 2 http://10.0.2.2:9090/slow'               \
	    'exit'                                                     \
	    2>/dev/null | \
	  timeout 120 $(QEMU) -m $(QEMU_MEM) \
	    -drive format=raw,file=$(UPDATE_IMG),if=ide \
	    -netdev user,id=net0,guestfwd=tcp:10.0.2.2:9090-tcp:127.0.0.1:9090 \
	    -device rtl8139,netdev=net0 \
	    -display none -serial file:$(BUILD)/update-test.log -monitor stdio \
	    > $(BUILD)/qemu-update-mon.log 2>&1 || true; \
	  kill $$STUB 2>/dev/null || true; wait $$STUB 2>/dev/null || true
	@tr -d '\r' < $(BUILD)/update-test.log > $(BUILD)/update-test.txt && \
	 grep -qF "sysupdate: версия 15 → 41, файлов различается: 5" $(BUILD)/update-test.txt && \
	 grep -qF "sysupdate: подлежат удалению (REMOVE): 1"        $(BUILD)/update-test.txt && \
	 test "$$(grep -cF '  -bin/67'  $(BUILD)/update-test.txt)" = 2 && \
	 ! grep -qF '  -bin/vim' $(BUILD)/update-test.txt && \
	 grep -qF "sysupdate: обновлено файлов: 5, версия: 41"        $(BUILD)/update-test.txt && \
	 grep -qF "vim 1.0 (RedCatOS stage 37; Vim-compatible, SIMPLIFIED)" $(BUILD)/update-test.txt && \
	 grep -qF "sysupdate: применяю образ ядра к загрузочной области" $(BUILD)/update-test.txt && \
	 grep -qF "kupdate: тело записано, сверка прочитанного — сходится" $(BUILD)/update-test.txt && \
	 grep -qF "sysupdate: ядро применено"                       $(BUILD)/update-test.txt && \
	 test "$$(grep -cF 'sysupdate: удалён файл: bin/67'  $(BUILD)/update-test.txt)" = 2 && \
	 ! grep -qF 'sysupdate: удалён файл: bin/vim' $(BUILD)/update-test.txt && \
	 test "$$(grep -cF 'sysupdate: удалено файлов: 1 (REMOVE)' $(BUILD)/update-test.txt)" = 2 && \
	 grep -qF "type 'help' in the shell for builtins"            $(BUILD)/update-test.txt && \
	 test "$$(grep -cF 'это версия ДО обновления' $(BUILD)/update-test.txt)" = 1 && \
	 grep -qx "41"                                               $(BUILD)/update-test.txt && \
	 test "$$(grep -cF "sysupdate: версия 41 актуальна" $(BUILD)/update-test.txt)" = 3 && \
	 grep -qF "sysupdate: сверяю локальные файлы с манифестом"   $(BUILD)/update-test.txt && \
	 grep -qF "sysupdate: внимание: версия 41 совпадает, но файлов различается: 1" $(BUILD)/update-test.txt && \
	 grep -qF "  hello.txt"                                      $(BUILD)/update-test.txt && \
	 grep -qF "sysupdate: скачивание 1/1: hello.txt"             $(BUILD)/update-test.txt && \
	 grep -qF "sysupdate: обновлено файлов: 1, версия: 41"       $(BUILD)/update-test.txt && \
	 grep -qF "sysupdate: внимание: версия 41 совпадает, но подлежит удалению файлов: 1" $(BUILD)/update-test.txt && \
	 grep -qF "sysupdate: удалено файлов: 1 (REMOVE)"            $(BUILD)/update-test.txt && \
	 test "$$(grep -cF 'kupdate: заголовок LBA 17 записан' $(BUILD)/update-test.txt)" = 1 && \
	 grep -qF "curl: (28) Operation timed out after 2 seconds (--max-time)" $(BUILD)/update-test.txt && \
	 grep -qF "rc: system ready"                                 $(BUILD)/update-test.txt && \
	 test "$$(grep -cF 'HTTP GET /VERSION'  $(BUILD)/update-stub.log)" = 7 && \
	 test "$$(grep -cF 'HTTP GET /MANIFEST' $(BUILD)/update-stub.log)" = 7 && \
	 test "$$(grep -cF 'HTTP GET /REMOVE'    $(BUILD)/update-stub.log)" = 7 && \
	 test "$$(grep -cF 'HTTP GET /files/hello.txt' $(BUILD)/update-stub.log)" = 2 && \
	 test "$$(grep -cF 'HTTP GET /files/boot/kernel.bin' $(BUILD)/update-stub.log)" = 1 && \
	 grep -qF "HTTP GET /files/etc/version" $(BUILD)/update-stub.log && \
	 grep -qF "HTTP GET /files/etc/motd"    $(BUILD)/update-stub.log && \
	 grep -qF "HTTP GET /files/hello.txt"   $(BUILD)/update-stub.log && \
	 grep -qF "HTTP GET /files/bin/vim"     $(BUILD)/update-stub.log && \
	 ! grep -qF "files/bin/67"              $(BUILD)/update-stub.log && \
	 ! grep -qF "files/etc/passwd"          $(BUILD)/update-stub.log && \
	 ! grep -qF "files/etc/update.conf"     $(BUILD)/update-stub.log && \
	 echo "UPDATE TEST: PASS" || \
	 (echo "UPDATE TEST: FAIL — build/update-test.log:"; tail -50 $(BUILD)/update-test.log; \
	  echo "--- build/update-stub.log:"; cat $(BUILD)/update-stub.log; exit 1)

# --- update-net-test: приёмка против НАСТОЯЩЕГО репозитория (docs §16) ------
# Как https-net-test — единственный уровень, которому НУЖЕН интернет (и его
# нет в make test): гость на копии диска сверяет себя с ВЕЧНЫМ
# репозиторием на GitHub через DNS + TLS с проверкой сертификата до корня.
# Приёмка задачи «ОС должна уметь обновляться по-настоящему», поэтому
# запускается ПОСЛЕ запуша пакета: с v21 критерий жёстче прежнего —
# не только та же версия, но и «актуальна, файлы совпадают», то есть
# sha256 всех 47 файлов сошлись, и ни байта не качается. С v26 то же
# «актуальна» значит ещё и «REMOVE пуст» — на свежем диске легаси-файлов
# (bin/67) нет, а bin/vim теперь ставится пакетом v37. Ловушка
# календарная: raw.githubusercontent.com держит кэш 300 с (max-age),
# и прогон в первые минуты после пуша может поймать старый VERSION или
# MANIFEST — это не баг системы, а гонка с CDN; повтор спустя пару
# минут — нормальная практика.
update-net-test: $(QEMU_DISK)
	@echo "== update net test (сверка версии с настоящим GitHub-репозиторием) =="
	@rm -f $(BUILD)/update-net-test.img $(BUILD)/update-net-test.log
	@cp -f $(QEMU_DISK) $(BUILD)/update-net-test.img
	@$(PYTHON) tools/type.py --wait 5 --pause 3 --final 15 \
	    'root'                                                      \
	    '{ret}'                                                     \
	    'sysupdate --check'                                         \
	    '{wait 20}'                                                 \
	    'curl -v -m 30 -o /v.txt https://raw.githubusercontent.com/Alexvoda12/RedCatOS/main/VERSION' \
	    '{wait 30}'                                                 \
	    'cat /v.txt'                                                \
	    'exit'                                                      \
	    2>/dev/null | \
	  timeout 150 $(QEMU) -m $(QEMU_MEM) \
	    -drive format=raw,file=$(BUILD)/update-net-test.img,if=ide \
	    $(QEMU_NET) \
	    -display none -serial file:$(BUILD)/update-net-test.log -monitor stdio \
	    > $(BUILD)/qemu-update-net-mon.log 2>&1 || true
	@tr -d '\r' < $(BUILD)/update-net-test.log > $(BUILD)/update-net-test.txt && \
	 grep -qF "sysupdate: версия"                       $(BUILD)/update-net-test.txt && \
	 grep -qF "актуальна"                               $(BUILD)/update-net-test.txt && \
	 ! grep -qF "нет связи"                             $(BUILD)/update-net-test.txt && \
	 grep -qF "* SSL certificate verify ok"             $(BUILD)/update-net-test.txt && \
	 grep -qx "41"                                      $(BUILD)/update-net-test.txt && \
	 echo "UPDATE NET TEST: PASS" || \
	 (echo "UPDATE NET TEST: FAIL — build/update-net-test.log:"; \
	  cat $(BUILD)/update-net-test.log; exit 1)

# --- очистка ----------------------------------------------------------------
clean:
	rm -rf $(BUILD) $(QEMU_DISK)
# --- зависимости от заголовков ----------------------------------------------
# Каждая компиляция с -MMD кладёт рядом с .o файл .d: список заголовков,
# которые этот .c реально включил. Подключаем их здесь, в самом конце:
# make при разборе увидит, что «vfs.o зависит от vfs.h, procfs.h, ...» —
# и пересоберёт объект после правки заголовка.
#
# ЗАЧЕМ это проекту всерьёз (и что случилось без этого на Этапе 11):
# в struct vfs_inode были добавлены поля, но .o от pipe.c и elf.c make не
# пересобрал — правила вида "%.o: %.c" про заголовки ничего не знают.
# В итоге в одно ядро попали объекты, считавшие struct vfs_file РАЗНОЙ
# разрядности: одни писали refs по смещению 84, другие читали по 92.
# Проявилось это как редкая паника «kfree: double free» на пайпе — то есть
# сбой выглядел как баг планировщика, а был багом сборки. `make clean`
# лечил случайно, правка — единственное честное лекарство.
#
# -MP добавляет фиктивные цели для заголовков, чтобы их удаление не роняло
# make с «no rule to make target». wildcard молча вернёт пусто на первом
# прогоне — .d появятся по ходу сборки и подхватятся со следующего вызова.
-include $(wildcard $(KOBJ_DIR)/*.d $(LIBC_OBJDIR)/*.d $(USER_OBJDIR)/*.d)
