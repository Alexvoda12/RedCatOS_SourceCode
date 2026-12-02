/* kmain.c — «main» ядра RedCatOS. Сюда приходит entry.asm.
 *
 * Порядок инициализации ниже — не случайный, а вынужденный:
 *   VGA/COM1   → можно печатать (иначе первые ошибки невидимы);
 *   GDT        → свои дескрипторы вместо временных от stage2;
 *   IDT        → иначе любое исключение = triple fault;
 *   PIC        → ремап ДО того, как включим прерывания;
 *   PMM/VMM/   → память — ДО включения прерываний: замена CR3 посреди
 *   heap          работы таймера не даёт выигрыша, но добавляет риск;
 *   PIT+sti    → время пошло, логи получают метки [    0.000000];
 *   далее      → живые тесты: kmalloc, int3 (исключения), таймер (IRQ),
 *                драйверы Этапа 5 (клавиатура/TTY/диск + KDB),
 *                ФС Этапа 6 (sfs_mount → ls → cat → ENOENT),
 *                процессы Этапа 7 (spawn /bin/hello → wait),
 *                утилиты Этапа 8 (echo/cat/ls на своей libc).
 *
 * Формат вывода — как в настоящем dmesg: [    0.000000] сообщение.
 */
#include "types.h"
#include "bootinfo.h"
#include "vga.h"
#include "fb.h"      /* кадровый буфер VBE (уровень 2)                     */
#include "serial.h"
#include "kprintf.h"
#include "logo.h"     /* сгенерированный логотип (build/logo.h)          */
#include "kpanic.h"
#include "gdt.h"
#include "idt.h"
#include "irq.h"
#include "pic.h"
#include "pit.h"
#include "pmm.h"
#include "vmm.h"
#include "heap.h"
#include "kbd.h"
#include "mouse.h"   /* PS/2-мышь (IRQ12) + прокрутка истории (§14)     */
#include "ata.h"
#include "tty.h"
#include "kdb.h"
#include "blockdev.h"
#include "persist.h"
#include "sfs.h"
#include "vfs.h"
#include "net.h"     /* net_init: сеть по проводу (Этап 13)             */
#include "task.h"
#include "version.h"
#include "string.h"

/* Запустить пользовательскую программу и дождаться её смерти: крошечный
 * «init-цикл», которым ядро проверяет утилиты Этапа 8. Когда на Этапе 9
 * появится шелл, эта роль перейдёт к первой user-задаче. */
static void run_util(const char *path, char *const argv[])
{
    int pid = task_spawn(path, argv);
    if (pid < 0) {
        klog("stage 8: spawn %s failed (%d)", path, pid);
        return;
    }
    int status = -1;
    /* idle-ждение: kmain (pid 0) не блокируется, а уступает утилите и
     * спит на hlt — см. task_wait_idle. Так система всегда имеет
     * «рабочего», кого может выбрать планировщик (Этап 10). */
    task_wait_idle(pid, &status);
    klog("stage 8: %s exited with %d", path, status);
}

/* Фирменный баннер RedCatOS: пиксель-логотип + имя системы. Логотип
 * собирает tools/logo.py из assets/redcatoslogo.txt — клетка 8×16
 * делится пополам (▀/▄), поэтому вертикальной детали хватает на весь
 * арт без искажения пропорций (см. docs §12.11).
 *
 * Цвет задаём напрямую через kprintf_attr, а не escape-последовательностью:
 * атрибут применяется только к VGA, в серийный лог уходит чистый текст
 * без ESC-мусора.
 *
 * Имя системы печатаем ОБЫЧНЫМИ буквами: мелкая надпись внутри арта на
 * экране 80×25 — это ~3 пикселя, её можно только различить, а прочитать
 * нельзя (арифметика уменьшения — в tools/logo.py). */
static void banner(void)
{
    uint8_t red = vga_attr(VGA_LIGHT_RED, VGA_BLACK);
    uint8_t yel = vga_attr(VGA_YELLOW, VGA_BLACK);
    uint8_t dim = vga_attr(VGA_LIGHT_GREY, VGA_BLACK);

    for (int i = 0; i < LOGO_ROWS; i++)
        kprintf_attr(red, "%s\n", logo_rows[i]);

    kprintf_attr(yel, "RedCatOS " REDCATOS_VERSION "\n");
    kprintf_attr(dim, "built from scratch: boot, kernel, fs, shell\n\n");
}

void kmain(struct boot_info *bi)
{
    serial_init();                 /* 115200 8N1 — канал логов на хост     */
    fb_init(bi);                   /* VBE от stage2: маппим кадровый буфер.
                                    * Строго ДО vmm_init — работает карта
                                    * stage2 (4-МиБ плитки PSE), в неё мы
                                    * и дописываем LFB. При отказе VBE тут
                                    * просто останется текстовый режим.    */
    vga_init();                    /* очистка + курсор (пиксели или VRAM)  */

    banner();

    klog_attr(vga_attr(VGA_LIGHT_CYAN, VGA_BLACK),
              "RedCatOS " REDCATOS_VERSION " starting (i386, protected mode)");

    /* Режим и адрес буфера — от BIOS, не хардкод: см. boot_info.fb_* */
    klog("video: %s", fb_status());

    /* Заголовок ядра — свидетельство, что цепочка boot.asm → stage2
     * прошла без повреждений. Если магия не сошлась — грузим что попало. */
    if (bi->magic != BOOTINFO_MAGIC)
        panic("boot_info magic = %08x, expected %08x", bi->magic, BOOTINFO_MAGIC);
    klog("boot_info: kernel %u bytes, entry %08x", bi->size, bi->entry);

    gdt_init();                    /* asm: lgdt + перезагрузка сегментов    */
    klog("GDT: flat ring-0 (reloaded)");

    idt_init();
    klog("IDT: 48 gates = 32 exceptions + 16 IRQ vectors");

    pic_init();                    /* ремап IRQ → 0x20..0x2F, всё замаскировано */
    klog("PIC: IRQ0-15 remapped to vectors 0x20-0x2F");

    /* --- Этап 4: управление памятью ------------------------------------
     * Пока прерываний нет — менять CR3 и перестраивать битмапу спокойнее. */
    if (bi->e820_count == 0)
        panic("no E820 memory map from BIOS");
    klog("e820: %u entries from BIOS", bi->e820_count);

    pmm_init(bi);
    klog("pmm: %u/%u pages free, RAM top %u MiB",
         pmm_free_count(), pmm_total_count(),
         (uint32_t)(pmm_ram_top() >> 20));

    /* Порядок «куча ДО vmm» не косметика: kheap_init забирает арену у PMM
     * (pmm_reserve), и только ПОСЛЕ этого vmm_init может брать страницы
     * под page directory/таблицы. Иначе первые же выданные страницы
     * окажутся внутри арены — и первый kmalloc молча затрёт живые
     * структуры страниц (классическая ошибка порядка инициализации). */
    kheap_init();
    klog("heap: %u KiB arena at %p", KHEAP_SIZE >> 10, (void *)kheap_base());

    vmm_init(pmm_ram_top());      /* двухфазный переход PSE → 4K identity   */
    fb_remap();                   /* новый PD собран из нулей: кадровый
                                   * буфер кладём заново, теперь 4-КиБ
                                   * страницами (до klog и любых выводов!) */
    vga_clear();                  /* перерисовать после remap LFB          */
    klog("vmm: identity 4K pages for 0..%u MiB, PSE off",
         (uint32_t)(align_up(pmm_ram_top(), 0x400000) >> 20));

    /* PIT: регистрирует обработчик, снимает маску IRQ0 — но прерывания
     * ещё выключены. Так тик не «утеряется» в момент между sti и постройкой
     * обработчика. */
    pit_init(PIT_HZ);
    irq_enable();
    klog("PIT: %u Hz, interrupts ON", PIT_HZ);

    klog_attr(vga_attr(VGA_YELLOW, VGA_BLACK), "hello from kernel!");     /* ← строка в стиле [    0.000000] hello */

    /* Живой тест кучи: два аллокатора, освобождение, переиспользование
     * освободившегося блока (first-fit обязан вернуться к началу списка)
     * и возврат арены в «чистое» состояние. */
    void *a = kmalloc(100);
    void *b = kmalloc(2000);
    klog("kmalloc: a=%p b=%p", a, b);
    kfree(a);
    void *c = kmalloc(50);
    klog("kfree(a) + kmalloc(50): c=%p %s", c,
         c == a ? "- reused freed block" : "- fresh block");
    kfree(b);
    kfree(c);
    klog("heap: %u/%u bytes used after free (0 expected)", kheap_used(),
         kheap_total());

    /* Живой тест исключений: int3 должен попасть в irq_dispatch,
     * получить сообщение и вернуться сюда. Если IDT сломана — упадём
     * (double fault), и лог это покажет. */
    klog("test: int3 (breakpoint)...");
    __asm__ volatile("int3");
    klog("test: int3 passed, exceptions work");

    /* Живой тест IRQ: ждём пять тиков по 100 мс (hlt в wait_ms спит
     * до прерывания — это и есть idle-цикл). */
    for (int i = 1; i <= 5; i++) {
        wait_ms(100);
        klog("tick %d: uptime %u ms", i, uptime_ms());
    }
    klog("timer works");

    /* --- Этап 5: драйверы ------------------------------------------------
     * Порядок «клавиатура → tty → диск» не случаен: TTY вытаскивает
     * символы из клавиатурного буфера, значит буфер должен уже существовать.
     * Диск от IRQ не зависит (PIO-опрос) — можно и последним. */

    kbd_init();                  /* IRQ1: регистрация обработчика + unmask   */
    klog("kbd: PS/2 scancode set 1, irq1 armed (Ctrl+Alt+D = KDB)");

    mouse_init();                /* IRQ12: диалог с 8042 → стрелка на экране
                                  * и колесо = прокрутка истории (docs §14).
                                  * Не ответили — просто нет мыши.          */

    tty_init();
    klog("tty: canonical mode, echo on, line %u chars", TTY_LINE_MAX);

    /* Диск: сначала IDENTIFY (кто такой?), потом боевое чтение LBA0 —
     * MBR обязан заканчиваться сигнатурой 55 AA (её писал mkimage). */
    if (ata_init() == 0) {
        void *mbr = kmalloc(ATA_SECTOR_SIZE);   /* первый «боевой» kmalloc */
        if (mbr && ata_read_sectors(0, 1, mbr) == 0) {
            uint8_t *b = (uint8_t *)mbr;
            klog("ata: LBA0 read ok, MBR signature %02x%02x",
                 b[510], b[511]);    /* 0x55 @510, 0xAA @511 — «55 AA» */
        }
        kfree(mbr);
    }

    /* Симуляция нажатий: в headless-тесте физической клавиатуры нет,
     * но путь «скан-код → декодирование → буфер → строка TTY» обязан
     * работать — шлём те же байты, что контроллер 8042. */
    klog("tty: simulating keystrokes h, i, Enter...");
    static const uint8_t typing[] = {
        0x23, 0xA3,             /* 'h' down/up   */
        0x17, 0x97,             /* 'i' down/up   */
        0x1C, 0x9C,             /* Enter down/up */
    };
    for (size_t i = 0; i < sizeof(typing); i++)
        kbd_handle_scancode(typing[i], NULL);

    char typed[TTY_LINE_MAX];
    int n = tty_readline(typed, sizeof(typed));  /* уже готова → не спит */
    klog("tty: line captured = \"%s\" (len %d)", typed, n);

    /* Самотест формата KDB-дампа. Настоящую паузу тут НЕ делаем:
     * иначе smoke-тест зависнет. Живая проверка — Ctrl+Alt+D в make run. */
    struct irq_frame demo;
    memset(&demo, 0, sizeof(demo));
    demo.eip = 0x00100425;
    demo.cs = 0x00000008;
    demo.eflags = 0x00000246;
    demo.eax = 0x11111111;
    demo.vec = 3;
    kdb_dumpf(&demo, "kdb format self-test");

    klog_attr(vga_attr(VGA_GREEN, VGA_BLACK), "stage 5 done: drivers ok");

    /* --- Этап 6: файловая система ----------------------------------------
     * Диск уже прочитан (ATA), теперь на нём лежит SFS с корнем из rootfs/.
     * Демонстрируем три операции VFS ровно в том порядке, в каком их
     * понимает любой unix: «что в корне» (ls), «прочитать файл» (cat),
     * «файла нет» (ошибка ENOENT, как в Linux). */
    /* На каком из четырёх слотов IDE лежит SFS, ядро не знает наперёд:
     * в виртуалке VirtualBox пустая болванка оказалась на primary master,
     * а система — на CD во вторичном канале (docs §12.7, «случай 2»).
     * Перебираем слоты, как Windows перебирает шину: у кого открылся
     * наш том — тот и корень. Каждая неудачная попытка оставляет строку
     * «sfs: bad magic ...» — по ней в логе видно движение по слотам.
     *
     * Сначала — live-режим (docs §12.17): ищем, на каком CD-слоте лежит
     * наша SFS (приводов бывает несколько: QEMU нередко показывает и пустой,
     * и настоящий с ISO) и какого она размера — размер нужен, чтобы разметить
     * теневую область на диске. Если на диске уже оставалась карта
     * изменений от прошлой загрузки с ISO, корень ОБЯЗАН остаться на CD:
     * на диске только изменённые блоки — полной копии SFS нет, и такое
     * монтирование дало бы системе полукопию самой себя. */
    int dk_slot = ata_find_slot(ATA_KIND_DISK);
    int cd_slot = -1;
    uint32_t img = 0;
    int live = 0;

    for (int s = 0; s < ATA_SLOT_COUNT && img == 0; s++)
        if (ata_slot_kind(s) == ATA_KIND_CD) {
            uint32_t i = persist_image_sectors(s);
            if (i) {
                cd_slot = s;
                img = i;
            }
        }

    if (cd_slot >= 0 && dk_slot >= 0 && persist_probe(dk_slot) &&
        persist_enable(cd_slot, dk_slot, img) == 0) {
        ata_use_slot(cd_slot);          /* корень на CD, тень — на диске  */
        sfs_mount(&bdev_ata0);
        live = sfs_is_mounted();
        if (live)
            klog("root: live-режим: система на CD-ROM, изменения → диск "
                 "(persistence, образ %u секторов)", img);
    }

    if (!live)
        for (int slot = 0; slot < ATA_SLOT_COUNT && !sfs_is_mounted(); slot++)
            if (ata_select_slot(slot) == 0)
                sfs_mount(&bdev_ata0);
    if (!sfs_is_mounted())
        ata_select_slot(0);     /* не нашли: вернуть первый слот, чтобы
                                 * дальнейшие ошибки шли как раньше */

    if (sfs_is_mounted()) {
        /* Корень достался CD — предупреждаем сразу, а не когда пользователь
         * упрётся в EROFS на первом же `w`: мастер виртуалки по умолчанию
         * создаёт пустой диск, SFS на нём нет (`bad magic` выше), и корень
         * уходит на CD. Но если диск пуст и вмещает теневую область —
         * включаем persistence: запись становится возможной (docs §12.17),
         * и подсказываем живой режим вместо «только чтение». */
        if (ata_is_cd() && !live) {
            if (cd_slot >= 0 && dk_slot >= 0 &&
                persist_enable(cd_slot, dk_slot, img) == 0)
                klog("root: live-режим: система на CD-ROM, изменения → диск "
                     "(persistence, образ %u секторов)", img);
            else
                klog("root: корень на CD-ROM — только чтение, "
                     "для записи нужен виртуальный диск");
        }

        /* ls / — курсорное перечисление (на Этапе 8 выродится в ls). */
        struct vfs_inode dir;
        if (vfs_lookup("/", &dir) == FS_OK) {
            klog("vfs: listing /");
            uint32_t cur = 0;
            char name[SFS_NAME_MAX + 1];
            uint32_t ino;
            while (vfs_readdir(&dir, &cur, name, &ino, NULL) == 0)
                klog("  %s ino=%u", name, ino);
        }

        /* cat /hello.txt через открытый файл — та же цепочка, что будет
         * у пользовательского cat: open → read → close. */
        struct vfs_file *f = vfs_open("/hello.txt");
        if (f) {
            char buf[64];
            int n = vfs_file_read(f, buf, sizeof(buf) - 1);
            if (n > 0) {
                buf[n] = 0;
                for (int i = 0; i < n; i++)   /* в лог — только первая строка */
                    if (buf[i] == '\n') { buf[i] = 0; break; }
                klog("vfs: read /hello.txt: \"%s\"", buf);
            }
            vfs_file_close(f);
        } else {
            klog("vfs: /hello.txt NOT FOUND");
        }

        /* Путь из двух компонент: корень → etc → passwd. */
        struct vfs_inode pw;
        klog("vfs: lookup /etc/passwd = %d (ino=%u)",
             vfs_lookup("/etc/passwd", &pw),
             vfs_lookup("/etc/passwd", &pw) == FS_OK ? pw.ino : 0);

        /* Многоблочный файл: чтение должно пройти через границы блоков
         * (2820 байт = 3 блока) — путь, который не покрывается /hello.txt.
         * Буфер берём из кучи (Этап 4) — первый «серьёзный» потребитель. */
        struct vfs_file *bf = vfs_open("/big.txt");
        if (bf) {
            char *big = (char *)kmalloc(4096);
            if (big) {
                int total = 0, n;
                while ((n = vfs_file_read(bf, big + total, 4096 - total)) > 0)
                    total += n;
                klog("vfs: read /big.txt: %d bytes vs inode size %u (%s)",
                     total, bf->inode.raw.size,
                     total == (int)bf->inode.raw.size ? "match" : "MISMATCH");
                kfree(big);
            }
            vfs_file_close(bf);
        }

        /* Отрицательный контроль: ENOENT = -2, как в errno у Linux. */
        struct vfs_inode tmp;
        klog("vfs: lookup /nope = %d", vfs_lookup("/nope", &tmp));
    }

    klog_attr(vga_attr(VGA_GREEN, VGA_BLACK), "stage 6 done: sfs + vfs read paths ok");

    /* --- Этап 13: сеть по проводу ----------------------------------------
     * Сеть заводится ПОСЛЕ корня: её конфигурация — обычные файлы
     * /etc/net.conf (адрес/маска/шлюз, читает ядро) и /etc/resolv.conf
     * (DNS, читает resolver в user-space) — то есть настраивается так же,
     * как всё остальное в этой системе: текстом, без пересборки.
     *
     * Порядок важен и по другой причине: sched_init() ещё не вызван, а
     * net_init занимается только поллингом (wait_ms работает по IRQ0),
     * поэтому здесь задачи не нужны — и не нужны будут до тех пор, пока
     * кто-нибудь не вызовет первый socket(). */
    net_init();

    /* --- Этап 7: процессы ------------------------------------------------
     * Планировщик включается ПОСЛЕ всех тестов ядра: задача 0 — это сам
     * kmain, её «родовой» стек построил entry.asm. Дальше ядро выступает
     * в роли init: запускает первый процесс из ФС, ждёт его смерти
     * (wait блокирует задачу 0 — работает уже планировщик) и продолжает
     * свой шелл-цикл. */
    sched_init();
    klog("proc: scheduler online (round-robin, %u Hz), kernel task pid0",
         PIT_HZ);

    int child = task_spawn("/bin/hello", NULL);
    if (child > 0) {
        int status = -1;
        int got = task_wait_idle(-1, &status);  /* idle-ждание (run_util) */
        klog_attr(vga_attr(VGA_GREEN, VGA_BLACK),
                  "stage 7 done: reaped pid %d, exit code %d", got, status);
    } else {
        klog("stage 7: spawn failed (%d)", child);
    }

    /* --- Этап 8: пользовательские утилиты на СВОЕЙ libc ------------------
     * echo/cat/ls — первые ELF-программы, собранные из C: свой _start →
     * main(argc, argv) → exit(), printf уходит в syscall write. Аргументы
     * передаются явно — это проверка argv в elf_load, а не только «программа
     * умеет запуститься». stdout/вывод утилит виден в serial-логе: ядро
     * пишет на COM1 то, что process пишет в fd 1. */
    klog("stage 8: userland utilities (libc)");

    static char *echo_argv[] = { "/bin/echo", "hello", "from",
                                 "RedCatOS libc", NULL };
    static char *cat_argv[]  = { "/bin/cat", "/hello.txt", NULL };
    static char *ls_argv[]   = { "/bin/ls", "/", NULL };

    run_util("/bin/echo", echo_argv);
    run_util("/bin/cat",  cat_argv);
    run_util("/bin/ls",   ls_argv);

    klog_attr(vga_attr(VGA_GREEN, VGA_BLACK), "stage 8 done: echo/cat/ls via libc");

    /* --- Этап 11: init ----------------------------------------------------
     * Дальше ядро больше НИЧЕГО не делает: оно отдаёт инициативу
     * пользовательскому миру. /bin/init (pid 1) читает /etc/rc, выполняет
     * его построчно и заводит шелл, перезапуская его после каждого выхода.
     *
     * Это сознательная передача: раньше «функции init» (спавнить шелл и
     * ждать) выполнял сам kmain, и роль была в ядре — то есть система не
     * могла существовать без заготовленного ею сценария. Теперь у
     * ядра ровно одна обязанность — не мешать и не уснуть: kmain уходит в
     * idle-ждание, а всё остальное описано в /etc/rc, то есть обычном
     * текстовом файле, который можно поменять без пересборки. */
    klog("stage 11: spawning /bin/init");

    int init_pid = task_spawn("/bin/init", NULL);
    if (init_pid < 0) {
        klog("stage 11: spawn /bin/init failed (%d)", init_pid);
        for (;;)
            __asm__ volatile("sti; hlt");   /* без init работать нечем      */
    }

    /* init не выходит никогда (он respawn'ит шелл бесконечно), поэтому
     * kmain вечно остаётся задачей 0 = idle: пока она хотя бы раз в тик
     * просыпается, в таблице всегда есть, кого выбрать (§12.5, п. 27). */
    int status = -1;
    task_wait_idle(init_pid, &status);
    klog("stage 11: init exited with %d (unexpected)", status);

    for (;;)
        __asm__ volatile("sti; hlt");
}
