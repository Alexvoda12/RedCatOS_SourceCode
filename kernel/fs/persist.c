/* persist.c — live-режим с сохранением изменений (persistence).
 *
 * Зачем это нужно: мастер виртуалки по умолчанию даёт системе ДВА носителя —
 * ISO (наш образ, read-only) и пустой диск. Раньше корень уходил на CD и
 * любая запись заканчивалась EROFS. Теперь ОС работает как Kali Linux live:
 * система читается с ISO, а изменённые блоки копируются на пустой диск и
 * остаются там после перезагрузки. Ничего «устанавливать» не нужно —
 * persistence включается само при первой загрузке.
 *
 * Почему блочный, а не файловый уровень: у нас одна ФС на одном блочном
 * устройстве, точек «подмонтировать оверлей поверх корня» нет. Но ФС и так
 * ходит к диску ровно через blockdev — значит, достаточно на этом узле
 * решать, откуда читать (CD или диск) и куда писать (только диск).
 * Это тот же приём, что dm-snapshot в Linux, только на 200 строк.
 *
 * Порядок LBA на диске — см. схему в persist.h. Ключевые решения:
 *   · теневая область 1:1 (сектор N → LBA IMG+N): никакого аллокатора,
 *     цена — диск должен вмещать ~2× размер образа (≈18 МиБ, любой
 *     виртуальный диск по умолчанию больше);
 *   · копии образа на диске НЕТ: область [0, IMG) остаётся пустой, поэтому
 *     такой диск никогда не выдаст себя за том SFS (иначе после первой
 *     перезагрузки система смонтировала бы полукопию самой себя);
 *   · заголовок в фиксированном LBA 1: его видно даже без CD в руках;
 *   · карта изменений живёт на диске — иначе перезагрузка потеряла бы
 *     знание о том, какие блоки уже изменены;
 *   · карта привязана к конкретному SFS-образу: в заголовке лежит
 *     отпечаток (crc32, пишет mkfs.py в суперблок). Замена ISO с другой
 *     раскладкой ФС ОТКЛЮЧАЕТ persistence, вместо того чтобы выдавать
 *     устаревшие блоки чужой ФС (§12.17: «/bin не найден» после
 *     обновления ISO — именно такая авария).
 *
 * Честные упрощения (SIMPLIFIED): нет журнала (сбой между записью данных и
 * сбросом карты = «забытая» правка, но не порча); утечка теневых слотов не
 * возвращается (блок, освобождённый ФС, остаётся занятым в тени); включение
 * только на полностью пустом диске.
 */
#include "persist.h"
#include "ata.h"
#include "sfs.h"
#include "kprintf.h"
#include "string.h"

/* Магия заголовка: на диске байты 4F 56 4C 31 = «OVL1» (little-endian). */
#define PERSIST_MAGIC   0x314C564Fu
#define PERSIST_VERSION 1u
#define PERSIST_HDR_LBA 1u            /* заголовок — фиксированный сектор  */

/* Карта изменений: один бит = один сектор образа (1 = читать с диска).
 * Сектор карты (512 байт = 4096 бит) покрывает 4096 секторов образа. */
#define PERSIST_BM_BITS 4096u
#define PERSIST_IMG_MAX 131072u                 /* 64 МиБ образа — предел   */
#define PERSIST_BM_BYTES (PERSIST_IMG_MAX / 8)  /* 16 КиБ под карту         */

/* Заголовок на диске: ровно один сектор, поля только те, без которых
 * persistence нельзя проверить при следующей загрузке. */
struct persist_hdr {
    uint32_t magic;
    uint32_t version;
    uint32_t img_sectors;            /* размер образа: [0, img) → тень     */
    uint32_t fingerprint;            /* отпечаток SFS базового образа      */
    uint32_t rsvd[124];              /* 16 + 496 = 512 байт                */
} PACKED;

_Static_assert(sizeof(struct persist_hdr) == ATA_SECTOR_SIZE,
               "заголовок persistence обязан занимать ровно сектор");

/* Состояние оверлея. base — откуда читать «чистые» блоки (CD), ovl — куда
 * писать и откуда читать изменённые (диск). */
static int      on;
static uint32_t base_slot;
static uint32_t ovl_slot;
static uint32_t img_sec;             /* размер образа в секторах           */
static uint32_t bmp_lba;             /* где на диске лежит карта           */
static uint32_t bmp_sec;             /* её размер в секторах               */
static uint32_t dirty;               /* сколько секторов изменено (для лога) */
static uint32_t sfs_fp;              /* отпечаток SFS базового образа: его
                                      * пишет mkfs.py в суперблок, а
                                      * persist_image_sectors запоминает
                                      * ДО persist_enable — kmain вызывает
                                      * их строго парой (см. kmain.c)     */
static uint8_t  bitmap[PERSIST_BM_BYTES];

/* --- низкоуровневый доступ к диску оверлея ---------------------------------
 * Специально мимо blockdev: иначе persist вызывал бы persist и мы ушли бы
 * в рекурсию. Слот ovl уже активирован вызывающим или тут же. */
static int disk_read(uint32_t lba, uint32_t n, void *buf)
{
    if (ata_use_slot((int)ovl_slot) != 0)
        return -1;
    while (n) {
        uint32_t c = (n > 255) ? 255 : n;   /* предел READ SECTORS */
        if (ata_read_sectors(lba, (uint8_t)c, buf) != 0)
            return -1;
        lba += c;
        buf = (uint8_t *)buf + c * ATA_SECTOR_SIZE;
        n -= c;
    }
    return 0;
}

static int disk_write(uint32_t lba, uint32_t n, const void *buf)
{
    if (ata_use_slot((int)ovl_slot) != 0)
        return -1;
    while (n) {
        uint32_t c = (n > 255) ? 255 : n;   /* предел WRITE SECTORS */
        if (ata_write_sectors(lba, (uint8_t)c, buf) != 0)
            return -1;
        lba += c;
        buf = (const uint8_t *)buf + c * ATA_SECTOR_SIZE;
        n -= c;
    }
    return 0;
}

/* --- поиск на диске -------------------------------------------------------- */

int persist_probe(int disk_slot)
{
    struct persist_hdr h;

    /* ata_select_slot, а не ata_use_slot: слот мог ещё ни разу не
     * активироваться (kmain спрашивает ДО общего перебора). */
    if (disk_slot < 0 || ata_select_slot(disk_slot) != 0)
        return 0;
    if (ata_read_sectors(PERSIST_HDR_LBA, 1, &h) != 0)
        return 0;
    return h.magic == PERSIST_MAGIC && h.version == PERSIST_VERSION &&
           h.img_sectors > 0;
}

uint32_t persist_image_sectors(int cd_slot)
{
    uint8_t buf[SFS_BLOCK_SIZE];             /* суперблок SFS: 1 КиБ */
    struct sfs_super sb;
    uint32_t img;

    if (cd_slot < 0 || ata_select_slot(cd_slot) != 0)
        return 0;
    if (ata_read_sectors(SFS_LBA_BASE, SFS_SECTORS, buf) != 0) {
        klog("persistence: не удалось прочитать суперблок с CD");
        return 0;
    }
    memcpy(&sb, buf, sizeof(sb));
    if (sb.magic != SFS_MAGIC) {
        klog("persistence: на CD нет SFS (magic %08x)", sb.magic);
        return 0;
    }
    /* Отпечаток образа (§12.17): запоминаем для проверки карты в
     * persist_enable. У старых ISO (до этого поля) он нулевой — это
     * тоже корректно: нулевая карта старого заголовка им соответствует. */
    sfs_fp = sb.fingerprint;
    /* Образ = начало SFS + её блоки (2 сектора на 1024-байтовый блок):
     * ровно та область, куда ФС вообще может писать. Проверяем ДО
     * умножения: total_blocks приходит из чужого суперблока, а сложение
     * с базой и умножение успели бы переполнить uint32 — и вместо отказа
     * мы бы получили какой-нибудь мизерный «образ». */
    if (sb.total_blocks > (PERSIST_IMG_MAX - SFS_LBA_BASE) / SFS_SECTORS) {
        klog("persistence: в суперблоке %u блоков — образ больше предела %u",
             sb.total_blocks, PERSIST_IMG_MAX);
        return 0;
    }
    img = SFS_LBA_BASE + sb.total_blocks * SFS_SECTORS;
    return img;
}

/* Пуст ли участок [lba0, lba0+n): 1 — да, 0 — нет, -1 — не прочитать.
 * Первый ненулевой сектор логируется — иначе отказ «диск не пуст» выглядит
 * как чудо, и пользователь не понимает, что именно мешает. */
static int region_is_blank(uint32_t lba0, uint32_t n)
{
    static uint8_t zbuf[8 * ATA_SECTOR_SIZE];    /* 4 КиБ за проход */

    while (n) {
        uint32_t c = (n > 8) ? 8 : n;
        if (disk_read(lba0, c, zbuf) != 0)
            return -1;
        for (uint32_t i = 0; i < c * ATA_SECTOR_SIZE; i++)
            if (zbuf[i]) {
                klog("persistence: диск не пуст — ненулевой байт в секторе %u",
                     lba0 + i / ATA_SECTOR_SIZE);
                return 0;
            }
        lba0 += c;
        n -= c;
    }
    return 1;
}

/* Сколько бит в карте (для лога: «изменено N секторов»). */
static uint32_t count_bits(const uint8_t *m, uint32_t bytes)
{
    uint32_t n = 0;

    for (uint32_t i = 0; i < bytes; i++)
        for (uint8_t b = m[i]; b; b &= (uint8_t)(b - 1))
            n++;
    return n;
}

/* --- включение ------------------------------------------------------------ */

int persist_enable(int cd_slot, int disk_slot, uint32_t img)
{
    struct persist_hdr h;
    uint32_t need;

    if (on)
        return 0;
    if (cd_slot < 0 || disk_slot < 0 || img == 0 || img > PERSIST_IMG_MAX)
        return -1;

    /* Разметка: тень [img, 2img), карта [2img, ...). Слоты пишем сразу —
     * ниже их используют disk_read/disk_write; включится оверлей только
     * в самом конце (после всех проверок), on остаётся 0 при отказе. */
    base_slot = (uint32_t)cd_slot;
    ovl_slot  = (uint32_t)disk_slot;
    img_sec   = img;
    bmp_lba   = 2 * img_sec;
    bmp_sec   = (img_sec + PERSIST_BM_BITS - 1) / PERSIST_BM_BITS;
    need      = bmp_lba + bmp_sec;

    uint32_t dsec = ata_slot_sectors((int)ovl_slot);
    if (dsec && dsec < need) {
        klog("persistence: диск %u секторов, а нужно %u (%u КиБ) — слишком мал",
             dsec, need, need / 2);
        return -1;
    }

    if (disk_read(PERSIST_HDR_LBA, 1, &h) == 0 &&
        h.magic == PERSIST_MAGIC && h.version == PERSIST_VERSION) {
        /* Карта уже есть — вторая и последующие загрузки live. */
        /* ВНИМАНИЕ: disk_read/disk_write переключают активный ATA-слот на
         * диск. Если мы отказываем, слот НУЖНО вернуть на CD — иначе после
         * второго вызова persist_enable (kmain, путь «корень на CD») все
         * чтения VFS пойдут в пустой диск и ФС развалится на ENOTDIR —
         * система «не найдёт» вообще ничего, включая /bin (авария §12.17). */
        if (h.img_sectors != img_sec) {
            klog("persistence: карта от другого образа (%u != %u секторов) — "
                 "диск нужно очистить", h.img_sectors, img_sec);
            ata_use_slot((int)base_slot);
            return -1;
        }
        /* Отпечаток SFS (§12.17): размер образа вырос не сразу — самое
         * опасное совпадение, когда РАЗНЫЕ версии ISO имеют одинаковый
         * размер SFS, но другую раскладку блоков и каталогов. Тогда карта
         * «подходит по размеру», а её тень выдаёт устаревшие блоки чужой
         * ФС — и система теряет файлы (история: после замены ISO каталог
         * /bin перестал находиться, см. §12.17). Отказываемся: корень
         * уйдёт на CD чистым, а диск пользователь очистит сам. */
        if (h.fingerprint != sfs_fp) {
            klog("persistence: карта от другого образа SFS (отпечаток %08x, "
                 "а на CD %08x) — диск нужно очистить",
                 h.fingerprint, sfs_fp);
            ata_use_slot((int)base_slot);
            return -1;
        }
        if (disk_read(bmp_lba, bmp_sec, bitmap) != 0) {
            klog("persistence: не удалось прочитать карту изменений");
            ata_use_slot((int)base_slot);
            return -1;
        }
        dirty = count_bits(bitmap, bmp_sec * 512);
        on = 1;
        ata_use_slot((int)base_slot);   /* оставить активным CD (базу) */
        klog("persistence: карта найдена — изменено %u секторов (%u КиБ), "
             "теневая область LBA %u..%u",
             dirty, dirty / 2, img_sec, bmp_lba - 1);
        return 0;
    }

    /* Заголовка нет. Включаемся только на ПУСТОМ диске: чужие данные
     * (и даже чужой SFS) трогать нельзя — перезапись теневой области
     * уничтожила бы их молча. */
    int blank = region_is_blank(0, need);
    if (blank < 0) {
        klog("persistence: диск не читается — включить persistence нельзя");
        ata_use_slot((int)base_slot);
        return -1;
    }
    if (!blank) {
        klog("persistence: на диске есть данные — включить persistence нельзя "
             "(нужен пустой диск)");
        ata_use_slot((int)base_slot);
        return -1;
    }

    memset(&h, 0, sizeof(h));
    h.magic = PERSIST_MAGIC;
    h.version = PERSIST_VERSION;
    h.img_sectors = img_sec;
    h.fingerprint = sfs_fp;          /* какая именно ФС лежит в базе     */
    if (disk_write(PERSIST_HDR_LBA, 1, &h) != 0) {
        klog("persistence: не удалось записать заголовок на диск");
        ata_use_slot((int)base_slot);
        return -1;
    }
    /* Карта не пишем: только что доказали, что она и так нулевая. */
    memset(bitmap, 0, bmp_sec * 512);
    dirty = 0;
    on = 1;
    ata_use_slot((int)base_slot);       /* оставить активным CD (базу) */
    klog("persistence: диск пуст — включаю: образ %u секторов, "
         "теневая область LBA %u..%u, карта %u секторов",
         img_sec, img_sec, bmp_lba - 1, bmp_sec);
    return 0;
}

/* --- рабочие операции для блочного слоя ----------------------------------- */

int persist_on(void)
{
    return on;
}

uint32_t persist_base_slot(void)
{
    return base_slot;
}

uint32_t persist_ovl_slot(void)
{
    return ovl_slot;
}

uint32_t persist_image(void)
{
    return img_sec;
}

int persist_dirty(uint32_t lba)
{
    uint32_t bm, bit;

    if (!on || lba >= img_sec)
        return 0;
    bm = lba / PERSIST_BM_BITS;
    bit = lba - bm * PERSIST_BM_BITS;
    return (bitmap[bm * 512 + bit / 8] >> (bit % 8)) & 1;
}

void persist_mark(uint32_t lba, uint32_t count)
{
    uint32_t first, last;

    if (!on || count == 0 || lba >= img_sec)
        return;
    if (lba + count > img_sec)
        count = img_sec - lba;

    first = lba / PERSIST_BM_BITS;
    last = (lba + count - 1) / PERSIST_BM_BITS;

    /* Биты ставим ДО сброса карты: если сброс не удастся, худшее — после
     * перезагрузки правку не увидим (забытая строка), но не увидим мусор. */
    for (uint32_t i = lba; i < lba + count; i++) {
        uint32_t bm = i / PERSIST_BM_BITS;
        uint32_t bit = i - bm * PERSIST_BM_BITS;
        uint8_t mask = (uint8_t)(1u << (bit % 8));
        if (!(bitmap[bm * 512 + bit / 8] & mask)) {
            bitmap[bm * 512 + bit / 8] |= mask;
            dirty++;
        }
    }

    if (ata_use_slot((int)ovl_slot) != 0) {
        klog("persistence: слот диска не активен — карта не сброшена");
        return;
    }
    /* Сбрасываем только затронутые секторы карты: обычно это один сектор,
     * то есть одна лишняя запись на каждую запись ФС (см. блокировку выше). */
    for (uint32_t bm = first; bm <= last; bm++)
        if (ata_write_sectors(bmp_lba + bm, 1, bitmap + bm * 512) != 0)
            klog("persistence: не сбросить сектор карты %u", bmp_lba + bm);
}
