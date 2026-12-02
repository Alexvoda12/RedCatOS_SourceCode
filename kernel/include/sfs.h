/* sfs.h — SFS (Simple File System): свой формат на диске + низкоуровневый
 * доступ.
 *
 * ФОРМАТ = КОНТРАКТ между tools/mkfs.py (пишет на хосте) и этой стороной
 * (читает в ядре). Порядок и ширина полей обязаны совпадать байт-в-байт:
 * расхождение отловит проверка магии/размера блока в sfs_mount().
 *
 * Раскладка на диске (блоки по 1024 байта = 2 сектора):
 *
 *   [суперблок | битмапа inode | битмапа блоков | таблица inode | данные]
 *
 * Формат ext2-подобный: inode хранит номера блоков, каталог — просто
 * «файл из записей (имя, ino)». Почему не «один поток подряд»: нужны
 * удаление/перенос без перезаписи всего, chmod/uid и привычный граф
 * каталогов (см. docs §6.4).
 *
 * Ограничения (SIMPLIFIED, честно):
 *   · 12 прямых блоков + 1 косвенный (256 указателей) => файл ≤ 268 КиБ;
 *   · нет журналирования — при сбое в момент записи образ может
 *     рассинхронизироваться (для учебного образа допустимо).
 *
 * Запись (Этап 9): путь «echo x > file» доходит до диска через
 * blockdev.write → ata_write_sectors. Битмапы свободного места уже
 * писал mkfs.py — ядро лишь переворачивает биты по тем же правилам
 * (1 = занят, см. tools/mkfs.py).
 */
#ifndef REDCATOS_SFS_H
#define REDCATOS_SFS_H

#include "types.h"
#include "blockdev.h"
#include "stat.h"   /* S_IF-маски, S_IS* и struct stat: единый источник */

/* --- контракт: те же константы лежат в tools/mkfs.py ---------------------- */
#define SFS_MAGIC         0x31534653u   /* 'SFS1' (little-endian)          */
#define SFS_VERSION       1
#define SFS_BLOCK_SIZE    1024u         /* байт в блоке ФС (= 2 сектора)   */
#define SFS_SECTORS       (SFS_BLOCK_SIZE / 512u)
#define SFS_LBA_BASE      2048u         /* где ФС начинается на диске      */
#define SFS_NAME_MAX      27            /* +1 под '\0' в записи имени      */
#define SFS_DENTRY_SIZE   32            /* байт на запись каталога          */
#define SFS_INODE_SIZE    64            /* байт на inode                    */
#define SFS_DIRECT        12            /* прямых указателей в inode        */
#define SFS_ROOT_INO      1             /* inode 0 зарезервирован           */
#define SFS_MAX_INODES    1024

/* Тип файла и права (S_IFREG/S_IFDIR/S_ISDIR/...) живут в stat.h:
 * их же считывает stat(2), и иметь два разных определения — верный
 * способ однажды вывести `ls -l` по чужим битам. */

/* Коды ошибок ФС (негативные, как errno в libc). Живут здесь, а не в
 * vfs.h: их возвращает и нижний слой sfs.c — vfs.h лишь включает sfs.h. */
#define FS_OK        0
#define FS_ENOENT   (-2)     /* файла/каталога нет по пути      */
#define FS_EIO      (-5)     /* ошибка чтения с диска           */
#define FS_EBUSY    (-16)    /* rmdir("/") и подобное           */
#define FS_EEXIST   (-17)    /* O_EXCL: файл уже есть           */
#define FS_ENODEV   (-19)    /* ФС не смонтирована              */
#define FS_ENOTDIR  (-20)    /* компонент пути не каталог        */
#define FS_EISDIR   (-21)    /* писать/обрезать каталог нельзя   */
#define FS_EINVAL   (-22)    /* неправильный аргумент           */
#define FS_EFBIG    (-27)    /* файл > 268 КиБ (12+256 блоков)  */
#define FS_ENOSPC   (-28)    /* нет свободных блоков / inode    */
#define FS_ENAMETOOLONG (-36) /* компонент пути > 27 символов   */
#define FS_ENOTEMPTY (-39)   /* rmdir: каталог не пуст          */
#define FS_EROFS   (-30)    /* запись в read-only ФС (/proc — виртуальная) */

/* --- структуры «на диске» (packed: без них gcc добавит выравнивание) ----- */
struct sfs_super {
    uint32_t magic;
    uint32_t version;
    uint32_t block_size;
    uint32_t total_blocks;
    uint32_t total_inodes;
    uint32_t inode_bitmap_off;    /* номер блока */
    uint32_t block_bitmap_off;
    uint32_t inode_table_off;
    uint32_t data_off;
    uint32_t root_ino;
    uint32_t free_blocks;         /* информационно; источник истины — битмапы */
    uint32_t free_inodes;
    uint32_t fingerprint;         /* crc32 образа от mkfs.py: «какой это
                                   * SFS» — по нему persistence отличает
                                   * свой ISO от чужого (§12.17)          */
} PACKED;                         /* 52 байта */

struct sfs_inode {
    uint16_t mode;
    uint16_t uid;
    uint32_t size;
    uint32_t block[SFS_DIRECT];   /* физические номера блоков данных */
    uint32_t indirect;            /* блок с массивом указателей (0 = нет) */
    uint32_t links;               /* число ссылок (для dirs = 2 + подкаталогов) */
} PACKED;                         /* 64 байта */

struct sfs_dentry {
    char     name[SFS_NAME_MAX + 1];
    uint32_t ino;
} PACKED;                         /* 32 байта */

/* --- API ------------------------------------------------------------------ */
int sfs_mount(struct block_dev *dev);      /* 0 — смонтировано, <0 — ошибка */
int sfs_is_mounted(void);
const struct sfs_super *sfs_sb(void);

/* Прочитать inode по номеру. 0 — ок, <0 — невалидный номер/ошибка чтения. */
int sfs_read_inode(uint32_t ino, struct sfs_inode *out);

/* Прочитать логический блок файла (учитывает прямые и косвенные указатели).
 * 0 — ок, <0 — за пределами файла или ошибка. */
int sfs_read_file_block(const struct sfs_inode *inode, uint32_t index,
                        void *buf);

/* --- запись (Этап 9: путь «> файла» доходит до диска) ---------------------- */

/* Записать inode в таблицу (write-through: читаем блок таблицы, меняем
 * 64 байта, пишем обратно — кэша нет). 0 — ок, <0 — ошибка. */
int sfs_write_inode(uint32_t ino, const struct sfs_inode *in);

/* Записать логический блок файла. inode МУТИРУЕТ: если блок ещё не
 * выделен — он аллоцируется (и указатель записывается в inode), поэтому
 * после успеха вызывающий обязан сохранить inode через sfs_write_inode.
 * 0 — ок, <0 — ENOSPC/EFBIG/ошибка. */
int sfs_write_file_block(struct sfs_inode *inode, uint32_t index,
                         const void *buf);

/* Allocated/free блоков и inode — работа через битмапы (источник истины
 * свободного места; счётчики в суперблоке — информационные, их мы не
 * трогаем). Семантика бита: 1 = занят (как в tools/mkfs.py). */
int sfs_alloc_block(uint32_t *bno_out);   /* 0/ENOSPC; блок обнуляется   */
int sfs_free_block(uint32_t bno);
int sfs_alloc_inode(uint32_t *ino_out);   /* inode зануляется «с нуля»   */
int sfs_free_inode(uint32_t ino);

/* Освободить ВСЕ блоки данных inode и обнулить указатели (truncate до 0).
 * Размер НЕ трогает — это делает vfs_truncate. 0 — ок. */
int sfs_truncate_inode(struct sfs_inode *inode);

#endif /* REDCATOS_SFS_H */
