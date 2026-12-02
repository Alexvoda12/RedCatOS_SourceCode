/* stat.h — struct stat и биты типа файла (Этап 11).
 *
 * Это «ядро-определение» структуры, которую ядро ЗАПИСЫВАЕТ в user-память,
 * и битов типа, по которым оно определяет, каталог это или файл.
 *
 * ПОЧЕМУ ОПИСАНО ДВАЖДЫ. У ядра и libc нет общего каталога заголовков:
 * ядро собирается `-nostdinc -Ikernel/include`, user — с `-Ilibc/include`,
 * и это осознанно (никаких случайных хостовых заголовков ни у кого).
 * Поэтому зеркальный файл лежит в libc/include/stat.h — так же, как Linux
 * держит свой struct stat в arch/x86/include/uapi/asm/stat.h, а glibc —
 * в bits/struct_stat.h. Чтобы «два описания» не разъехались, В ОБОИХ
 * файлах стоит _Static_assert на размер: на i386 struct stat Linux ровно
 * 64 байта. Разъехался бы — перестало бы собираться, а не начало бы
 * отдавать «ls -l» мусор из чужих полей.
 *
 * Поля: st_dev/st_ino — «откуда запись», st_mode — тип (S_IF*) плюс 9 бит
 * прав, st_size — длина, st_blocks — занято на диске (всегда в блоках по
 * 512, как требует POSIX, даже если ФС работает с килобайтами).
 */
#ifndef REDCATOS_STAT_H
#define REDCATOS_STAT_H

#include "types.h"

/* --- тип файла в старших 4 битах mode -----------------------------------
 * В формате SFS отдельного поля «тип файла» нет — тип живёт именно здесь,
 * в mode. Младшие 9 бит — rwx для owner/group/other; маски ниже повторяют
 * POSIX S_IFMT, чтобы user-программы писали `S_ISDIR(mode)` как везде. */
#define S_IFMT   0xF000u
#define S_IFIFO  0x1000u         /* именованный канал / конец анонимного    */
#define S_IFCHR  0x2000u         /* символьное устройство (tty)             */
#define S_IFDIR  0x4000u
#define S_IFREG  0x8000u

#define S_ISDIR(m)  (((m) & S_IFMT) == S_IFDIR)
#define S_ISREG(m)  (((m) & S_IFMT) == S_IFREG)
#define S_ISCHR(m)  (((m) & S_IFMT) == S_IFCHR)
#define S_ISFIFO(m) (((m) & S_IFMT) == S_IFIFO)

/* Бит setuid (04000) в младших правах mode: exec такого файла подменяет
 * эффективный uid на владельца файла (§12.19). Отдельного поля в SFS не
 * требует — лежит в тех же 16 битах mode, куда mkfs.py кладёт и тип, и
 * rwx. SIMPLIFIED: sgid (02000) и sticky (01000) ядро не применяет —
 * групп и «липких» каталогов в ОС нет, констант в этом файле тоже. */
#define S_ISUID  0x0800u         /* 04000 */

/* Метаданные файла — i386 struct stat Linux, 64 байта.
 * Порядок полей не свободный: layout обязан бит-в-бит совпадать с
 * libc/include/stat.h (см. шапку). Все поля выровнены по-своему, поэтому
 * без упаковки sizeof и так ровно 64 — и это проверяет _Static_assert. */
struct stat {
    uint32_t st_dev;            /*  0: 1 = SFS на диске, 2 = /proc, 3 = ядро */
    uint32_t st_ino;            /*  4: номер inode в СВОЕЙ ФС               */
    uint16_t st_mode;           /*  8: тип (S_IF*) + 9 бит прав            */
    uint16_t st_nlink;          /* 10: число ссылок: у каталога 2 + подкат. */
    uint16_t st_uid;            /* 12: владелец (в SFS поле uid уже есть)  */
    uint16_t st_gid;            /* 14: группа — SIMPLIFIED: поля нет в SFS */
    uint32_t st_rdev;           /* 16: номер устройства; у нас всегда 0    */
    int32_t  st_size;           /* 20: размер в байтах                      */
    int32_t  st_blksize;        /* 24: «удобный» размер блока (1024)       */
    int32_t  st_blocks;         /* 28: занято блоками по 512 (POSIX)        */
    uint32_t st_atime;          /* 32..55: времена — SIMPLIFIED: SFS их    */
    uint32_t st_atime_nsec;     /*     не хранит, поэтому честные нули,    */
    uint32_t st_mtime;          /*     а не подделанные «даты». TODO: mtime */
    uint32_t st_mtime_nsec;     /*     в on-disk формате SFS.              */
    uint32_t st_ctime;
    uint32_t st_ctime_nsec;
    uint32_t __unused4;         /* 56: зарезервировано под будущее         */
    uint32_t __unused5;         /* 60                                      */
};

_Static_assert(sizeof(struct stat) == 64,
               "i386 struct stat обязан занимать 64 байта");

#endif /* REDCATOS_STAT_H */
