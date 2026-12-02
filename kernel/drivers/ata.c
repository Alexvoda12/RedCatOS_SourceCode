/* ata.c — чтение секторов с IDE-диска методом PIO (портовый обмен).
 *
 * Каналов IDE два: primary (0x1F0..0x1F7, дублёр статуса 0x3F6) и
 * secondary (0x170..0x177, дублёр 0x376); на каждом канале — два привода
 * (master/slave). Итого четыре «слота», и драйвер перебирает ВСЕ — так же,
 * как Windows перебирает шину (см. ata_slots). Регистры ниже заданы
 * СМЕЩЕНИЯМИ от базы активного канала.
 *
 * Протокол чтения (LBA28, «READ SECTORS», команда 0x20):
 *   1. выбрать диск/старший полубайт LBA  (порт 0x1F6)
 *   2. указать число секторов             (0x1F2)
 *   3. загрузить LBA по частям            (0x1F3, 0x1F4, 0x1F5)
 *   4. дать команду 0x20                  (0x1F7)
 *   5. на КАЖДЫЙ сектор: ждать DRQ (данные готовы) и вычитать 256 слов
 *      из порта 0x1F0 (512 байт = 1 сектор).
 *
 * Ждём опросом статуса с ограниченным числом итераций: таймаут обязателен,
 * иначе «неисправный» диск навечно подвесит ядро — худший вид зависания.
 * Таймер (jiffies) для таймаута не берём: ata_init может вызываться до sti.
 */
#include "ata.h"
#include "port.h"
#include "kprintf.h"
#include "string.h"
#include "syscall.h"                    /* EROFS: запись на CD запрещена   */

/* Регистры канала — СМЕЩЕНИЯ от его базы (см. ata_slots ниже). */
#define ATA_DATA      0x000
#define ATA_SECCOUNT  0x002
#define ATA_LBA0      0x003
#define ATA_LBA1      0x004
#define ATA_LBA2      0x005
#define ATA_DRIVE     0x006
#define ATA_STATUS    0x007      /* чтение: статус; запись: команда */

#define ATA_PRIMARY   0x1F0      /* база первичного канала  */
#define ATA_SECONDARY 0x170      /* база вторичного канала  */
#define ATA_CMD_READ  0x20       /* READ SECTORS                   */
#define ATA_CMD_WRITE 0x30       /* WRITE SECTORS (PIO, Этап 9)    */
#define ATA_CMD_IDENTIFY 0xEC

/* Биты статуса (старший байт альтернативного статуса). */
#define ATA_BSY  0x80            /* идёт операция — к регистрам не лезть */
#define ATA_DRDY 0x40            /* устройство готово                    */
#define ATA_DRQ  0x08            /* данные ждут чтения в порт 0x1F0      */
#define ATA_ERR  0x01            /* ошибка команды                       */

/* Запас на «медленный» диск и на планировщик хоста: 10M чтений
 * порта — это порядка секунд на реальном железе и заметно дольше под
 * QEMU, когда vCPU временно вытеснен. Раньше 1M давало ложные
 * «read/write timeout» на интенсивной установке обновления. */
#define ATA_TIMEOUT 10000000

/* --- Этап 12: ATAPI (CD-ROM) на том же канале ------------------------------
 * Если на первичном канале висит не диск, а CD-ROM, то после IDENTIFY в
 * портах 0x1F4/0x1F5 лежит не мусор, а честная сигнатура 14h EBh. Гонять
 * на нём команду READ SECTORS (0x20) бесполезно — именно так «висел»
 * запуск с ISO: таймаут и «sfs: cannot read superblock».
 * Для CD нужна команда PACKET (0xA0) с 12-байтовым пакетом SCSI, а сектор
 * там не 512, а 2048 байт (ISO 9660). Подробности — в atapi_read_cd().
 * ВАЖНО: у ДИСКА те же порты после IDENTIFY содержимое не определены —
 * там остаётся хвост предыдущей команды (например, счётчик байт ATAPI
 * 2048 → 00/08 от BIOS, грузившего CD с того же канала). Отличать чужое
 * устройство по «не 00/00» нельзя, это ловушка: решающим служит бит ERR,
 * см. ata_identify() и docs §12.16. */
#define ATA_CMD_PACKET  0xA0        /* PACKET: принять пакет команд SCSI   */
#define ATA_CMD_ID_PKT  0xA1        /* IDENTIFY PACKET DEVICE              */
#define ATAPI_PKT_BYTES 12          /* размер пакета SCSI                  */
#define CD_SECTOR_SIZE  2048        /* сектор CD-ROM = 4 × 512             */

/* --- Четыре слота IDE, а не только primary master -------------------------
 * «Слот» = база канала + бит 4 регистра drive/head (A0h = master,
 * B0h = slave). Раньше здесь был SIMPLIFIED «только primary master», и это
 * оказалось ловушкой виртуальной машины: пустая болванка на primary
 * master ОТВЕЧАЕТ на IDENTIFY и отдаёт нули («sfs: bad magic 00000000»),
 * а настоящая система лежит на CD во вторичном канале — её никто не читал.
 * Windows в такой ситуации просто перебирает шину; теперь перебираем
 * и мы (случай с машиной tyfdcj, docs §12.7). */
static const struct ata_slot {
    uint16_t    base;               /* база канала                     */
    uint8_t     drive;              /* A0h master / B0h slave          */
    const char *name;               /* «secondary master» — для логов  */
} ata_slots[ATA_SLOT_COUNT] = {
    { ATA_PRIMARY,   0xA0, "primary master"   },
    { ATA_PRIMARY,   0xB0, "primary slave"    },
    { ATA_SECONDARY, 0xA0, "secondary master" },
    { ATA_SECONDARY, 0xB0, "secondary slave"  },
};

static const struct ata_slot *cur = &ata_slots[0];   /* активный слот  */
static int cur_ready;          /* слот опрошен и готов к чтению
                                * (для CD разобран El Torito)          */

/* Паспорт каждого слота — результат последнего IDENTIFY (массив параллелен
 * ata_slots). Заполняется в ata_identify(), читается в ata_use_slot() и
 * ищется через ata_find_slot(): persist.c по ним понимает, «где диск,
 * где CD», не повторяя опрос шины. slot_ready — слот УЖЕ успешно
 * активировался (El Torito разобран, диск отвечает), только такой можно
 * переключать дёшево, без повторного IDENTIFY. */
static int      slot_kind[ATA_SLOT_COUNT];
static uint32_t slot_sectors[ATA_SLOT_COUNT];
static int      slot_ready[ATA_SLOT_COUNT];

/* Регистр активного слота: смещение + база канала. */
static inline uint16_t R(uint8_t off)
{
    return (uint16_t)(cur->base + off);
}

/* Пауза ~400 нс после смены регистра: реально — чтение статуса четыре
 * раза (ATA-спецификация, «400ns delay»). */
static void ata_delay(void)
{
    (void)inb(R(ATA_STATUS));
    (void)inb(R(ATA_STATUS));
    (void)inb(R(ATA_STATUS));
    (void)inb(R(ATA_STATUS));
}

/* Ждём снятия BSY. 0 — готов, -1 — таймаут. */
static int ata_wait_bsy(void)
{
    for (int i = 0; i < ATA_TIMEOUT; i++)
        if (!(inb(R(ATA_STATUS)) & ATA_BSY))
            return 0;
    return -1;
}

/* Ждём DRQ (данные готовы), попутно ловим ERR — так читается понятнее,
 * чем проверять восемь битов статуса в одном условии. */
static int ata_wait_drq(void)
{
    for (int i = 0; i < ATA_TIMEOUT; i++) {
        uint8_t s = inb(R(ATA_STATUS));
        if (s & ATA_ERR)
            return -1;
        if (s & ATA_DRQ)
            return 0;
    }
    return -1;
}

/* Состояние ATAPI-ветки (см. шапку файла). atapi_base — LBA первого сектора
 * загрузочного образа на самом CD; образу «диска» внутри CD присваивается
 * логический LBA 0, так что настоящий сектор CD = atapi_base + lba/4. */
static int      atapi_mode;             /* master оказался CD-ROM         */
static uint32_t atapi_base;             /* El Torito: смещение образа     */
/* atapi_base обнуляется при выборе обычного диска (см. ata_select_slot),
 * а живому режиму нужно знать LBA образа на CD ВСЕГДА — переключение
 * слота не должно заново разбирать El Torito. Отсюда отдельная копия. */
static uint32_t cd_lba;                 /* то же, но «на всякий случай»   */
static uint8_t  cd_sector[CD_SECTOR_SIZE]; /* отбойный буфер: 2048 байт    */

static int atapi_init(void);
static int atapi_read_cd(uint32_t cd_lba, void *buf);
static int el_torito_boot_lba(uint32_t *ilba);

/* Имя модели из IDENTIFY: 20 слов, в каждом байты «развёрнуты»
 * (историческое несоответствие endian — выравниваем на лету). */
static void id_model(const uint16_t *id, char *model)
{
    for (int i = 0; i < 20; i++) {
        model[i * 2]     = (char)(id[27 + i] >> 8);
        model[i * 2 + 1] = (char)(id[27 + i] & 0xFF);
    }
    model[40] = '\0';
    for (int i = 39; i >= 0 && model[i] == ' '; i--)   /* обрезаем хвост */
        model[i] = '\0';
}

/* Результаты опроса слота (ATA_ERROR — с klog внутри). */
#define ATA_NONE  (-1)             /* слот пуст                          */
#define ATA_ERROR (-2)             /* устройство есть, но отвечать не хочет */
#define ATA_DISK  0                /* обычный ATA-диск                   */
#define ATA_ATAPI 1                /* CD-ROM: читается только через PACKET */

/* Видимые снаружи ATA_KIND_* обязаны говорить про то же, что эти коды:
 * иначе ata_find_slot(ATA_KIND_CD) молча вернёт диск. */
_Static_assert(ATA_DISK == ATA_KIND_DISK && ATA_ATAPI == ATA_KIND_CD,
               "ATA_KIND_* из ata.h должны совпадать с ATA_DISK/ATA_ATAPI");

/* Опросить ОДИН слот: IDENTIFY и «кто ты». cur переключается на слот,
 * но при неудаче возвращается на прежний — активным бывает только
 * реально отвечающий слот (иначе «нет устройства» превращается в
 * вечный таймаут последующих чтений). */
static int ata_identify(const struct ata_slot *s, char *model, uint32_t *sectors)
{
    const struct ata_slot *was = cur;
    int was_ready = cur_ready;
    int idx = (int)(s - ata_slots);     /* номер слота в ata_slots */

    slot_kind[idx] = ATA_NONE;          /* пока никто не подтвердил... */
    slot_sectors[idx] = 0;
    slot_ready[idx] = 0;                /* ...и слот не готов к чтению */

    cur = s;
    cur_ready = 0;
    outb(R(ATA_DRIVE), s->drive);        /* master/slave, legacy-режим LBA */
    ata_delay();
    outb(R(ATA_STATUS), ATA_CMD_IDENTIFY);
    ata_delay();

    /* 0x00 — устройства нет; 0xFF — «плавающая шина» (ничего не подключено,
     * контроллер отдаёт единицы). Оба варианта нормальны для пустых
     * слотов, поэтому «no device» логирует вызывающий, а не мы. */
    uint8_t st = inb(R(ATA_STATUS));
    if (st == 0x00 || st == 0xFF)
        goto none;

    if (ata_wait_bsy()) {
        klog("ata: %s: IDENTIFY timeout", s->name);
        goto err;
    }
    st = inb(R(ATA_STATUS));            /* состояние уже ПОСЛЕ команды        */
    uint8_t lba1 = inb(R(ATA_LBA1)), lba2 = inb(R(ATA_LBA2));

    /* Регистры LBA1/LBA2: у CD-ROM — сигнатура 14h EBh, её пишет само
     * ATAPI-устройство в ответ на IDENTIFY (0xEC) — это и есть признак
     * «я не диск». Вторую мы раньше браковали и «теряли» CD (Этап 12). */
    if (lba1 == 0x14 && lba2 == 0xEB) {
        cur_ready = 0;                   /* CD: нужен El Torito (см. select) */
        slot_kind[idx] = ATA_ATAPI;
        return ATA_ATAPI;
    }

    /* Диск: решает БИТ ERR, а не содержимое LBA1/LBA2.
     *
     * ATA не обнуляет эти регистры после успешного IDENTIFY — там лежит
     * то, что писал последний, кто держал канал. Поймано на таком раскладе:
     * CD висел на primary slave, BIOS грузился с него и оставил в LBA1/LBA2
     * счётчик байт ATAPI (2048 → 00/08); настоящий диск на primary master
     * отвечал на IDENTIFY исправно, но старая проверка «не 00/00 → чужой»
     * отказывала ему, и система не поднималась вовсе. ERR не выставлен =
     * команда принята, дальше доверяем данным IDENTIFY (ждём DRQ и читаем);
     * ERR выставлен = устройство IDENTIFY не приняло — вот это чужое. */
    if (st & ATA_ERR) {
        klog("ata: %s: IDENTIFY rejected, status %02x (lba %02x/%02x)",
             s->name, st, lba1, lba2);
        goto err;
    }
    if (ata_wait_drq()) {
        klog("ata: %s: IDENTIFY data timeout", s->name);
        goto err;
    }

    uint16_t id[256];
    for (int i = 0; i < 256; i++)
        id[i] = inw(R(ATA_DATA));
    id_model(id, model);
    *sectors = (uint32_t)id[60] | ((uint32_t)id[61] << 16);
    slot_kind[idx] = ATA_DISK;
    slot_sectors[idx] = *sectors;
    return ATA_DISK;

none:
    slot_kind[idx] = ATA_NONE;           /* пусто — в лог «no device»       */
    cur = was;
    cur_ready = was_ready;
    return ATA_NONE;
err:
    slot_kind[idx] = ATA_ERROR;          /* есть, но не отвечает            */
    cur = was;
    cur_ready = was_ready;
    return ATA_ERROR;
}

/* Обход всех четырёх слотов: что вообще подключено? Активируется первый
 * живой слот — для «классической» раскладки (диск на primary master) это
 * ровно то же поведение, что и раньше. */
int ata_init(void)
{
    klog("ata: probing %u IDE slots", ATA_SLOT_COUNT);

    int first = ATA_NONE;
    for (int i = 0; i < ATA_SLOT_COUNT; i++) {
        const struct ata_slot *s = &ata_slots[i];
        char model[41];
        uint32_t sectors = 0;
        int kind = ata_identify(s, model, &sectors);

        if (kind == ATA_NONE) {
            klog("ata: %s: no device", s->name);
            continue;
        }
        if (kind == ATA_ERROR)
            continue;                    /* причина уже в логе */
        if (first == ATA_NONE)
            first = i;
        if (kind == ATA_DISK)
            klog("ata: %s: disk \"%s\", %u sectors (%u KiB)",
                 s->name, model, sectors, sectors / 2);
        else
            klog("ata: %s: CD-ROM (ATAPI)", s->name);
    }

    if (first == ATA_NONE) {
        klog("ata: no IDE device answered on any slot");
        return -1;
    }
    if (ata_select_slot(first) != 0) {
        klog("ata: slot %s did not activate", ata_slots[first].name);
        return -1;
    }
    return 0;
}

/* Активировать слот 0..3 (порядок ata_slots) и подготовить его к чтению:
 * для CD-ROM здесь же разбирается El Torito — без этого LBA «диска» на CD
 * не переводится в настоящие секторы. 0 — ок, -1 — слот пуст/не отвечает. */
int ata_select_slot(int i)
{
    if (i < 0 || i >= ATA_SLOT_COUNT)
        return -1;

    const struct ata_slot *s = &ata_slots[i];
    if (cur == s && cur_ready)
        return 0;                        /* уже активен и готов */

    const struct ata_slot *was = cur;
    int was_ready = cur_ready;
    char model[41];
    uint32_t sectors = 0;
    int kind = ata_identify(s, model, &sectors);   /* при неудаче cur вернётся */

    if (kind < 0)
        return -1;                       /* пусто или сбой — уже разобрано */

    if (kind == ATA_ATAPI) {
        if (atapi_init() != 0) {         /* CD без El Torito нам не нужен */
            cur = was;
            cur_ready = was_ready;
            return -1;
        }
    } else {
        atapi_mode = 0;                  /* обычный ATA-диск */
        atapi_base = 0;
    }
    cur_ready = 1;
    slot_ready[i] = 1;
    klog("ata: using slot %s", s->name);
    return 0;
}

/* Читаем ли мы сейчас с CD-ROM. atapi_mode выставляется и снимается
 * в ata_select_slot(), то есть значение всегда про активный слот.
 * kmain спрашивает это после монтирования, чтобы подсказать при загрузке:
 * корень на read-only носителе и запись возможна только на диск. */
int ata_is_cd(void)
{
    return atapi_mode;
}

/* --- дешёвое переключение слотов (для live-режима, docs §12.17) -----------
 * ata_select_slot() каждый раз гоняет IDENTIFY и (для CD) заново разбирает
 * El Torito — это «перебор шины», ему и место на этапе загрузки. Живому
 * режиму нужно другое: переключаться между CD и диском МЕЖДУ СОСЕДНИМИ
 * секторами, когда blockdev решает, откуда читать блок. Там опрос уже
 * сделан, поэтому достаточно вернуть регистр drive/head в нужное состояние.
 * 0 — ок, -1 — слот не опознан или не был активирован. */
int ata_use_slot(int i)
{
    if (i < 0 || i >= ATA_SLOT_COUNT || !slot_ready[i])
        return -1;
    if (cur == &ata_slots[i])
        return 0;                    /* уже активен — регистры трогать не надо */

    cur = &ata_slots[i];
    cur_ready = 1;
    /* atapi_mode — состояние АКТИВНОГО слота (см. ata_is_cd): у CD оно 1,
     * иначе ata_read_sectors пошлёт обычный READ SECTORS на привод, ждущий
     * PACKET, — тот классический «вис» на первом же секторе. */
    atapi_mode = (slot_kind[i] == ATA_ATAPI);
    if (atapi_mode)
        atapi_base = cd_lba;         /* LBA образа на CD — уже разобраны */
    outb(R(ATA_DRIVE), cur->drive);
    ata_delay();
    return 0;
}

/* Кто живёт в слоте: ATA_KIND_DISK / ATA_KIND_CD / ATA_KIND_NONE (-1).
 * Значения заполняет ata_identify(). */
int ata_slot_kind(int i)
{
    if (i < 0 || i >= ATA_SLOT_COUNT)
        return ATA_KIND_NONE;
    return slot_kind[i];
}

/* Размер устройства из IDENTIFY в секторах по 512 байт (0 — неизвестно:
 * у CD поля размера в другом исчислении, и нам оно не нужно). */
uint32_t ata_slot_sectors(int i)
{
    if (i < 0 || i >= ATA_SLOT_COUNT)
        return 0;
    return slot_sectors[i];
}

/* Первый опознанный слот нужного типа: «где у нас диск», «где CD».
 * Ищем по типу, а не по номеру: в виртуалке CD бывает и на primary slave,
 * и на secondary master. -1 — такого устройства нет. */
int ata_find_slot(int kind)
{
    for (int i = 0; i < ATA_SLOT_COUNT; i++)
        if (slot_kind[i] == kind)
            return i;
    return -1;
}

/* --- ATAPI: инициализация CD-ROM ------------------------------------------
 * Тут же выясняем, ГДЕ на CD лежит наш «диск». El Torito — стандарт загрузки
 * с CD — описывает это двумя структурами:
 *   · Boot Record Volume Descriptor (всегда CD LBA 17) — указывает на
 *     загрузочный каталог;
 *   · каталог: validation entry + default entry, в которой LBA образа.
 * Эту же LBA SeaBIOS записал в CDEmu.ilba и пользовался ею, читая MBR и
 * stage2 ещё в реальном режиме. Нам она нужна, чтобы перевести логический
 * «LBA диска» в сектор настоящего CD (см. atapi_read). */
static int atapi_init(void)
{
    outb(R(ATA_DRIVE), cur->drive);        /* master/slave активного слота */
    ata_delay();
    outb(R(ATA_STATUS), ATA_CMD_ID_PKT);
    ata_delay();
    if (ata_wait_bsy()) {
        klog("ata: ATAPI IDENTIFY timeout");
        return -1;
    }
    if (ata_wait_drq()) {
        klog("ata: ATAPI IDENTIFY error");
        return -1;
    }

    uint16_t id[256];
    for (int i = 0; i < 256; i++)
        id[i] = inw(R(ATA_DATA));

    char model[41];
    id_model(id, model);
    /* «master/slave» — положение привода, канал указываем отдельно:
     * строка должна однозначно говорить, ГДЕ наш CD (слоты secondary
     * в виртуалке — не редкость, а обычный случай). */
    klog("ata: %s is ATAPI \"%s\" (CD-ROM, %s channel)",
         (cur->drive & 0x10) ? "slave" : "master", model,
         cur->base == ATA_PRIMARY ? "primary" : "secondary");

    if (el_torito_boot_lba(&atapi_base) != 0) {
        klog("ata: El Torito не найден — на CD нет образа диска");
        return -1;
    }
    atapi_mode = 1;
    cd_lba = atapi_base;             /* копия для дешёвого переключения */
    klog("ata: El Torito image at CD LBA %u = эмуляция диска с LBA 0",
         atapi_base);
    return 0;
}

/* Найти LBA загрузочного образа на CD. 0 — успех, -1 — не нашли. */
static int el_torito_boot_lba(uint32_t *ilba)
{
    /* 1. Boot Record Volume Descriptor — стандартом закреплён за LBA 17. */
    if (atapi_read_cd(0x11, cd_sector) != 0)
        return -1;
    if (cd_sector[0] != 0x00 || cd_sector[6] != 0x01 ||
        strncmp((const char *)&cd_sector[1], "CD001", 5) != 0 ||
        strncmp((const char *)&cd_sector[7],
                "EL TORITO SPECIFICATION", 22) != 0)
        return -1;
    uint32_t catalog = (uint32_t)cd_sector[0x47]
                     | ((uint32_t)cd_sector[0x48] << 8)
                     | ((uint32_t)cd_sector[0x49] << 16)
                     | ((uint32_t)cd_sector[0x4A] << 24);

    /* 2. Загрузочный каталог: validation entry (байты 0..31) и default
     *    entry (32..47), в которой по смещению 0x28 лежит LBA образа. */
    if (atapi_read_cd(catalog, cd_sector) != 0)
        return -1;
    if (cd_sector[0x00] != 0x01 || cd_sector[0x1E] != 0x55 ||
        cd_sector[0x1F] != 0xAA)
        return -1;
    if (cd_sector[0x20] != 0x88)            /* 88h = «загрузочный» */
        return -1;
    *ilba = (uint32_t)cd_sector[0x28]
          | ((uint32_t)cd_sector[0x29] << 8)
          | ((uint32_t)cd_sector[0x2A] << 16)
          | ((uint32_t)cd_sector[0x2B] << 24);
    return 0;
}

/* Прочитать ОДИН сектор CD (2048 байт) через PACKET READ(10).
 * Протокол отличается от обычного ATA: после команды 0xA0 контроллер ждёт
 * 12-байтовый пакет из порта данных, и только потом отдаёт данные. */
static int atapi_read_cd(uint32_t cd_lba, void *buf)
{
    uint8_t pkt[ATAPI_PKT_BYTES];

    if (ata_wait_bsy())
        goto timeout;

    outb(R(ATA_DRIVE), cur->drive);        /* привод; LBA у CD не используются */
    ata_delay();
    outb(R(ATA_SECCOUNT), 0);
    outb(R(ATA_LBA0), 0);
    /* Те же регистры LBA1/LBA2, но это «счётчик байт»: сколько байт PIO
     * выдаст устройство за раз. У CD = 2048. */
    outb(R(ATA_LBA1), (uint8_t)(CD_SECTOR_SIZE & 0xFF));
    outb(R(ATA_LBA2), (uint8_t)(CD_SECTOR_SIZE >> 8));
    outb(R(ATA_STATUS), ATA_CMD_PACKET);

    if (ata_wait_drq())                    /* готово принять пакет */
        goto timeout;

    pkt[0] = 0x28;                         /* SCSI READ(10)            */
    pkt[1] = 0x00;
    pkt[2] = (uint8_t)(cd_lba >> 24);      /* LBA — big-endian, как в SCSI */
    pkt[3] = (uint8_t)(cd_lba >> 16);
    pkt[4] = (uint8_t)(cd_lba >> 8);
    pkt[5] = (uint8_t)cd_lba;
    pkt[6] = 0x00;
    pkt[7] = 0x00;                         /* счётчик секторов (BE16)  */
    pkt[8] = 0x01;                         /* ровно 1 сектор за раз    */
    pkt[9] = pkt[10] = pkt[11] = 0x00;
    for (int i = 0; i < ATAPI_PKT_BYTES / 2; i++)
        outw(R(ATA_DATA), (uint16_t)(pkt[i * 2] | ((uint16_t)pkt[i * 2 + 1] << 8)));

    for (int t = 0; t < ATA_TIMEOUT; t++) {
        uint8_t s = inb(R(ATA_STATUS));
        if (s & ATA_ERR) {
            klog("ata: ATAPI read error (cd lba=%u, status=%02x)", cd_lba, s);
            return -1;
        }
        if (!(s & ATA_BSY) && (s & ATA_DRQ)) {   /* данные лежат в буфере */
            uint16_t *p = (uint16_t *)buf;
            for (int i = 0; i < CD_SECTOR_SIZE / 2; i++)
                p[i] = inw(R(ATA_DATA));
            return 0;
        }
    }

timeout:
    klog("ata: ATAPI read timeout (cd lba=%u)", cd_lba);
    return -1;
}

/* Прочитать count ЛОГИЧЕСКИХ секторов (по 512 байт) с «диска», который на
 * самом деле лежит внутри CD. Один сектор CD перекрывает четыре наших, и
 * смещение внутри него обычно нулевое (образ выравнен), поэтому в обычном
 * случае один пакет = четыре наших сектора. */
static int atapi_read(uint32_t lba, uint8_t count, void *buf)
{
    uint8_t *dst = (uint8_t *)buf;
    uint32_t done = 0;

    while (done < count) {
        uint32_t abs = atapi_base * (CD_SECTOR_SIZE / ATA_SECTOR_SIZE)
                     + lba + done;
        uint32_t cd  = abs / (CD_SECTOR_SIZE / ATA_SECTOR_SIZE);
        uint32_t off = abs % (CD_SECTOR_SIZE / ATA_SECTOR_SIZE);
        if (atapi_read_cd(cd, cd_sector) != 0)
            return -1;
        uint32_t n = (CD_SECTOR_SIZE / ATA_SECTOR_SIZE) - off;
        if (n > (uint32_t)(count - done))
            n = (uint32_t)(count - done);
        memcpy(dst + (size_t)done * ATA_SECTOR_SIZE,
               cd_sector + off * ATA_SECTOR_SIZE, n * ATA_SECTOR_SIZE);
        done += n;
    }
    return 0;
}

int ata_read_sectors(uint32_t lba, uint8_t count, void *buf)
{
    if (count == 0)
        return -1;
    if (atapi_mode)
        return atapi_read(lba, count, buf);

    if (ata_wait_bsy())
        goto timeout;

    /* Регистр drive/head: бит4 = выбор привода (master/slave из cur),
     * бит6 = 1 (LBA), младшие 4 бита = LBA 27..24. */
    outb(R(ATA_DRIVE),
         (uint8_t)(0xE0 | (cur->drive & 0x10) | ((lba >> 24) & 0x0F)));
    outb(R(ATA_SECCOUNT), count);
    outb(R(ATA_LBA0), (uint8_t)(lba & 0xFF));
    outb(R(ATA_LBA1), (uint8_t)((lba >> 8) & 0xFF));
    outb(R(ATA_LBA2), (uint8_t)((lba >> 16) & 0xFF));
    outb(R(ATA_STATUS), ATA_CMD_READ);

    for (uint8_t s = 0; s < count; s++) {
        if (ata_wait_drq())
            goto timeout;
        uint16_t *dst = (uint16_t *)((uint8_t *)buf + (size_t)s * ATA_SECTOR_SIZE);
        for (int i = 0; i < ATA_SECTOR_SIZE / 2; i++)
            dst[i] = inw(R(ATA_DATA));     /* 256 слов = 512 байт */
    }
    return 0;

timeout:
    klog("ata: read timeout (lba=%u count=%u)", lba, count);
    return -1;
}

/* Записать count секторов из buf на LBA `lba` (WRITE SECTORS, команда 0x30).
 *
 * Протокол зеркалит чтение, но с одной важной разницей: инициатива у
 * контроллера. После команды 0x30 он поднимает DRQ НА КАЖДЫЙ сектор —
 * мы отдаём 256 слов, контроллер записывает их в буфер и сам снимает
 * DRQ, когда готов принять следующий сектор. Поэтому после передачи
 * сектора обязательно ждём снятия BSY — иначе следующий outw попадёт
 * в переполнение внутреннего буфера и драйвер «уйдёт в бесконечность».
 *
 * Ошибки: после каждой команды проверяем ERR — так «неисправный» сектор
 * виден сразу в логе, а не через несколько мегабайт молчаливого гула.
 */
int ata_write_sectors(uint32_t lba, uint8_t count, const void *buf)
{
    if (count == 0)
        return -1;
    if (atapi_mode) {              /* CD — носитель только для чтения */
        klog("ata: CD-ROM read-only, запись сектора %u отклонена "
             "(запись доступна только на диск)", lba);
        /* Не EIO, а EROFS: «дисковая ошибка» и «тут нельзя писать» —
         * разные вещи, и только второй код шелл превращает в понятное
         * «Read-only file system» (см. fs/sfs.c: sfs_write_block). */
        return -EROFS;
    }

    if (ata_wait_bsy())
        goto timeout;

    outb(R(ATA_DRIVE),
         (uint8_t)(0xE0 | (cur->drive & 0x10) | ((lba >> 24) & 0x0F)));
    outb(R(ATA_SECCOUNT), count);
    outb(R(ATA_LBA0), (uint8_t)(lba & 0xFF));
    outb(R(ATA_LBA1), (uint8_t)((lba >> 8) & 0xFF));
    outb(R(ATA_LBA2), (uint8_t)((lba >> 16) & 0xFF));
    outb(R(ATA_STATUS), ATA_CMD_WRITE);

    for (uint8_t s = 0; s < count; s++) {
        if (ata_wait_drq())            /* контроллер готов принять сектор */
            goto timeout;
        const uint16_t *src =
            (const uint16_t *)((const uint8_t *)buf + (size_t)s * ATA_SECTOR_SIZE);
        for (int i = 0; i < ATA_SECTOR_SIZE / 2; i++)
            outw(R(ATA_DATA), src[i]);    /* 256 слов = 512 байт */
        if (ata_wait_bsy())            /* ждём, пока сектор реально уедет */
            goto timeout;
        if (inb(R(ATA_STATUS)) & ATA_ERR)
            goto timeout;
    }
    return 0;

timeout:
    klog("ata: write timeout (lba=%u count=%u)", lba, count);
    return -1;
}
