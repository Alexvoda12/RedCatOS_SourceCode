/* blockdev.h — блочный слой: «диск» как набор секторов.
 *
 * Зачем нужен отдельный слой между ФС и ATA: файловой системе всё равно,
 * откуда пришли блоки. Сегодня за `read` стоит ata_read_sectors (PIO),
 * завтра — RAM-диск для тестов или AHCI, — а код SFS/VFS не меняется.
 * Это тот же принцип «полиморфизм через таблицу указателей», который
 * ядро Linux называет block_device_operations.
 *
 * Примечание про LBA: адрес ВСЕГДА абсолютный (сектор диска). SFS сам
 * прибавляет свой базовый сектор (2048) — блочный слой ничего не знает
 * о геометрии ФС.
 */
#ifndef REDCATOS_BLOCKDEV_H
#define REDCATOS_BLOCKDEV_H

#include "types.h"

struct block_dev {
    const char *name;                               /* "ata0" */
    /* 0 — успех, -1 — ошибка/таймаут. count — число секторов 512 Б. */
    int (*read)(struct block_dev *self, uint32_t lba, uint32_t count,
                void *buf);
    /* Запись подключена на Этапе 9 (ata_write_sectors → vfs_write → SFS). */
    int (*write)(struct block_dev *self, uint32_t lba, uint32_t count,
                 const void *buf);
};

/* Первичный канал ATA master — единственный диск в системе (Этап 5). */
extern struct block_dev bdev_ata0;

#endif /* REDCATOS_BLOCKDEV_H */
