/* sfs.c — монтирование SFS и чтение inode/блоков.
 *
 * Всё общение с диском здесь сведено в два места:
 *   sfs_read_block(bno, buf)   — «дай блок №bno» (базовый сектор + смещение);
 *   sfs_read_inode(ino, ...)   — «дай запись из таблицы inode».
 * Выше (vfs.c) о диске не думают вообще.
 *
 * Читаем в локальные буферы на стеке (1 КиБ): стек ядра ~48 КиБ
 * (0x9C000 вниз), вложенные вызовы занимают ≤ 3 КиБ — с запасом.
 * SIMPLIFIED: кэша блоков нет — каждое чтение = реальный PIO-обмен,
 * медленно, зато поведение предсказуемо и его легко отлить в логе.
 */
#include "sfs.h"
#include "kprintf.h"
#include "string.h"
#include "syscall.h"                    /* EROFS: запись на носитель CD    */

static struct block_dev *dev;
static struct sfs_super  sb;
static int mounted;

/* --- низкоуровневое чтение ------------------------------------------------ */

/* Физический блок ФС → секторы диска: блок 0 ФС лежит на LBA 2048,
 * блок N — на LBA 2048 + N*2. */
static int sfs_read_block(uint32_t bno, void *buf)
{
    if (bno >= sb.total_blocks)
        return FS_EIO;
    return dev->read(dev, SFS_LBA_BASE + bno * SFS_SECTORS,
                     SFS_SECTORS, buf) ? FS_EIO : FS_OK;
}

/* --- монтирование --------------------------------------------------------- */

int sfs_mount(struct block_dev *d)
{
    if (sfs_is_mounted())
        return FS_OK;
    if (!d || !d->read) {
        klog("sfs: no block device");
        return FS_ENODEV;
    }

    uint8_t buf[SFS_BLOCK_SIZE];
    if (d->read(d, SFS_LBA_BASE, SFS_SECTORS, buf)) {
        klog("sfs: cannot read superblock at LBA %u", SFS_LBA_BASE);
        return FS_EIO;
    }
    memcpy(&sb, buf, sizeof(sb));

    /* Магия и размер блока — свидетельство, что mkfs и ядро говорят
     * об одном формате. Всё остальное проверяем «заодно»: лучше упасть
     * здесь, чем читать мусор в таблице inode. */
    if (sb.magic != SFS_MAGIC) {
        klog("sfs: bad magic %08x (expected %08x)", sb.magic, SFS_MAGIC);
        return FS_EIO;
    }
    if (sb.block_size != SFS_BLOCK_SIZE || sb.version != SFS_VERSION) {
        klog("sfs: unsupported format (bs=%u ver=%u)",
             sb.block_size, sb.version);
        return FS_EIO;
    }
    if (sb.inode_table_off >= sb.total_blocks ||
        sb.data_off >= sb.total_blocks ||
        sb.root_ino == 0 || sb.root_ino >= sb.total_inodes) {
        klog("sfs: corrupt superblock");
        return FS_EIO;
    }

    dev = d;
    mounted = 1;
    klog("sfs: mounted on %s, %u blocks, %u inodes, %u free",
         d->name, sb.total_blocks, sb.total_inodes, sb.free_blocks);
    return FS_OK;
}

int sfs_is_mounted(void)
{
    return mounted;
}

const struct sfs_super *sfs_sb(void)
{
    return &sb;
}

/* --- inode ----------------------------------------------------------------- */

int sfs_read_inode(uint32_t ino, struct sfs_inode *out)
{
    if (!mounted)
        return FS_ENODEV;
    if (ino == 0 || ino >= sb.total_inodes)
        return FS_ENOENT;                 /* 0 — «невалиден», за пределами */

    /* Таблица inode — непрерывная область блоков; в блоке по 16 записей
     * (1024 / 64). byte_off считаем от НАЧАЛА таблицы. */
    uint32_t byte_off = ino * SFS_INODE_SIZE;
    uint32_t tbl_blk  = byte_off / SFS_BLOCK_SIZE;
    uint32_t in_blk   = byte_off % SFS_BLOCK_SIZE;

    uint8_t buf[SFS_BLOCK_SIZE];
    int r = sfs_read_block(sb.inode_table_off + tbl_blk, buf);
    if (r != FS_OK)
        return r;
    memcpy(out, buf + in_blk, sizeof(*out));
    return FS_OK;
}

/* --- данные файла ---------------------------------------------------------- */

int sfs_read_file_block(const struct sfs_inode *inode, uint32_t index,
                        void *buf)
{
    if (!mounted)
        return FS_ENODEV;

    uint32_t phys = 0;
    if (index < SFS_DIRECT) {
        phys = inode->block[index];
    } else {
        /* Косвенный уровень: inode.indirect указывает на блок из
         * массива uint32_t (256 штук в блоке 1024 Б). */
        uint32_t ind = index - SFS_DIRECT;
        if (!inode->indirect || ind >= SFS_BLOCK_SIZE / 4)
            return FS_EIO;                /* за пределами максимального файла */
        uint8_t tbl[SFS_BLOCK_SIZE];
        int r = sfs_read_block(inode->indirect, tbl);
        if (r != FS_OK)
            return r;
        memcpy(&phys, tbl + ind * 4, sizeof(phys));
    }

    if (phys == 0 || phys >= sb.total_blocks)
        return FS_EIO;                    /* пустой блок = повреждение ФС */
    return sfs_read_block(phys, buf);
}

/* --- запись (Этап 9) ------------------------------------------------------- */

/* Обратный sfs_read_block: физический блок → секторы диска.
 * Нулевой код блочного слоя = успех; -EROFS (CD, носитель только для
 * чтения) несёт свой код наружу — иначе шелл показал бы невнятное
 * «Input/output error» вместо «Read-only file system». */
static int sfs_write_block(uint32_t bno, const void *buf)
{
    int rc;

    if (bno >= sb.total_blocks)
        return FS_EIO;
    if (!dev || !dev->write)
        return FS_ENODEV;                 /* диск научился писать? Этап 9... */
    rc = dev->write(dev, SFS_LBA_BASE + bno * SFS_SECTORS,
                    SFS_SECTORS, buf);
    if (rc == -EROFS)                     /* только чтение (CD) → EROFS     */
        return FS_EROFS;
    return rc ? FS_EIO : FS_OK;
}

/* Нулевой блок для «обнуления» при аллокации. static — чтобы не занимать
 * килобайт стека ядерной задачи (всего 8 КиБ на задачу). Нулевой init =
 * лежит в .bss и всегда читается как нули. */
static const uint8_t zero_block[SFS_BLOCK_SIZE];

/* --- битмапы: один бит = одно состояние места ------------------------------ */

/* Прочитать бит `bit` битмапы, лежащей в блоке `base` (номер блока).
 * Битмапа может занимать несколько блоков — индекс считаем «в байтах
 * от начала»: byte = bit/8 → блок = base + byte/1024. */
static int bitmap_get(uint32_t base, uint32_t bit, int *out)
{
    uint8_t buf[SFS_BLOCK_SIZE];
    uint32_t byte = bit / 8;
    int r = sfs_read_block(base + byte / SFS_BLOCK_SIZE, buf);
    if (r != FS_OK)
        return r;
    *out = (buf[byte % SFS_BLOCK_SIZE] >> (bit % 8)) & 1;
    return FS_OK;
}

/* Установить бит (read-modify-write блока битмапы — кэша нет). */
static int bitmap_set(uint32_t base, uint32_t bit, int value)
{
    uint8_t buf[SFS_BLOCK_SIZE];
    uint32_t byte = bit / 8;
    int r = sfs_read_block(base + byte / SFS_BLOCK_SIZE, buf);
    if (r != FS_OK)
        return r;
    if (value)
        buf[byte % SFS_BLOCK_SIZE] |=  (uint8_t)(1u << (bit % 8));
    else
        buf[byte % SFS_BLOCK_SIZE] &= (uint8_t)~(1u << (bit % 8));
    return sfs_write_block(base + byte / SFS_BLOCK_SIZE, buf);
}

/* Первый свободный бит, начиная с `from` — общий примитив аллокации
 * блоков и inode (структура битмап одинаковая). Результат: 0 и *out —
 * найден, FS_ENOSPC — свободных нет, <0 — ошибка диска. */
static int bitmap_find_free(uint32_t base, uint32_t from, uint32_t limit,
                            uint32_t *out)
{
    for (uint32_t i = from; i < limit; i++) {
        int used, r = bitmap_get(base, i, &used);
        if (r != FS_OK)
            return r;
        if (!used) {
            *out = i;
            return FS_OK;
        }
    }
    return FS_ENOSPC;
}

int sfs_alloc_block(uint32_t *bno_out)
{
    if (!mounted)
        return FS_ENODEV;
    /* Ищем от data_off: суперблок/битмапы/таблица inode заняты по
     * построению (mkfs помечает их), но «для верности» не ползём туда. */
    uint32_t b;
    int r = bitmap_find_free(sb.block_bitmap_off, sb.data_off,
                             sb.total_blocks, &b);
    if (r != FS_OK)
        return r;
    r = bitmap_set(sb.block_bitmap_off, b, 1);
    if (r != FS_OK)
        return r;
    /* Обнуляем: прошлые данные не должны «светиться» новому владельцу —
     * каталоги читают «пустые» слоты как нули, а частичная запись в новый
     * файл не должна обнаруживать чужие байты. */
    r = sfs_write_block(b, zero_block);
    if (r != FS_OK)
        return r;
    *bno_out = b;
    return FS_OK;
}

int sfs_free_block(uint32_t bno)
{
    if (!mounted)
        return FS_ENODEV;
    if (bno < sb.data_off || bno >= sb.total_blocks)
        return FS_EIO;
    /* Физически не затираем — обнуляется при следующей аллокации. */
    return bitmap_set(sb.block_bitmap_off, bno, 0);
}

int sfs_alloc_inode(uint32_t *ino_out)
{
    if (!mounted)
        return FS_ENODEV;
    uint32_t ino;
    int r = bitmap_find_free(sb.inode_bitmap_off, 1, sb.total_inodes, &ino);
    if (r != FS_OK)
        return r;
    r = bitmap_set(sb.inode_bitmap_off, ino, 1);
    if (r != FS_OK)
        return r;
    /* Пишем «чистый» inode сразу: старые mode/размер/блоки не должны
     * просочиться в новый файл, даже если дальше что-то упадёт. */
    struct sfs_inode fresh;
    memset(&fresh, 0, sizeof(fresh));
    r = sfs_write_inode(ino, &fresh);
    if (r != FS_OK)
        return r;
    *ino_out = ino;
    return FS_OK;
}

int sfs_free_inode(uint32_t ino)
{
    if (!mounted)
        return FS_ENODEV;
    if (ino == 0 || ino >= sb.total_inodes)
        return FS_EIO;
    /* Содержимое inode затирать не нужно: аллокатор занулит его перед
     * выдачей, а битмапа уже не даёт прочитать его «по-старому». */
    return bitmap_set(sb.inode_bitmap_off, ino, 0);
}

int sfs_write_inode(uint32_t ino, const struct sfs_inode *in)
{
    if (!mounted)
        return FS_ENODEV;
    if (ino == 0 || ino >= sb.total_inodes)
        return FS_EIO;

    uint32_t byte_off = ino * SFS_INODE_SIZE;
    uint32_t tbl_blk  = byte_off / SFS_BLOCK_SIZE;
    uint32_t in_blk   = byte_off % SFS_BLOCK_SIZE;

    uint8_t buf[SFS_BLOCK_SIZE];
    int r = sfs_read_block(sb.inode_table_off + tbl_blk, buf);
    if (r != FS_OK)
        return r;
    memcpy(buf + in_blk, in, sizeof(*in));   /* 64 байта в блоке из 16 */
    return sfs_write_block(sb.inode_table_off + tbl_blk, buf);
}

int sfs_write_file_block(struct sfs_inode *inode, uint32_t index,
                         const void *buf)
{
    if (!mounted)
        return FS_ENODEV;

    uint32_t phys = 0;
    if (index < SFS_DIRECT) {
        if (inode->block[index] == 0) {         /* дырка — аллоцируем */
            uint32_t nb;
            int r = sfs_alloc_block(&nb);
            if (r != FS_OK)
                return r;
            inode->block[index] = nb;
            /* SIMPLIFIED: при сбое самой записи только что выделенный
             * блок не возвращается в битмапу (однопользовательский
             * образ; отказ диска — и так фатален). */
        }
        phys = inode->block[index];
    } else {
        uint32_t ind = index - SFS_DIRECT;
        if (ind >= SFS_BLOCK_SIZE / 4)
            return FS_EFBIG;                /* 12 прямых + 256 косвенных */
        if (inode->indirect == 0) {
            uint32_t nb;
            int r = sfs_alloc_block(&nb);   /* блок уже нулевой: указатели = 0 */
            if (r != FS_OK)
                return r;
            inode->indirect = nb;
        }
        uint8_t tbl[SFS_BLOCK_SIZE];
        int r = sfs_read_block(inode->indirect, tbl);
        if (r != FS_OK)
            return r;
        memcpy(&phys, tbl + ind * 4, sizeof(phys));
        if (phys == 0) {
            uint32_t nb;
            r = sfs_alloc_block(&nb);
            if (r != FS_OK)
                return r;
            phys = nb;
            memcpy(tbl + ind * 4, &phys, sizeof(phys));
            r = sfs_write_block(inode->indirect, tbl);
            if (r != FS_OK)
                return r;
        }
    }
    return sfs_write_block(phys, buf);
}

int sfs_truncate_inode(struct sfs_inode *inode)
{
    if (!mounted)
        return FS_ENODEV;

    for (int i = 0; i < SFS_DIRECT; i++) {
        if (inode->block[i]) {
            int r = sfs_free_block(inode->block[i]);
            if (r != FS_OK)
                return r;
            inode->block[i] = 0;
        }
    }
    if (inode->indirect) {
        uint8_t tbl[SFS_BLOCK_SIZE];
        int r = sfs_read_block(inode->indirect, tbl);
        if (r != FS_OK)
            return r;
        for (uint32_t i = 0; i < SFS_BLOCK_SIZE / 4; i++) {
            uint32_t phys;
            memcpy(&phys, tbl + i * 4, sizeof(phys));
            if (phys && (r = sfs_free_block(phys)) != FS_OK)
                return r;
        }
        r = sfs_free_block(inode->indirect);
        if (r != FS_OK)
            return r;
        inode->indirect = 0;
    }
    return FS_OK;
}
