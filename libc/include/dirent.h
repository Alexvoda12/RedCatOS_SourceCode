/* dirent.h — формат каталога для getdents (Этап 8).
 *
 * Это struct linux_dirent из i386 Linux — ABI, который ядро обязано
 * отдавать в точности (kernel/proc/syscall.c, там же зеркало структуры).
 * Выбрали Linux-формат вместо своего «последовательно»: номер 141 в
 * EAX, строение записи и даже выравнивание d_reclen по 4 (= sizeof(long)
 * на i386) совпадают с настоящим Linux — сверяйтесь с книжкой/strace.
 *
 * Строка записей кладётся в буфер одною махиной:
 *
 *   +0   d_ino     (4)  inode записи;
 *   +4   d_off     (4)  курсор ПОСЛЕ записи (для продолжения);
 *   +8   d_reclen  (2)  длина ЗАПИСИ целиком, кратна 4;
 *   +10  d_name    (..) NUL-имя;
 *   ..   [pad]          выравнивание до d_reclen;
 *   последний байт      d_type: DT_DIR / DT_REG.
 *
 * d_type «хвостом» — исторический приём Linux: парсеру хватает знать
 * d_reclen, чтобы прыгнуть к следующей записи, а тип он читает D_TYPE.
 */
#ifndef EDU_DIRENT_H
#define EDU_DIRENT_H

#include "stdint.h"

struct linux_dirent {
    uint32_t d_ino;
    int32_t  d_off;
    uint16_t d_reclen;
    char     d_name[];      /* гибкий массив: NUL-имя + pad + d_type     */
};

/* Тип из POSIX.1 (DT_UNKNOWN = 0 — если ядро не смогло определить). */
#define DT_UNKNOWN 0
#define DT_DIR     4
#define DT_REG     8

/* d_type живёт в ПОСЛЕДНЕМ байте записи (см. схему выше). */
#define D_TYPE(d) (*(const char *)((const char *)(d) + (d)->d_reclen - 1))

#endif /* EDU_DIRENT_H */
