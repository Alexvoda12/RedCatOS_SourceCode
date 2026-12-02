/* vfs.c — путь → inode → байты.
 *
 * Три операции, на которых держится вся «файловая» жизнь:
 *   vfs_lookup   — разобрать "/etc/passwd" на компоненты и пройти по ним,
 *                  как идут по каталогам: корень → ... → целевой inode;
 *   vfs_read     — читать файл с произвольной позиции (для cat/lseek);
 *   vfs_readdir  — «что внутри каталога» (для ls).
 *
 * Внимание на дизайн-решение: vfs_read сам режет запрос по границам
 * блоков. Вызывающий (cat) говорит «дай 10000 байт с offset 500» и не
 * знает, что это середина блока 0 и продолжение блока 1 — это
 * ответственность слоя, а не приложения. Ровно так работает VFS в Linux.
 */
#include "vfs.h"
#include "pipe.h"    /* pipe_release: последняя ссылка на конец пайпа */
#include "sock.h"    /* sock_release: закрытие сокета (Этап 13)       */
#include "kprintf.h"
#include "kpanic.h"
#include "heap.h"
#include "string.h"
#include "task.h"    /* инвариант ниже: pid и номер виновного fd */

/* Сколько записей каталога помещается в один блок: 1024 / 32 = 32. */
#define ENTRIES_PER_BLOCK (SFS_BLOCK_SIZE / SFS_DENTRY_SIZE)

/* --- низкоуровневая работа с каталогом ------------------------------------ */

/* Прочитать слот index из каталога dir. FS_OK — прочитан,
 * FS_ENOENT — за пределом каталога, FS_EIO — ошибка диска. */
static int dir_get_slot(const struct vfs_inode *dir, uint32_t index,
                        struct sfs_dentry *out)
{
    /* Виртуальные ФС — всегда read-only для КАТАЛОЖНЫХ операций, и это
     * верно для ОБОИХ точек монтирования: /proc (Этап 11) и /dev (второй
     * монтич). Сюда попадают mkdir/unlink/rmdir/rename на виртуальный
     * путь, и мы отвечаем EROFS — как на любой read-only ФС. Само чтение
     * каталога сюда не приходит: vfs_readdir проверяет pf/df раньше.
     * ВАЖНО: для /dev это не «устройство нельзя трогать» (запись в сам
     * узел /dev/null мы разрешаем), а «нельзя менять СОСТАВ каталога» —
     * mknod у нас нет, и добавить туда файл можно только здесь, в коде. */
    if (dir->pf || dir->df)
        return FS_EROFS;

    uint32_t bidx = index / ENTRIES_PER_BLOCK;
    uint32_t slot = index % ENTRIES_PER_BLOCK;

    /* Каталог — обычный файл: его размер = число_слотов * 32. */
    if ((index + 1) * SFS_DENTRY_SIZE > dir->raw.size)
        return FS_ENOENT;

    uint8_t buf[SFS_BLOCK_SIZE];
    int r = sfs_read_file_block(&dir->raw, bidx, buf);
    if (r != FS_OK)
        return r;
    memcpy(out, buf + slot * SFS_DENTRY_SIZE, sizeof(*out));
    out->name[SFS_NAME_MAX] = '\0';       /* страховка от мусора в имени */
    return FS_OK;
}

/* Имена без учёта регистра (Этап 20, docs §20.2): path_resolve отдаёт
 * запрос в нижнем регистре, а в каталоге имя хранится как писали —
 * «README» остаётся «README» (как в Windows: показывают сохранённый
 * регистр, а находят по любому). strcmp здесь обманул бы: заглавный
 * README в \bin перестал бы открываться. */
static int name_eq_ci(const char *a, const char *b)
{
    for (; *a && *b; a++, b++) {
        char ca = *a, cb = *b;
        if (ca >= 'A' && ca <= 'Z') ca += 32;
        if (cb >= 'A' && cb <= 'Z') cb += 32;
        if (ca != cb)
            return 0;
    }
    return !*a && !*b;
}

/* Найти имя в каталоге. FS_OK + *ino_out — найдено, FS_ENOENT — нет.
 * Номер слота нужен удалению (Этап 10): обнулить конкретный dentry,
 * а не «найти и удалить по имени». */
static int dir_find_slot(const struct vfs_inode *dir, const char *name,
                         uint32_t *idx_out, uint32_t *ino_out)
{
    for (uint32_t i = 0; ; i++) {
        struct sfs_dentry de;
        int r = dir_get_slot(dir, i, &de);
        if (r != FS_OK)
            return r;                     /* конец каталога или ошибка */
        if (de.ino != 0 && name_eq_ci(de.name, name)) {
            if (idx_out)
                *idx_out = i;
            if (ino_out)
                *ino_out = de.ino;
            return FS_OK;
        }
    }
}

static int dir_find(const struct vfs_inode *dir, const char *name,
                    uint32_t *ino_out)
{
    return dir_find_slot(dir, name, NULL, ino_out);
}

/* --- lookup ---------------------------------------------------------------- */

int vfs_lookup(const char *path, struct vfs_inode *out)
{
    if (!path || path[0] != '/')
        return FS_ENOENT;                 /* только абсолютные пути */

    /* Точка монтирования (Этап 11): путь /proc* обслуживает procfs, и в
     * SFS мы не идём ВООБЩЕ — иначе поиск «/proc» упёрся бы в корень
     * диска и честно вернул бы ENOENT. Проверяем раньше проверки
     * «ФС смонтирована»: виртуальной ФС диск не нужен. */
    if (procfs_is(path))
        return procfs_lookup(path, out);

    /* Вторая точка монтирования (см. devfs.h): /dev — те же «виртуальные»
     * inode'ы, но записываемые. Проверка стоит там же, где и /proc, — до
     * вопроса «смонтирована ли ФС на диске»: устройствам диск не нужен. */
    if (devfs_is(path))
        return devfs_lookup(path, out);

    if (!sfs_is_mounted())
        return FS_ENODEV;

    struct vfs_inode cur;
    if (sfs_read_inode(sfs_sb()->root_ino, &cur.raw) != FS_OK)
        return FS_EIO;
    cur.ino = sfs_sb()->root_ino;
    /* Поля виртуальных ФС обязаны быть инициализированы ЗДЕСЬ, а не
     * «где-то»: cur разъедется по открытым файлам и fork'ам, и мусорный
     * указатель в pf превратил бы обычный файл в чужой рендерер, а в df —
     * в чужое устройство. */
    cur.pf       = NULL;
    cur.proc_pid = 0;
    cur.df       = NULL;

    const char *p = path;
    while (*p) {
        while (*p == '/')                 /* "///a" == "/a" */
            p++;
        if (!*p)
            break;                        /* путь закончился (или '/'): корень */

        char comp[SFS_NAME_MAX + 1];
        size_t len = 0;
        while (*p && *p != '/') {
            if (len < SFS_NAME_MAX)
                comp[len++] = *p;
            p++;                          /* двигаемся ВСЕГДА, иначе
                                           * длинное имя зависнет в цикле */
        }
        comp[len] = '\0';

        if (!S_ISDIR(cur.raw.mode)) {
            /* Компонент-файл: "/etc/passwd/x" — passwd не каталог. */
            return FS_ENOTDIR;
        }
        uint32_t child;
        int r = dir_find(&cur, comp, &child);
        if (r != FS_OK)
            return r;
        if (sfs_read_inode(child, &cur.raw) != FS_OK)
            return FS_EIO;
        cur.ino = child;
    }

    *out = cur;
    return FS_OK;
}

/* --- чтение ---------------------------------------------------------------- */

int vfs_read(const struct vfs_inode *inode, uint32_t off, void *buf,
             uint32_t len)
{
    /* /proc (Этап 11): содержимое не на диске, а в самом inode — см.
     * procfs_read. Ни проверка sfs_is_mounted, ни raw.size нас не касаются:
     * у виртуального файла размер известен только после рендера. */
    if (inode->pf)
        return procfs_read(inode, off, buf, len);

    /* /dev (вторая точка монтирования): содержимое — это поведение
     * устройства, а не байты на диске (null → EOF, zero → нули). */
    if (inode->df)
        return devfs_read(inode, off, buf, len);

    if (!sfs_is_mounted())
        return FS_ENODEV;
    if (off >= inode->raw.size)
        return 0;                         /* читаем «за концом» → 0 байт */
    if (len > inode->raw.size - off)
        len = inode->raw.size - off;      /* не выходим за конец файла */

    uint8_t blk[SFS_BLOCK_SIZE];
    uint8_t *dst = (uint8_t *)buf;
    uint32_t done = 0;

    while (done < len) {
        uint32_t pos  = off + done;
        uint32_t bidx = pos / SFS_BLOCK_SIZE;
        uint32_t boff = pos % SFS_BLOCK_SIZE;

        int r = sfs_read_file_block(&inode->raw, bidx, blk);
        if (r != FS_OK)
            return r;

        uint32_t n = SFS_BLOCK_SIZE - boff;      /* хвост текущего блока */
        if (n > len - done)
            n = len - done;
        memcpy(dst + done, blk + boff, n);
        done += n;
    }
    return (int)done;
}

/* --- запись (Этап 9) ------------------------------------------------------- */

int vfs_write(struct vfs_inode *inode, uint32_t off, const void *buf,
              uint32_t len)
{
    if (!sfs_is_mounted())
        return FS_ENODEV;
    if (!S_ISREG(inode->raw.mode))
        return FS_EISDIR;                 /* в каталог писать нельзя */

    const uint8_t *src = (const uint8_t *)buf;
    uint32_t done = 0;
    while (done < len) {
        uint32_t pos  = off + done;
        uint32_t bidx = pos / SFS_BLOCK_SIZE;
        uint32_t boff = pos % SFS_BLOCK_SIZE;
        uint32_t n    = SFS_BLOCK_SIZE - boff;      /* хвост текущего блока */
        if (n > len - done)
            n = len - done;

        uint8_t blk[SFS_BLOCK_SIZE];
        if (n != SFS_BLOCK_SIZE) {
            /* Пишем НЕ весь блок — значит, надо сохранить соседние байты.
             * Кэша блоков нет, поэтому честный read-modify-write. Если
             * блока ещё нет (файл растёт впервые до этой позиции) —
             * sfs_read_file_block вернёт ошибку, и берём нули. */
            if (sfs_read_file_block(&inode->raw, bidx, blk) != FS_OK)
                memset(blk, 0, sizeof(blk));
        }
        memcpy(blk + boff, src + done, n);
        int r = sfs_write_file_block(&inode->raw, bidx, blk);
        if (r != FS_OK)
            return r;
        done += n;
    }
    if (off + done > inode->raw.size)
        inode->raw.size = off + done;      /* рост файла «хвостом» записи */
    int r = sfs_write_inode(inode->ino, &inode->raw);
    return r != FS_OK ? r : (int)done;
}

/* --- readdir ---------------------------------------------------------------- */

int vfs_readdir(const struct vfs_inode *dir, uint32_t *index,
                char *name_out, uint32_t *ino_out, uint16_t *mode_out)
{
    /* /proc (Этап 11): перечисление строится из живых задач, а не из
     * записей на диске. Строки ниже — уже про SFS. */
    if (dir->pf)
        return procfs_readdir(index, name_out, ino_out, mode_out);

    /* /dev (второй монтич): состав каталога фиксирован в самом коде —
     * там же, где описано поведение устройств (см. devfs.c). */
    if (dir->df)
        return devfs_readdir(index, name_out, ino_out, mode_out);

    if (!sfs_is_mounted())
        return FS_ENODEV;
    if (!S_ISDIR(dir->raw.mode))
        return FS_ENOTDIR;

    /* Двигаем курсор вперёд до первого занятого слота: после удаления
     * файлов (Этап 10) в каталоге будут «дырки» с ino == 0. */
    for (;;) {
        struct sfs_dentry de;
        int r = dir_get_slot(dir, *index, &de);
        if (r == FS_ENOENT)
            return -1;                    /* конец — не ошибка, а «всё» */
        if (r != FS_OK)
            return r;
        (*index)++;
        if (de.ino != 0) {
            if (name_out) {
                for (size_t i = 0; i <= SFS_NAME_MAX; i++)
                    name_out[i] = de.name[i];
            }
            if (ino_out)
                *ino_out = de.ino;
            if (mode_out) {
                /* Тип ребёнка в dentry не записан — читаем его inode
                 * (Этап 8, getdents). Лишнее обращение к диску только
                 * когда mode_out != NULL: рекурсивные листинги вроде
                 * Этапа 6 этого не платят. */
                struct sfs_inode child;
                *mode_out = (sfs_read_inode(de.ino, &child) == FS_OK)
                                ? child.mode : 0;
            }
            return FS_OK;
        }
    }
}

/* --- создание и обрезание (Этап 9) ---------------------------------------- */

/* Записать слот index в каталог dir. Растёт файл каталога при нужде:
 * если блока данных ещё нет — sfs_write_file_block аллоцирует его
 * (и обнулит: свободные слоты новых блоков будут читаться как ino == 0). */
static int dir_put_slot(struct vfs_inode *dir, uint32_t idx,
                        const struct sfs_dentry *d)
{
    if (dir->pf)
        return FS_EROFS;                  /* запись в /proc запрещена       */
    if (dir->df)
        return FS_EROFS;                  /* и состав /dev менять нельзя    */

    uint8_t buf[SFS_BLOCK_SIZE];
    uint32_t bidx = idx / ENTRIES_PER_BLOCK;
    uint32_t off  = (idx % ENTRIES_PER_BLOCK) * SFS_DENTRY_SIZE;

    /* Существующий блок — читаем и меняем 32 байта; новый/дырка — нули.
     * Ошибка чтения означает «блок не выделен», и это норма роста. */
    if (sfs_read_file_block(&dir->raw, bidx, buf) != FS_OK)
        memset(buf, 0, sizeof(buf));
    memcpy(buf + off, d, sizeof(*d));

    int r = sfs_write_file_block(&dir->raw, bidx, buf);
    if (r != FS_OK)
        return r;

    uint32_t need = (idx + 1) * SFS_DENTRY_SIZE;
    if (need > dir->raw.size)
        dir->raw.size = need;              /* size = число_слотов * 32 */
    return sfs_write_inode(dir->ino, &dir->raw);
}

/* Разорвать путь на родителя и имя: "/a/b/c" → parent="/a/b", name="c";
 * "/файл" → parent="/", name="файл". Общий инструмент create/mkdir/
 * unlink/rmdir/rename (Этап 9 писал это руками внутри vfs_create). */
static int split_path(const char *path, char *parent, size_t pmax,
                      char *name)
{
    size_t len = strlen(path);
    if (len < 2 || path[0] != '/' || path[len - 1] == '/')
        return FS_ENOENT;                 /* "/имя" корректно, "нет/" — нет */

    const char *slash = NULL;
    for (size_t i = 0; i < len; i++)
        if (path[i] == '/')
            slash = &path[i];             /* цикл до конца → последний '/':  */

    if (slash == path) {
        parent[0] = '/';
        parent[1] = '\0';
    } else {
        size_t plen = (size_t)(slash - path);
        if (plen >= pmax)
            return FS_ENAMETOOLONG;
        memcpy(parent, path, plen);
        parent[plen] = '\0';
    }
    if (strlen(slash + 1) > SFS_NAME_MAX)
        return FS_ENAMETOOLONG;
    strcpy(name, slash + 1);
    return FS_OK;
}

/* Найти в каталоге dir свободный слот: первая дырка (ino == 0) или
 * первый слот за концом файла каталога. */
static int dir_find_free(const struct vfs_inode *dir, uint32_t *idx_out)
{
    uint32_t nslots = dir->raw.size / SFS_DENTRY_SIZE;
    for (uint32_t i = 0; i < nslots; i++) {
        struct sfs_dentry cur;
        int r = dir_get_slot(dir, i, &cur);
        if (r != FS_OK)
            return r;
        if (cur.ino == 0) {
            *idx_out = i;
            return FS_OK;
        }
    }
    *idx_out = nslots;                    /* свободных нет — растём */
    return FS_OK;
}

/* Добавить запись name→ino в каталог dir: первая дырка (ino == 0) или
 * новый слот в конец. */
static int dir_add_entry(struct vfs_inode *dir, const char *name, uint32_t ino)
{
    struct sfs_dentry d;
    uint32_t idx;

    int r = dir_find_free(dir, &idx);
    if (r != FS_OK)
        return r;

    memset(&d, 0, sizeof(d));
    for (size_t i = 0; name[i]; i++)               /* имя ≤ SFS_NAME_MAX: */
        d.name[i] = name[i];                       /* проверил вызывающий */
    d.ino = ino;
    return dir_put_slot(dir, idx, &d);
}

/* Обнулить слот: d.ino == 0 — и dir_find/readdir перестают его видеть
 * (дырку потом займёт dir_add_entry). Имя стираем для чистоты. */
static int dir_clear_slot(struct vfs_inode *dir, uint32_t idx)
{
    struct sfs_dentry d;
    memset(&d, 0, sizeof(d));
    return dir_put_slot(dir, idx, &d);
}

/* Пуст ли каталог: ни одной записи с ino != 0, кроме «.» и «..» — их
 * пишут и mkfs.py, и vfs_mkdir (как настоящие ФС), поэтому они не признак
 * содержимого. Дырки (ino == 0) от unlink тоже не считаем. */
static int dir_is_empty(const struct vfs_inode *dir)
{
    uint32_t nslots = dir->raw.size / SFS_DENTRY_SIZE;
    for (uint32_t i = 0; i < nslots; i++) {
        struct sfs_dentry de;
        if (dir_get_slot(dir, i, &de) != FS_OK)
            break;
        if (de.ino == 0)
            continue;
        if (strcmp(de.name, ".") == 0 || strcmp(de.name, "..") == 0)
            continue;
        return 0;
    }
    return 1;
}

/* Выбросить inode целиком: освободить все блоки данных и сам inode.
 * Используется unlink/rmdir/rename — единственная точка «файл исчез». */
static void inode_drop(struct vfs_inode *ino)
{
    sfs_truncate_inode(&ino->raw);
    sfs_free_inode(ino->ino);
}

int vfs_create(const char *path, uint16_t perm, struct vfs_inode *out)
{
    if (!sfs_is_mounted())
        return FS_ENODEV;

    struct vfs_inode exist;
    if (vfs_lookup(path, &exist) == FS_OK)
        return FS_EEXIST;                 /* «уже есть» — не ошибка пути */

    char parent[128], name[SFS_NAME_MAX + 1];
    int rc = split_path(path, parent, sizeof(parent), name);
    if (rc != FS_OK)
        return rc;

    struct vfs_inode dir;
    rc = vfs_lookup(parent, &dir);
    if (rc != FS_OK)
        return rc;
    if (!S_ISDIR(dir.raw.mode))
        return FS_ENOTDIR;

    uint32_t ino;
    rc = sfs_alloc_inode(&ino);           /* занулённый inode + битмапа = 1 */
    if (rc != FS_OK)
        return rc;

    struct sfs_inode ni;
    memset(&ni, 0, sizeof(ni));
    ni.mode  = S_IFREG | (perm & 0777u);  /* тип обязателен: S_ISREG() выше */
    ni.links = 1;
    rc = sfs_write_inode(ino, &ni);
    if (rc != FS_OK) {
        sfs_free_inode(ino);
        return rc;
    }

    rc = dir_add_entry(&dir, name, ino);  /* родитель вырос → сохранён */
    if (rc != FS_OK) {
        sfs_free_inode(ino);              /* откат: в каталоге нас нет */
        return rc;
    }

    out->ino = ino;
    out->raw = ni;
    out->pf       = NULL;                 /* обычный файл SFS, не /proc     */
    out->proc_pid = 0;
    out->df       = NULL;                 /* ...и не устройство /dev        */
    return FS_OK;
}

int vfs_truncate(struct vfs_inode *inode, uint32_t size)
{
    if (!sfs_is_mounted())
        return FS_ENODEV;
    if (size != 0)
        return FS_EINVAL;                 /* SIMPLIFIED: только O_TRUNC → 0 */

    /* Блоки ОСВОБОЖДАЕМ, а не «просто двигаем size»: иначе при новой
     * частичной записи read-modify-write поднял бы наружу куски СТАРОГО
     * файла (блоки-то остались бы привязаны к inode). */
    int r = sfs_truncate_inode(&inode->raw);
    if (r != FS_OK)
        return r;
    inode->raw.size = 0;
    return sfs_write_inode(inode->ino, &inode->raw);
}

/* --- создание каталогов и удаление (Этап 10) ------------------------------ */

int vfs_mkdir(const char *path, uint16_t perm, struct vfs_inode *out)
{
    if (!sfs_is_mounted())
        return FS_ENODEV;

    struct vfs_inode exist;
    if (vfs_lookup(path, &exist) == FS_OK)
        return FS_EEXIST;

    char parent[128], name[SFS_NAME_MAX + 1];
    int rc = split_path(path, parent, sizeof(parent), name);
    if (rc != FS_OK)
        return rc;

    struct vfs_inode dir;
    rc = vfs_lookup(parent, &dir);
    if (rc != FS_OK)
        return rc;
    if (!S_ISDIR(dir.raw.mode))
        return FS_ENOTDIR;

    uint32_t ino;
    rc = sfs_alloc_inode(&ino);
    if (rc != FS_OK)
        return rc;

    struct sfs_inode ni;
    memset(&ni, 0, sizeof(ni));
    ni.mode  = S_IFDIR | (perm & 0777u);
    ni.links = 2;                       /* POSIX: «себя» + запись в родителе */
    rc = sfs_write_inode(ino, &ni);
    if (rc != FS_OK) {
        sfs_free_inode(ino);
        return rc;
    }

    /* Записи "." и ".." (Этап 11). mkfs.py пишет их сам, а каталог,
     * созданный В РАБОТЕ, без них оставался неполным — и это была не
     * только косметика. ВАЖНО: навигацию это НЕ ломало — точки в пути
     * снимает path_resolve ЛЕКСИЧЕСКИ, ещё до vfs_lookup, поэтому
     * "/newdir/.." и cd работали и раньше. Но сам каталог от этого был
     * неполным:
     *   · getdents на нём не отдавал "." и "..", в отличие от каталога
     *     из образа — а это видно любому, кто напишет ls -a;
     *   · st_size был на два слота меньше (32 против 96) — ровно так
     *     это и вскрыл ls -l: неполный каталог выглядел просто КОРОТКИМ;
     *   · dir_is_empty написан из расчёта, что эти записи есть.
     * Пишем ДО вставки в родителя: если диск откажет, откат — вернуть
     * один блок и освободить inode, а не «видимый каталог без имен». */
    struct vfs_inode child;
    child.ino = ino;
    child.raw = ni;
    child.pf       = NULL;
    child.proc_pid = 0;
    child.df       = NULL;
    if ((rc = dir_add_entry(&child, ".", ino)) == FS_OK)
        rc = dir_add_entry(&child, "..", dir.ino);
    if (rc != FS_OK) {
        vfs_truncate(&child, 0);        /* отдаём блок, если он успел выйти */
        sfs_free_inode(ino);
        return rc;
    }
    ni = child.raw;                     /* size вырос до 64 (два слота)     */

    /* Родитель получает +1 ссылку ДО записи dentry: dir_add_entry сохраняет
     * inode каталога целиком, и бит links обязан уже быть новым. */
    dir.raw.links++;
    rc = dir_add_entry(&dir, name, ino);
    if (rc != FS_OK) {
        dir.raw.links--;
        sfs_write_inode(dir.ino, &dir.raw);   /* откат счётчика */
        sfs_free_inode(ino);
        return rc;
    }

    out->ino = ino;
    out->raw = ni;
    out->pf       = NULL;                 /* обычный файл SFS, не /proc     */
    out->proc_pid = 0;
    out->df       = NULL;                 /* ...и не устройство /dev        */
    return FS_OK;
}

int vfs_unlink(const char *path)
{
    if (!sfs_is_mounted())
        return FS_ENODEV;

    char parent[128], name[SFS_NAME_MAX + 1];
    int rc = split_path(path, parent, sizeof(parent), name);
    if (rc != FS_OK)
        return rc;

    struct vfs_inode dir;
    rc = vfs_lookup(parent, &dir);
    if (rc != FS_OK)
        return rc;
    if (!S_ISDIR(dir.raw.mode))
        return FS_ENOTDIR;

    uint32_t idx, ino;
    rc = dir_find_slot(&dir, name, &idx, &ino);
    if (rc != FS_OK)
        return rc;

    struct vfs_inode child;
    if (sfs_read_inode(ino, &child.raw) != FS_OK)
        return FS_EIO;
    child.ino = ino;
    if (S_ISDIR(child.raw.mode))
        return FS_EISDIR;               /* «is a directory» → нужен rmdir */

    /* Порядок важен: сначала каталог теряет запись (иначе потерянный
     * inode остался бы «висеть» на диске), потом освобождаем ресурсы. */
    rc = dir_clear_slot(&dir, idx);
    if (rc != FS_OK)
        return rc;
    inode_drop(&child);
    return FS_OK;
}

int vfs_rmdir(const char *path)
{
    if (!sfs_is_mounted())
        return FS_ENODEV;
    if (strcmp(path, "/") == 0)
        return FS_EBUSY;                /* корень удалять нельзя — как в Linux */

    char parent[128], name[SFS_NAME_MAX + 1];
    int rc = split_path(path, parent, sizeof(parent), name);
    if (rc != FS_OK)
        return rc;

    struct vfs_inode child;
    rc = vfs_lookup(path, &child);
    if (rc != FS_OK)
        return rc;
    if (!S_ISDIR(child.raw.mode))
        return FS_ENOTDIR;
    if (!dir_is_empty(&child))
        return FS_ENOTEMPTY;            /* каталог с содержимым не трогаем */

    struct vfs_inode dir;
    rc = vfs_lookup(parent, &dir);
    if (rc != FS_OK)
        return rc;

    uint32_t idx, ino;
    rc = dir_find_slot(&dir, name, &idx, &ino);
    if (rc != FS_OK)
        return rc;

    rc = dir_clear_slot(&dir, idx);
    if (rc != FS_OK)
        return rc;

    if (dir.raw.links > 0)
        dir.raw.links--;                /* родитель потерял подкаталог */
    sfs_write_inode(dir.ino, &dir.raw);

    inode_drop(&child);
    return FS_OK;
}

/* Начинается ли путь с префикса и продолжается '/' или концом:
 * "/a/b" под "/a" → да, "/ab" под "/a" → нет. Нужно, чтобы переименование
 * каталога не создало цикл «/a/b → /a/b/c» (lookup завис бы в рекурсии). */
static int path_under(const char *path, const char *prefix)
{
    if (prefix[0] == '/' && prefix[1] == '\0')
        return 1;                       /* всё лежит под корнем */
    size_t n = strlen(prefix);
    for (size_t i = 0; i < n; i++)
        if (path[i] != prefix[i])
            return 0;
    return path[n] == '\0' || path[n] == '/';
}

int vfs_rename(const char *oldpath, const char *newpath)
{
    if (!sfs_is_mounted())
        return FS_ENODEV;
    if (strcmp(oldpath, newpath) == 0)
        return FS_OK;                   /* переименовать в себя = no-op */

    struct vfs_inode src;
    int rc = vfs_lookup(oldpath, &src);
    if (rc != FS_OK)
        return rc;
    if (S_ISDIR(src.raw.mode) && path_under(newpath, oldpath))
        return FS_EINVAL;               /* каталог внутрь самого себя */

    char op[128], on[SFS_NAME_MAX + 1];
    char np[128], nn[SFS_NAME_MAX + 1];
    if ((rc = split_path(oldpath, op, sizeof(op), on)) != FS_OK)
        return rc;
    if ((rc = split_path(newpath, np, sizeof(np), nn)) != FS_OK)
        return rc;

    struct vfs_inode odir;
    if ((rc = vfs_lookup(op, &odir)) != FS_OK)
        return rc;
    if (!S_ISDIR(odir.raw.mode))
        return FS_ENOTDIR;

    uint32_t oidx, oino;
    if ((rc = dir_find_slot(&odir, on, &oidx, &oino)) != FS_OK)
        return rc;

    /* Один и тот же родитель (mv a b) → одна копия inode каталога на ОБА
     * действия. Две независимые копии перезаписали бы друг друга устаревшим
     * size/links: dir_put_slot пишет inode ЦЕЛИКОМ, и «свежесть» копии —
     * это тоже часть корректности (классическая ловушка read-modify-write). */
    struct vfs_inode ndir;
    int same_parent = (strcmp(op, np) == 0);
    if (!same_parent) {
        if ((rc = vfs_lookup(np, &ndir)) != FS_OK)
            return rc;
        if (!S_ISDIR(ndir.raw.mode))
            return FS_ENOTDIR;
    }
    struct vfs_inode *ndp = same_parent ? &odir : &ndir;

    /* Цель существует — решаем, что с ней делать. Правила POSIX: файл
     * всегда можно заменить, каталог — только пустой, и только если тип
     * совпадает (иначе EISDIR/ENOTDIR). */
    struct vfs_inode dst;
    int has_dst = (vfs_lookup(newpath, &dst) == FS_OK);
    if (has_dst) {
        if (S_ISDIR(src.raw.mode) != S_ISDIR(dst.raw.mode))
            return S_ISDIR(src.raw.mode) ? FS_ENOTDIR : FS_EISDIR;
        if (S_ISDIR(dst.raw.mode) && !dir_is_empty(&dst))
            return FS_ENOTEMPTY;

        uint32_t didx = 0, dino = 0;
        rc = dir_find_slot(ndp, nn, &didx, &dino);
        if (rc != FS_OK)
            return rc;
        rc = dir_clear_slot(ndp, didx);   /* слот освобождён — его займёт
                                           * dir_add_entry ниже            */
        if (rc != FS_OK)
            return rc;
        struct vfs_inode di;
        if (sfs_read_inode(dino, &di.raw) == FS_OK) {
            di.ino = dino;
            inode_drop(&di);
        }
        if (S_ISDIR(dst.raw.mode) && ndp->raw.links > 0)
            ndp->raw.links--;             /* заменяемый каталог уходит     */
    }

    /* Переносим запись: сперва добавляем в новый каталог (он растёт),
     * потом гасим старый слот — если сделать наоборот и упасть по пути,
     * файл окажется потерянным без копии. */
    int src_is_dir = S_ISDIR(src.raw.mode);
    if (src_is_dir)
        ndp->raw.links++;                 /* новый родитель приютил каталог */
    rc = dir_add_entry(ndp, nn, oino);
    if (rc != FS_OK) {
        if (src_is_dir) {
            ndp->raw.links--;
            sfs_write_inode(ndp->ino, &ndp->raw);   /* откат счётчика */
        }
        return rc;
    }

    rc = dir_clear_slot(&odir, oidx);
    if (rc != FS_OK)
        return rc;

    if (src_is_dir && odir.raw.links > 0)
        odir.raw.links--;                 /* старый родитель потерял каталог */
    return sfs_write_inode(odir.ino, &odir.raw);
}

/* --- открытые файлы -------------------------------------------------------- */

struct vfs_file *vfs_file_new(const struct vfs_inode *ino)
{
    struct vfs_file *f = (struct vfs_file *)kmalloc(sizeof(*f));
    if (!f)
        return NULL;
    memset(f, 0, sizeof(*f));
    f->kind  = FILE_VFS;
    f->inode = *ino;
    f->refs  = 1;                            /* первая ссылка = сам open() */
    return f;
}

struct vfs_file *vfs_open(const char *path)
{
    struct vfs_inode ino;
    if (vfs_lookup(path, &ino) != FS_OK)
        return NULL;
    struct vfs_file *f = vfs_file_new(&ino);
    if (f)
        f->access = ACC_R;                   /* эта обёртка — только чтение */
    return f;
}

int vfs_file_read(struct vfs_file *f, void *buf, uint32_t len)
{
    int n = vfs_read(&f->inode, f->offset, buf, len);
    if (n > 0)
        f->offset += (uint32_t)n;         /* позиция копится в самом объекте —
                                            * зеркало struct file в Linux */
    return n;
}

int vfs_file_write(struct vfs_file *f, const void *buf, uint32_t len)
{
    /* /proc — read-only (Этап 11). sys_open отклоняет такие открытия на
     * запись, но объект мог получить и дедовский путь: fd пережил fork,
     * а доступ поменялся. Вторая проверка здесь — не паранойя, а место,
     * где флаги fd уже не помогут. */
    if (f->inode.pf)
        return -FS_EROFS;

    /* Устройство (второй монтич): байты ПРИНИМАЮТСЯ и выбрасываются —
     * иначе `echo x > /dev/null` и `curl -o /dev/null` упёрлись бы в ту
     * самую EROFS, ради избавления от которой /dev и появился. Позицию
     * двигаем: у указателя чтения, стоящего на null, cat честно увидит
     * ровно столько байт, сколько писал. */
    if (f->inode.df) {
        int n = devfs_write(&f->inode, buf, len);

        if (n > 0)
            f->offset += (uint32_t)n;
        return n;
    }

    /* O_APPEND (f->append): каждая запись идёт в КОНЕЦ независимо от
     * offset — Linux-семантика: так два писателя не затирают друг друга. */
    uint32_t off = f->append ? f->inode.raw.size : f->offset;
    int n = vfs_write(&f->inode, off, buf, len);
    if (n > 0)
        f->offset = off + (uint32_t)n;
    return n;
}

void vfs_file_get(struct vfs_file *f)
{
    if (f)
        f->refs++;                          /* fork: потомок делит объект */
}

void vfs_file_close(struct vfs_file *f)
{
    if (!f)
        return;

    /* ИНВАРИАНТ ссылок (ловушка двойного закрытия).
     *
     * Каждый, кто размножил указатель на объект (fork, dup2), обязан был
     * поднять refs — и отдать ровно ОДНУ ссылку при закрытии своего fd.
     * refs <= 0 здесь означает ровно одно: где-то указатель размножился
     * БЕЗ vfs_file_get, и объект уже освобождён.
     *
     * Сам kfree такое поймает, но без контекста: «double free of 0x11e620»
     * не говорит ни задачу, ни номер fd — а именно они нужны, чтобы найти
     * виновника. Поэтому проверяем ЗДЕСЬ и печатаем то, чего не знает
     * kfree. Плата — одно сравнение на закрытие (см. docs §12.6). */
    if (f->refs <= 0) {
        struct task *t = task_current();
        int fd = -1;
        for (int i = 0; t && i < FD_MAX; i++)
            if (t->fd[i] == f) {
                fd = i;
                break;
            }
        panic("vfs: double close of %p (pid %d, fd %d, kind %d, refs %d)",
              f, t ? t->pid : -1, fd, (int)f->kind, f->refs);
    }

    if (--f->refs > 0)
        return;                             /* объектом ещё владеет другой fd */

    switch (f->kind) {
    case FILE_TTY:
        /* Статический объект stdin/stdout (syscall.c): не освобождаем.
         * Его refs начинается с большого числа и до нуля не доходит. */
        f->refs = 1;
        return;
    case FILE_PIPE:
        /* Последний держатель конца ушёл: отчитаться пайпу — это и есть
         * момент EOF для читателей / EPIPE для писателей — и освободить. */
        pipe_release(f->pipe, (f->access & ACC_W) != 0);
        break;
    case FILE_SOCK:
        /* Последний держатель fd ушёл (Этап 13): для TCP слот сокета
         * уходит в FIN и ждёт подтверждения не больше полусекунды, для
         * UDP — просто освобождается. Сокет хранится не в куче (массив
         * g_socks), поэтому kfree здесь ровно один — на сам fd-объект. */
        sock_release(f->sock);
        break;
    case FILE_VFS:
        break;
    }
    kfree(f);                               /* последняя ссылка — освобождаем */
}
