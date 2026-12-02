/* stat.h — метаданные файла для user-программ (Этап 11).
 *
 * ЗЕРКАЛО kernel/include/stat.h. Общего каталога заголовков у ядра и libc
 * нет намеренно (ядро: -nostdinc -Ikernel/include; user: -Ilibc/include),
 * поэтому структура описана здесь второй раз — ровно так, как Linux
 * держит своё ядро-видение в arch/x86/.../asm/stat.h, а glibc — своё в
 * bits/struct_stat.h.
 *
 * НАДЁЖНОСТЬ СВЯЗКИ. Просто «пусть совпадает» — не гарантия: оба файла
 * правят в разное время и на разные системы. Поэтому здесь стоят
 * _Static_assert на РАЗМЕР и на СМЕЩЕНИЯ ключевых полей: если кто-то
 * добавит поле в середину, сборка сломается сразу, а `ls -l` не начнёт
 * молча печатать uid в колонке «права».
 *
 * ЗАЧЕМ вообще stat, если есть getdents: getdents отдаёт имя и тип, а
 * для строки `ls -l` нужны ещё права, владелец и размер — их и даёт
 * stat(2). cp тоже предпочитает stat: определить каталог по S_ISDIR
 * дешевле и надёжнее, чем дёргать getdents и смотреть, не упал он с
 * ENOTDIR (так было до Этапа 11 — см. user/cp.c).
 */
#ifndef EDU_STAT_H
#define EDU_STAT_H

#include "stddef.h"                 /* offsetof — проверки раскладки ниже */

/* --- тип файла в старших 4 битах mode (POSIX S_IFMT) -------------------- */
#define S_IFMT   0xF000u
#define S_IFIFO  0x1000u         /* конец анонимного канала (пайпа)         */
#define S_IFCHR  0x2000u         /* символьное устройство (tty)             */
#define S_IFDIR  0x4000u
#define S_IFREG  0x8000u

#define S_ISDIR(m)  (((m) & S_IFMT) == S_IFDIR)
#define S_ISREG(m)  (((m) & S_IFMT) == S_IFREG)
#define S_ISCHR(m)  (((m) & S_IFMT) == S_IFCHR)
#define S_ISFIFO(m) (((m) & S_IFMT) == S_IFIFO)

/* Бит setuid (04000) — зеркало kernel/include/stat.h (см. шапку файла):
 * exec с этим битом подменяет эффективный uid на владельца (§12.19).
 * Нужен user-программам для отрисовки `ls -l` («-rwsr-xr-x») — ядро
 * применяет бит в task_execve. sgid/sticky не используются (нет групп). */
#define S_ISUID  0x0800u         /* 04000 */

/* Метаданные файла — 64 байта, раскладка i386 Linux (см. шапку). */
struct stat {
    unsigned int   st_dev;        /*  0: 1 = SFS, 2 = /proc, 3 = ядро      */
    unsigned int   st_ino;        /*  4: номер inode в своей ФС            */
    unsigned short st_mode;       /*  8: тип + 9 бит прав                  */
    unsigned short st_nlink;      /* 10: число ссылок                     */
    unsigned short st_uid;        /* 12: владелец                         */
    unsigned short st_gid;        /* 14: группа (SIMPLIFIED: всегда 0)     */
    unsigned int   st_rdev;       /* 16: для устройств; у нас 0           */
    int            st_size;       /* 20: размер в байтах                   */
    int            st_blksize;    /* 24: удобный размер блока             */
    int            st_blocks;     /* 28: занято блоками по 512 байт       */
    unsigned int   st_atime;      /* 32..55: времена — SIMPLIFIED: SFS    */
    unsigned int   st_atime_nsec; /*     их не хранит, поля честно 0;     */
    unsigned int   st_mtime;      /*     TODO — mtime в on-disk формате.   */
    unsigned int   st_mtime_nsec;
    unsigned int   st_ctime;
    unsigned int   st_ctime_nsec;
    unsigned int   __unused4;     /* 56                                    */
    unsigned int   __unused5;     /* 60                                    */
};

_Static_assert(sizeof(struct stat) == 64,
               "i386 struct stat обязан занимать 64 байта");
_Static_assert(offsetof(struct stat, st_mode) == 8 &&
               offsetof(struct stat, st_size) == 20 &&
               offsetof(struct stat, st_ctime) == 48,
               "раскладка struct stat разошлась с ядром (см. kernel/include/stat.h)");

/* stat(path): метаданные по пути. 0 — ok, <0 — код ошибки (-2 = нет файла).
 * fstat(fd): то же, но по уже открытому fd — работает и там, где путь
 * давно недоступен (файл переименовали) или его вообще нет: на конце
 * пайпа и на tty. Для них ядро отдаёт S_IFIFO и S_IFCHR соответственно —
 * так, как Linux. */
int stat(const char *path, struct stat *buf);
int fstat(int fd, struct stat *buf);

#endif /* EDU_STAT_H */
