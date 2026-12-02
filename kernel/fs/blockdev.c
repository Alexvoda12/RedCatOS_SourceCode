/* blockdev.c — блочный слой поверх ATA.
 *
 * Единственная хитрость (до live-режима): ata_read_sectors принимает count
 * как uint8_t (одна команда READ SECTORS читает ≤ 255 секторов — ограничение
 * команды, не наше). Здесь это скрыто за общим интерфейсом: вызывающий может
 * просить сколько угодно.
 *
 * Вторая хитрость (live-режим, docs §12.17): когда включена persistence,
 * ФС должна видеть ОДИН склеенный диск: чистые блоки — с CD (образ), * изменённые — с диска, а запись всегда идёт на диск. Точка склейки — именно
 * этот файл: SFS и VFS ничего не знают про два носителя, им всё равно,
 * откуда пришли 512 байт. Переключение слота между секторами дешёвое
 * (ata_use_slot — без повторного IDENTIFY).
 */
#include "blockdev.h"
#include "ata.h"
#include "persist.h"
#include "syscall.h"                    /* -EROFS: запись за границей образа */

static int ata0_read(struct block_dev *self, uint32_t lba, uint32_t count,
                     void *buf)
{
    (void)self;
    uint8_t *p = (uint8_t *)buf;

    if (!persist_on()) {
        /* Обычный путь (корень на диске либо чистое чтение с CD): всё
         * лежит на активном слоте, менять нечего. */
        while (count > 0) {
            uint8_t n = (count > 255) ? 255 : (uint8_t)count;
            if (ata_read_sectors(lba, n, p) != 0)
                return -1;
            lba += n;
            p += (uint32_t)n * 512;
            count -= n;
        }
        return 0;
    }

    /* Live-режим: режем запрос на участки с одинаковым происхождением.
     * Обычно участок один — «всё чисто, читаем с CD» — и переключение
     * слота происходит один раз на вызов. Изменённый сектор лежит в
     * теневой области диска (LBA диска = IMG + LBA образа). */
    while (count > 0) {
        int dirty = persist_dirty(lba);
        uint32_t run = 1;
        while (run < count && persist_dirty(lba + run) == dirty)
            run++;

        if (ata_use_slot((int)(dirty ? persist_ovl_slot()
                                     : persist_base_slot())) != 0)
            return -1;
        for (uint32_t done = 0; done < run; ) {
            uint8_t n = (run - done > 255) ? 255 : (uint8_t)(run - done);
            /* Тень — за границей образа: сам образ на диске остаётся
             * нетронутым (см. схему в persist.h). */
            uint32_t src = dirty ? persist_image() + lba + done : lba + done;
            if (ata_read_sectors(src, n, p + (size_t)done * 512) != 0)
                return -1;
            done += n;
        }
        lba += run;
        p += (size_t)run * 512;
        count -= run;
    }
    return 0;
}

/* Запись зеркалит ata0_read: режем запрос на куски ≤ 255 секторов —
 * ограничение команды WRITE SECTORS, как и READ SECTORS. Код ошибки
 * пробрасывается как есть: так слой SFS отличает «диск писать не даёт»
 * (CD → -EROFS → «Read-only file system») от обычной ошибки ввода-вывода. */
static int ata0_write(struct block_dev *self, uint32_t lba, uint32_t count,
                      const void *buf)
{
    (void)self;
    const uint8_t *p = (const uint8_t *)buf;

    if (!persist_on()) {
        while (count > 0) {
            uint8_t n = (count > 255) ? 255 : (uint8_t)count;
            int rc = ata_write_sectors(lba, n, p);
            if (rc != 0)
                return rc;
            lba += n;
            p += (uint32_t)n * 512;
            count -= n;
        }
        return 0;
    }

    /* Live-режим: образ CD неизменяем, а за его пределами лежит теневая
     * область и карта — туда ФС не должна писать (она и не пишет:
     * sfs_write_block сама режет по total_blocks). */
    if (lba + count > persist_image())
        return -EROFS;

    if (ata_use_slot((int)persist_ovl_slot()) != 0)
        return -1;
    for (uint32_t done = 0; done < count; ) {
        uint8_t n = (count - done > 255) ? 255 : (uint8_t)(count - done);
        /* Сектор уезжает в тень (IMG + LBA): область [0, IMG) на диске
         * остаётся пустой, чтобы диск нельзя было принять за том SFS. */
        if (ata_write_sectors(persist_image() + lba + done, n,
                              p + (size_t)done * 512) != 0)
            return -1;
        /* Данные уже на диске — теперь можно пометить блок изменённым и
         * сбросить карту (порядок важен: сначала содержимое, потом бит). */
        persist_mark(lba + done, n);
        done += n;
    }
    return 0;
}

/* Этап 9: write разрешён — SFS пишет метаданные и данные через него.
 * Live-режим добавляет сюда же оверлей (docs §12.17). */
struct block_dev bdev_ata0 = { "ata0", ata0_read, ata0_write };
