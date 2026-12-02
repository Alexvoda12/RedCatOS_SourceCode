/* devfs.c — /dev: две записи, ноль диска (вторая точка монтирования).
 *
 * Весь файл намеренно крохотный, и вся его «работа» — в трёх решениях:
 *
 *   1) НИКАКООГО ДИСКА И НИКАКОГО КЭША. Как и /proc, /dev не хранит
 *      содержимое: «данные» устройства — это его поведение (EOF или
 *      нули), поэтому читать его можно с любого offset сколько угодно.
 *
 *   2) ОТДЕЛЬНОЕ ПОЛЕ В INODE (df), А НЕ ПЕРЕИСПОЛЬЗОВАНИЕ pf.
 *      pf (procfs) — read-only рендерер: запись в него всегда EROFS, и
 *      это правильно для /proc. /dev/null обязан ПРИНИМАТЬ запись, а
 *      отдавать — ничего. Слить оба случая в один указатель значило бы
 *      сделать /proc записываемым (а это враньё про виртуальную ФС) или
 *      /dev/null read-only (и сломать `echo x > /dev/null`).
 *
 *   3) ПУТЬ РАЗБИРАЕТ VFS, А НЕ МЫ. Сюда приходит уже «наш» кусок —
 *      как в procfs_lookup: сюда попадают только /dev и /dev/<имя>.
 *
 * SIMPLIFIED: major:minor нет, mknod нет, поэтому inode-номера наши,
 * синтетические (как в /proc): в st_ino важен лишь смысл «разные файлы —
 * разные номера», а не совпадение с Linux.
 */
#include "devfs.h"
#include "vfs.h"
#include "stat.h"      /* S_IFCHR/S_IFDIR/S_ISUID — тип и права            */
#include "string.h"
#include "mouse.h"     /* /dev/mouse — очередь событий (Этап 27)          */
#include "task.h"      /* killed/TASK_EXIT_INTERRUPTED: блокирующее чтение */

/* --- поведение устройств -------------------------------------------------- */

/* /dev/null: чтение — всегда конец. Так честно: «прочитать из пустоты»
 * не ошибка и не данные, а ровно то, что ждёт wc/curl перед закрытием. */
static int null_read(uint32_t off, void *buf, uint32_t len)
{
    (void)off; (void)buf; (void)len;
    return 0;
}

/* Пишем в /dev/null — байты принимаются и выбрасываются. Возвращаем ПОЛНУЮ
 * длину, а не 0: write()==0 у POSIX означает «ничего не записано», и
 * write_all в curl завернул бы это в ошибку (23) — то самое сообщение,
 * ради избавления от которого мы всё и затеяли. */
static int null_write(const void *buf, uint32_t len)
{
    (void)buf;
    return (int)len;
}

/* /dev/zero: читать сколько угодно нулей с любой позиции — offset
 * намеренно игнорируется, у нулей нет ни начала, ни конца. */
static int zero_read(uint32_t off, void *buf, uint32_t len)
{
    (void)off;
    memset(buf, 0, len);
    return (int)len;
}

/* /dev/mouse (Этап 27): отдать события мыши структурами struct mouse_ev
 * (ABI — зеркало libc/include/mouse.h). Чтение БЛОКИРУЕТСЯ, пока в
 * очереди пусто — модель «пулл» та же, что у tty_readc: спим на hlt,
 * IRQ12 кладёт событие и CPU просыпается. Ctrl+C убивает читателя
 * по-настоящему (killed → task_exit), иначе GUI висел бы вечно. */
static int mouse_dev_read(uint32_t off, void *buf, uint32_t len)
{
    struct task *self = task_current();
    int max = (int)(len / sizeof(struct mouse_ev));
    int n;

    (void)off;
    if (max <= 0)
        return 0;

    while ((n = mouse_read_ev((struct mouse_ev *)buf, max)) == 0) {
        if (self && self->killed)
            task_exit(TASK_EXIT_INTERRUPTED);
        __asm__ volatile("sti; hlt");
        /* Уступить CPU, если кому-то есть что делать (главный баг
         * Этапа 27): этот цикл спит в КОЛЬЦЕ 0, а квант (sched_timer)
         * переключает только кадры из кольца 3 — без явного schedule()
         * «спящий» читатель держал бы процессор и вся ОС останавливалась
         * (терминальный sh никогда не получил бы CPU). Как у idle task 0:
         * каждый IRQ перепроверяет состояние и отдаёт CPU приготовшейся. */
        if (sched_any_ready())
            schedule();
    }
    return n * (int)sizeof(struct mouse_ev);
}

/* --- таблица узлов --------------------------------------------------------- */

static const struct devfs_node dev_null = {
    "null", S_IFCHR | 0666, null_read, null_write, NULL,
};
static const struct devfs_node dev_zero = {
    "zero", S_IFCHR | 0666, zero_read, null_write, NULL,
};
/* Готовность для SYS_POLL: mouse_pending > 0 → можно читать без блокировки
 * (именно так GUI и опрашивает мышь — см. sys_poll в syscall.c). */
static const struct devfs_node dev_mouse = {
    "mouse", S_IFCHR | 0666, mouse_dev_read, NULL, mouse_pending,
};

static const struct devfs_node *const dev_nodes[] = {
    &dev_null, &dev_zero, &dev_mouse,
};
#define DEV_NODES_N ((uint32_t)(sizeof(dev_nodes) / sizeof(dev_nodes[0])))

/* Синтетические inode (см. шапку): 0x200 — сам каталог, дальше узлы.
 * Диапазон не пересекается с /proc (там 0x100..) и с диском (< 1024). */
#define DEV_INO_DIR  0x200u
#define DEV_INO_BASE 0x201u

/* --- публичный интерфейс --------------------------------------------------- */

int devfs_is(const char *path)
{
    if (!path || path[0] != '/')
        return 0;
    if (strcmp(path, "/dev") == 0)
        return 1;
    return strncmp(path, "/dev/", 5) == 0;
}

/* Общий конструктор inode: SFS-поля (mode/uid/links) заполняем сами —
 * диска здесь нет, а stat и getdents их спросят. pf обязан быть NULL:
 * нулевой указатель, а не мусор, иначе обычный файл превратился бы в
 * чужой рендерер (та же ловушка, что описана в vfs_lookup). */
static void dev_fill(struct vfs_inode *out, const struct devfs_node *n,
                     uint32_t ino, int is_dir)
{
    memset(&out->raw, 0, sizeof(out->raw));
    out->ino      = ino;
    out->raw.mode = n->mode;
    out->raw.uid  = 0;                  /* /dev «принадлежит root»          */
    out->raw.links = is_dir ? 2 : 1;
    out->raw.size = 0;                  /* размер у устройства не определён */
    out->pf       = NULL;
    out->proc_pid = 0;
    out->df       = n;
}

int devfs_lookup(const char *path, struct vfs_inode *out)
{
    const char *name = strcmp(path, "/dev") == 0 ? "" : path + 5;

    while (*name == '/')                 /* "/dev//null" == "/dev/null"     */
        name++;

    if (!*name) {                        /* сам каталог /dev                */
        static const struct devfs_node dev_root = { "", S_IFDIR | 0755,
                                                    NULL, NULL, NULL };
        dev_fill(out, &dev_root, DEV_INO_DIR, 1);
        return FS_OK;
    }
    if (strchr(name, '/'))               /* вложенности у нас нет           */
        return FS_ENOENT;

    for (uint32_t i = 0; i < DEV_NODES_N; i++)
        if (strcmp(name, dev_nodes[i]->name) == 0) {
            dev_fill(out, dev_nodes[i], DEV_INO_BASE + i, 0);
            return FS_OK;
        }
    return FS_ENOENT;                    /* /dev/typo — честный ENOENT      */
}

int devfs_readdir(uint32_t *index, char *name_out, uint32_t *ino_out,
                  uint16_t *mode_out)
{
    uint32_t i = *index;

    if (i >= DEV_NODES_N)
        return -1;                       /* конец каталога — не ошибка      */

    if (name_out)
        strcpy(name_out, dev_nodes[i]->name);
    if (ino_out)
        *ino_out = DEV_INO_BASE + i;
    if (mode_out)
        *mode_out = dev_nodes[i]->mode;  /* S_IFCHR — d_type в getdents     */
    *index = i + 1;
    return 0;
}

int devfs_read(const struct vfs_inode *ino, uint32_t off, void *buf,
               uint32_t len)
{
    if (!ino->df || !ino->df->read)
        return FS_EISDIR;                /* каталог читать как файл нельзя  */
    return ino->df->read(off, buf, len);
}

int devfs_write(const struct vfs_inode *ino, const void *buf, uint32_t len)
{
    if (!ino->df || !ino->df->write)
        return FS_EROFS;                 /* /dev сам по себе записываемым не бывает */
    return ino->df->write(buf, len);
}
