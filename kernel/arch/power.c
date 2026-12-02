/* power.c — выключение и перезагрузка машины (Этап 11;
 * дополнено в 12.14: база ACPI берётся из PCI, SLP_TYP=5;
 * дополнено после Этапа 24: адрес PM1a_CNT спрашиваем у ACPI-таблиц
 * самой прошивки — цепочка RSDP → RSDT/XSDT → FADT).
 *
 * Полная «ACPI-подсистема» для одной команды выключения — это около
 * четырёх таблиц, интерпретатора AML и драйвера корневого каталога.
 * Ничего из этого не нужно, чтобы выключить машину. Но нужен хотя бы
 * ОДИН правильный адрес: сколько бы портов ни перебирали, каждый живёт
 * в конкретном месте, а место это объявляет прошивка.
 *
 * Откуда берётся адрес PM1a_CNT (и в каком порядке пробует power_off()):
 *
 *   1. ACPI FADT   честный источник истины. RSDP ищется в двух местах,
 *          отведённых под него спецификацией (EBDA и 0xE0000..0xFFFFF),
 *          дальше RSDT либо XSDT → таблица «FACP» → поле PM1a_CNT_BLK.
 *          Так делают все ОС мира, и здесь это не теория, а жалоба:
 *          в QEMU PMBASE = 0x600 (PM1a_CNT = 0x604), в VirtualBox —
 *          0x4000 (PM1a_CNT = 0x4004, см. PM_PORT_BASE в DevACPI.cpp),
 *          у настоящего ICH — своя база, и вообще не у PIIX-функции.
 *          Один хак по одной схеме всех не покроет, а FADT врёт
 *          ровно в одном месте — в своём.
 *   2. PCI 00:01.3 запасной путь: если таблиц нет (старые эмуляторы),
 *          но PIIX-схема есть — PMBASE в конфигурации функции 00:01.3
 *          по смещению 0x40. VirtualBox эту функцию вообще не отдаёт,
 *          поэтому здесь он и «падал».
 *   3. 0x604       последняя константа классического PIIX. Пишем в неё,
 *          только когда не найдено ничего: на QEMU это то же самое,
 *          что и путь 1.
 *
 *   PM1a_CNT      регистр управления питанием. В нём важны два поля:
 *            10..12  SLP_TYP — что сделать (5 = S5 = «выключить»);
 *            13      SLP_EN  — «применить».
 *          QEMU трактует SLP_TYP=0 как «мягкое выключение» и выключает
 *          машину сразу, а строгие реализации (настоящие ПК, VirtualBox)
 *          требуют S5 = 5 и нулевой тип молча игнорируют. Поэтому пишем
 *          ОБА: короткое значение первым (на QEMU оно выключает машину
 *          сразу), честный S5 вторым — для тех, кому первого не хватило.
 *
 *   0xB004 Bochs/Connectux shutdown — последний порт для старых
 *          эмуляторов: если 0x604 сработал, сюда управление уже не дойдёт.
 *
 *   0xCF9  управление сбросом PCI: бит 1 (SYS_RST) + бит 2 (RST#)
 *          вместе дают аппаратный сброс шины.
 *
 *   8042   контроллер клавиатуры, команда 0xFE («pulse output line 0»)
 *          дёргает линию сброса CPU напрямую — самый переносимый
 *          аппаратный сброс (QEMU, VirtualBox, настоящие ПК). Идёт после
 *          0xCF9, потому что тройная ошибка (см. power_restart) в
 *          VirtualBox считается крашем, а не сбросом.
 *
 * SIMPLIFIED: читаем из ACPI только фиксированную часть — RSDP, корневую
 * таблицу и PM1a_CNT_BLK FADT; DSDT/AML не интерпретируем (пакет _S5_ не
 * читаем, SLP_TYP=5 зашит — он одинаков у QEMU/VBox/PIIX), XSDT — только
 * если RSDT не указана, PM1b_CNT не пробуем, S3/S4 нет, ACPI-режим
 * (SCI_EN/SMI_CMD) не включаем — наши гипервизоры его не требуют.
 * Нет фиксации состояния диска — у нас и нечего фиксировать, все записи
 * в ATA синхронны. TODO по мере роста системы.
 */
#include "power.h"
#include "port.h"
#include "pci.h"        /* pci_read32: общий конфигурационный цикл (Этап 13) */
#include "kprintf.h"
#include "string.h"     /* memcmp: сигнатуры таблиц ACPI */

#define ACPI_PM1_DEFAULT   0x604   /* запасной адрес: PMBASE 0x600 + 4     */
#define ACPI_SLP_TYP_S5    (5u << 10)     /* 0x1400: поле SLP_TYP = S5      */
#define ACPI_SLP_EN        (1u << 13)     /* 0x2000: бит SLP_EN             */
#define BOCHS_SHUTDOWN     0xB004  /* альтернативный порт выключения        */
#define PCI_RESET_PORT     0xCF9   /* аппаратный сброс PCI                  */
#define KBD_STAT_PORT      0x64    /* статус 8042: бит 1 = «входной буфер полон» */
#define KBD_CMD_RESET      0xFE    /* команда 8042: pulse output line 0 → сброс CPU */

/* Общая «задница»: если ни один порт не сработал, дальше работать
 * бессмысленно. cli;hlt — машина не крутится и не принимает ввод,
 * но и не падает в панику: для процессора это нормальное состояние. */
static __attribute__((noreturn)) void stop_forever(const char *why)
{
    klog("power: %s", why);
    for (;;) {
        __asm__ volatile("cli; hlt");
    }
}

/* Прочитать 32-битное слово конфигурационного пространства PCI.
 *
 * С Этапа 13 формат адреса 0xCF8/0xCFC живёт ОДИН раз — в drivers/pci.c
 * (его же использует сетевая карта). Здесь остаётся тонкий мост «мы на
 * шине 0, нам нужна функция 00:01.3 (power management PIIX)». Это не
 * косметика: если бы два места собирали адрес по-своему, поиск PMBASE
 * превратился бы в лотерею — а он, по комментарию ниже, уже однажды
 * становился источником «shutdown ports ignored» (docs §12.14).
 *
 * Ответ контроллер возвращает на 0xCFC; на несуществующий адрес
 * читается 0xFFFFFFFF — это и есть признак «устройства нет». */
static uint32_t pci_cfg_read32(unsigned dev, unsigned fn, unsigned reg)
{
    return pci_read32(0, (uint8_t)dev, (uint8_t)fn, (uint8_t)reg);
}

/* --- ACPI-таблицы: главный источник адреса PM1a_CNT ---------------------
 *
 * Программная модель ACPI оставляет прошивке ровно одно честное место,
 * где объявлены регистры питания, — таблицу FADT («FACP»). Цепочка поиска
 * каноническая, эту же делает любая ОС:
 *
 *   RSDP → RSDT (или XSDT) → запись «FACP» → поле PM1a_CNT_BLK.
 *
 * RSDP лежит в двух местах, отведённых под него стандартом:
 *   EBDA   — её параграф хранится словом по физическому адресу 0x40E
 *            (BDA), сканируем первые 1024 байта;
 *   0xE0000..0xFFFFF — верхний мегабайт BIOS-области, шаг 16 байт.
 * Сигнатура «RSD PTR » плюс контрольная сумма первых 20 байт, равная
 * нулю, отсекают случайные совпадения в этом мусоре.
 *
 * Зачем это нужно, если ниже есть PCI-хак: в VirtualBox PM-база = 0x4000
 * (PM_PORT_BASE в его DevACPI.cpp, отсюда PM1a_CNT = 0x4004), а
 * PCI-функции 00:01.3 с PMBASE там не существует вовсе — писать в
 * классическое 0x604 бессмысленно, и `poweroff` «падает» ровно с тем
 * логом, что присылали. FADT есть у всех современных прошивок (SeaBIOS,
 * VirtualBox, UEFI) и всегда говорит правду о своём гипервизоре.
 *
 * Смещения фиксированы спецификацией и не меняются между ревизиями: * RSDT-адрес в RSDP — на 16-м байте, PM1a_CNT_BLK в FADT — на 0x40.
 *
 * SIMPLIFIED: читаем только фиксированную часть RSDP (20 байт, ревизии
 * 0/1 — Extended-поля XSDT берём, только если ревизия ≥ 2); XSDT
 * используется лишь когда RSDT не указан, и только для таблиц ниже
 * 4 ГиБ (32-битное ядро выше не адресует); пакет _S5_ в DSDT не
 * интерпретируем — SLP_TYP=5 зашит, он одинаков у QEMU/VBox/PIIX;
 * PM1b_CNT не пробуем. */
struct acpi_rsdp {
    char     sig[8];        /* "RSD PTR "                                  */
    uint8_t  checksum;      /* сумма первых 20 байт = 0                    */
    char     oem[6];
    uint8_t  revision;      /* 0 — ACPI 1.0, 2 — ACPI 2.0 (есть XSDT)      */
    uint32_t rsdt;          /* физический адрес RSDT                       */
    uint32_t length;        /* ревизия 2+: длина RSDP целиком (36)         */
    uint64_t xsdt;          /* ревизия 2+: физический адрес XSDT           */
    uint8_t  ext_checksum;  /* ревизия 2+: сумма уже всех 36 байт          */
    uint8_t  reserved[3];
} PACKED;

/* Шапка любой системной таблицы ACPI (36 байт), она одна у всех. */
struct acpi_sdt {
    char     sig[4];
    uint32_t length;        /* длина таблицы целиком, включая шапку       */
    uint8_t  revision;
    uint8_t  checksum;      /* сумма ВСЕЙ таблицы = 0                      */
    char     oem[6];
    char     oem_table[8];
    uint32_t oem_rev;
    uint32_t creator;
    uint32_t creator_rev;
} PACKED;

/* Контрольная сумма ACPI: байты складываются по модулю 256, результат 0.
 * Так одобряются и RSDP (первые 20 байт), и таблицы целиком. */
static int acpi_sum_ok(const uint8_t *p, uint32_t n)
{
    uint32_t sum = 0;

    while (n--)
        sum += *p++;
    return (sum & 0xFF) == 0;
}

/* Сканировать диапазон физической памяти в поисках RSDP, шаг 16 байт —
 * это требование спецификации, а не наша выдумка. Память identity-
 * замаплена от нуля до верха RAM (vmm.c), поэтому читаем напрямую. */
static const struct acpi_rsdp *rsdp_scan(uint32_t base, uint32_t size)
{
    uint32_t off;

    for (off = 0; off + 20 <= size; off += 16) {
        const struct acpi_rsdp *p = (const struct acpi_rsdp *)(base + off);

        if (memcmp(p->sig, "RSD PTR ", 8) == 0 && acpi_sum_ok((const uint8_t *)p, 20))
            return p;
    }
    return NULL;
}

/* Прочитать слово из BDA (BIOS Data Area) по физическому адресу.
 *
 * Читать его обычным разыменованием указателя (как 0xB8000 в vga.c) здесь
 * нельзя: gcc на -Wall -Wextra считает адреса ниже 4 КиБ «областью NULL» и
 * ругается -Warray-bounds, а через noinline/параметр всё равно сворачивает.
 * Немедленный операнд в mov — тот же физический доступ, но без спора с
 * компилятором: адрес превращается в константу внутри asm, а не в указатель. */
static uint16_t bda_read16(uint32_t addr)
{
    uint32_t v;   /* именно 32-битный: movzwl требует полного регистра */

    __asm__ volatile("movzwl (%1), %0" : "=r"(v) : "r"(addr) : "memory");
    return (uint16_t)v;
}

/* Найти RSDP: сначала EBDA, потом верхний мегабайт BIOS-области. */
static const struct acpi_rsdp *acpi_rsdp(void)
{
    uint32_t ebda = (uint32_t)bda_read16(0x40E) << 4;   /* BDA 0x40E: параграф */
    const struct acpi_rsdp *p;

    if (ebda) {
        p = rsdp_scan(ebda, 1024);
        if (p)
            return p;
    }
    return rsdp_scan(0xE0000, 0x100000 - 0xE0000);
}

/* Пройти корневую таблицу в поисках FADT: RSDT — массив 32-битных адресов
 * (записи с 36-го байта), XSDT — 64-битных. Длина ограничена 4 КиБ:
 * битая шапка не должна гнать нас по памяти. 0 — не нашли. */
static uint32_t find_fadt(uint32_t root, uint32_t entry_size)
{
    const struct acpi_sdt *sdt = (const struct acpi_sdt *)root;
    uint32_t n, i;

    if (memcmp(sdt->sig, (entry_size == 4) ? "RSDT" : "XSDT", 4) != 0)
        return 0;
    if (sdt->length < 36 || sdt->length > 4096 || !acpi_sum_ok((const uint8_t *)sdt, sdt->length))
        return 0;

    n = (sdt->length - 36) / entry_size;
    for (i = 0; i < n; i++) {
        uint32_t addr;

        if (entry_size == 4) {
            addr = *(const uint32_t *)(root + 36 + 4 * i);
        } else {
            uint64_t wide = *(const uint64_t *)(root + 36 + 8 * i);

            if (wide >> 32)            /* таблица выше 4 ГиБ — не адресуем */
                continue;
            addr = (uint32_t)wide;
        }
        if (addr && memcmp((const void *)addr, "FACP", 4) == 0)
            return addr;
    }
    return 0;
}

/* PM1a_CNT_BLK из FADT. 0 — таблиц нет, поле не заполнено или FADT
 * не прошла проверку контрольной суммы (доверять битой таблице нельзя:
 * из неё мы берём номер порта, в который пойдёт запись). */
static uint32_t fadt_pm1a_cnt(void)
{
    const struct acpi_rsdp *rsdp = acpi_rsdp();
    const struct acpi_sdt *fadt;
    uint32_t addr, blk;

    if (!rsdp)
        return 0;

    addr = 0;
    if (rsdp->rsdt)
        addr = find_fadt(rsdp->rsdt, 4);
    if (!addr && rsdp->revision >= 2 && (uint32_t)rsdp->xsdt == rsdp->xsdt && rsdp->xsdt)
        addr = find_fadt((uint32_t)rsdp->xsdt, 8);
    if (!addr)
        return 0;

    fadt = (const struct acpi_sdt *)addr;
    if (fadt->length < 0x44 || fadt->length > 4096 || !acpi_sum_ok((const uint8_t *)fadt, fadt->length))
        return 0;

    blk = *(const uint32_t *)(addr + 0x40);      /* PM1a_CNT_BLK            */
    if (blk && blk <= 0xFFFF)
        return blk;
    return 0;                                     /* 0 = блок не подключён  */
}

/* Адрес PM1a_CNT — регистра управления питанием ACPI. Порядок источников:
 *
 *   1. ACPI FADT — самое честное, что есть (см. комментарий выше);
 *   2. PCI-функция 00:01.3 — PIIX-хак для старых прошивок без ACPI-таблиц:
 *      у PIIX3/PIIX4 база регистров лежит в смещении 0x40, бит 0 —
 *      «I/O-регион включён», биты 15..6 — сама база с выравниванием 64;
 *   3. 0x604 — классическая константа, чтобы не писать в ноль, если
 *      не найдено ничего (PCI-цикла здесь нет вообще — гипервизор без PCI).
 *
 * `*src` — происхождение адреса, оно и попадает в лог: строка вида
 * «из ACPI FADT» доказывает, что сработал именно таблицный путь, а не
 * запасные пути. SIMPLIFIED: PM1b_CNT не пробуем. */
static uint16_t acpi_pm1a_cnt(const char **src)
{
    uint32_t from_fadt = fadt_pm1a_cnt();
    uint32_t id, pmio;

    if (from_fadt) {
        *src = "из ACPI FADT";
        return (uint16_t)from_fadt;
    }

    id   = pci_cfg_read32(1, 3, 0x00);   /* vendor/device 00:01.3 */
    pmio = pci_cfg_read32(1, 3, 0x40);   /* PMBASE | enable       */

    if ((id & 0xFFFF) != 0xFFFF && (pmio & 1u) && (pmio & 0xFFC0u)) {
        *src = "PMBASE из PCI 00:01.3";
        return (uint16_t)((pmio & 0xFFC0u) + 4);
    }

    *src = "запасной адрес: ни FADT, ни PCI-функции питания нет";
    return ACPI_PM1_DEFAULT;
}

void power_halt(void)
{
    klog("power: halted (machine stays on, system is stopped)");
    stop_forever("no further scheduling; interrupt handlers are off");
}

void power_off(void)
{
    const char *src;
    uint16_t pm1a = acpi_pm1a_cnt(&src);

    klog("power: PM1a_CNT = 0x%04x (%s)", pm1a, src);
    klog("power: ACPI power-off via port 0x%04x", pm1a);

    /* Первым — короткое значение без SLP_TYP: QEMU считает его командой
     * «выключить» и уходит вниз немедленно (вторая запись до гостя уже не
     * дойдёт). Вторым — честный S5 для реализаций, которым нужен SLP_TYP=5:
     * непонятный нулевой тип они игнорируют, а вот этот выполняют. */
    outw(pm1a, ACPI_SLP_EN);                        /* SLP_TYP = 0         */
    outw(pm1a, ACPI_SLP_EN | ACPI_SLP_TYP_S5);      /* SLP_TYP = 5 (S5)    */
    outl(BOCHS_SHUTDOWN, 0x2000);                   /* Bochs/QEMU-порт     */
    outw(BOCHS_SHUTDOWN, 0x2000);
    stop_forever("shutdown ports ignored by this machine (запросите "
                 "выключение вручную: в QEMU — quit в мониторе)");
}

void power_restart(void)
{
    klog("power: reset via port 0x%04x", PCI_RESET_PORT);
    outb(PCI_RESET_PORT, 0x06);             /* SYS_RST | RST#               */
    outb(PCI_RESET_PORT, 0x0E);             /* то же с установленным бит 3  */

    /* Контроллер 8042: команда 0xFE «pulse output line 0» дёргает линию
     * сброса CPU напрямую — тот же сигнал, что и кнопка Reset на корпусе.
     * Это самый переносимый аппаратный сброс: понимают QEMU, VirtualBox
     * и настоящие ПК. Перед записью команды ждём освобождения входного
     * буфера 8042 (бит 1 статуса): иначе байт 0xFE ушёл бы в буфер данных
     * как скан-код, а не как команда. Цикл с потолком — если контроллера
     * нет, не должны зависнуть навсегда. */
    klog("power: reset fallback via 8042 pulse (0x%02x <- 0x%02x)",
         KBD_STAT_PORT, KBD_CMD_RESET);
    for (volatile int i = 0; i < 100000 && (inb(KBD_STAT_PORT) & 0x02); i++)
        ;
    outb(KBD_STAT_PORT, KBD_CMD_RESET);

    /* Тройная ошибка — последний и самый надёжный способ перезагрузить
     * x86, не зная конкретное железо:
     *   1) lidt загружает нулевой лимит → любая таблица векторов пуста;
     *   2) int $3 ищет обработчик вектора 3 — не находит → #DF;
     *   3) для #DF тоже нет обработчика → процессор сбрасывается сам.
     * ВНИМАНИЕ: QEMU на triple fault сбрасывает CPU, а VirtualBox по
     * умолчанию (fGuruOnTripleFault=true) считает его ФАТАЛЬНОЙ ОШИБКОЙ и
     * показывает диалог «Guru Meditation». Поэтому тройная ошибка здесь
     * только последним запасным путём — сброс через 8042 выше должен
     * сработать раньше и до неё не дойти. SIMPLIFIED: если гипервизор
     * игнорирует и 0xCF9, и 8042, мы честно встаём в cli;hlt. */
    struct {
        uint16_t limit;
        uint32_t base;
    } __attribute__((packed)) idtr = { 0, 0 };

    __asm__ volatile("lidt %0; int $3" : : "m"(idtr));
    stop_forever("reset ports ignored by this machine");
}
