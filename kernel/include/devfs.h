/* devfs.h — /dev: виртуальные символьные устройства (ФС без диска).
 *
 * ЗАЧЕМ. `/dev/null` — не украшение, а каноничный Unix-идиом: у настоящего
 * curl самая частая команда выглядит как `curl -sf -o /dev/null URL`, и
 * без /dev она падала с «(23) Failed writing output» — открытия файла
 * просто не существовало. Раньше у нас был НИКАКОЙ /dev (пометка
 * SIMPLIFIED в syscall.c), и это была честная дыра, а не решение.
 *
 * КАК УСТРОЕНО. Это ВТОРАЯ точка монтирования в VFS (первая — /proc,
 * Этап 11): выбор ФС определяется по пути, а не по наличию диска —
 * тот же приём, тот же файл vfs.c, тот же контракт «lookup/readdir/read».
 * Отличие от /proc в одном: устройства ПИШУТСЯ (в /dev/null — просто
 * выбрасываются), поэтому у inode появилось второе поле `df` рядом с
 * `pf`: read-only рендерер и writable устройство — разные вещи, и
 * подменять одно другим нельзя (иначе /proc стал бы записываемым).
 *
 * Что здесь есть:
 *   /dev/null  читать — всегда EOF (0 байт), писать — молча принять;
 *   /dev/zero  читать — нули сколько угодно, писать — молча принять.
 *
 * SIMPLIFIED: это НЕ настоящий символьный драйвер (нет таблицы major:
 * minor, нет operations-таблици на inode, нет devtmpfs и mknod) — два
 * статических узла, потому что системным вызовам нужен ровно один
 * эффект: «прочитать конец / запись в пустоту». TODO: mknod + нулевой
 * канал/случайные числа, когда появится свой драйвер-источник.
 */
#ifndef REDCATOS_DEVFS_H
#define REDCATOS_DEVFS_H

#include "types.h"

struct vfs_inode;

/* Один узел /dev. mode — S_IFCHR | права: тип обязан быть в inode, иначе
 * ls -l показал бы обычный файл, а S_ISCHR() в stat'е сломал бы судьбу
 * утилит, отличающих устройства от файлов.
 * ready (Этап 27) — опрос для SYS_POLL: NULL означает «всегда готов»
 * (/dev/null, /dev/zero — читать можно сразу), мышь отвечает сама. */
struct devfs_node {
    const char *name;                       /* "null", "zero", "mouse"      */
    uint16_t    mode;                       /* S_IFCHR | 0666              */
    int       (*read)(uint32_t off, void *buf, uint32_t len);
    int       (*write)(const void *buf, uint32_t len);
    int       (*ready)(void);               /* готов к read? 0 = нет        */
};

/* Путь — точка монтирования /dev? ("/dev" или "/dev/..."). */
int devfs_is(const char *path);

/* Заполнить *out для пути, который devfs_is уже принял: 0 — ок,
 * <0 — код ошибки FS_* (например, /dev/null/x — вложенности нет). */
int devfs_lookup(const char *path, struct vfs_inode *out);

/* Перечисление корня /dev: 0 — запись выдана, -1 — конец каталога. */
int devfs_readdir(uint32_t *index, char *name_out, uint32_t *ino_out,
                  uint16_t *mode_out);

/* Чтение с позиции (0 — конец, <0 — FS_*). Запись: возвращает число
 * принятых байт — для нас это всегда весь буфер, мы его выбрасываем. */
int devfs_read(const struct vfs_inode *ino, uint32_t off, void *buf,
               uint32_t len);
int devfs_write(const struct vfs_inode *ino, const void *buf, uint32_t len);

#endif /* REDCATOS_DEVFS_H */
