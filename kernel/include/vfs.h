/* vfs.h — VFS: единая точка доступа «по пути» ко всему, что лежит на диске.
 *
 * Слои и их обязанности:
 *   blockdev — секторы;
 *   sfs      — как из номера inode получить данные (формат на диске);
 *   vfs      — откуда взять inode по строке "/etc/passwd" и как читать
 *              файл «с позиции» (offset) — уже без знания формата SFS.
 *
 * Почему путь разбирается здесь, а не в SFS: когда на Этапе 11 появится
 * /proc (виртуальная ФС «без диска»), у неё будет тот же vfs_lookup —
 * а sfs.c останется единственным знатоком своего формата.
 *
 * SIMPLIFIED: без symlink, кэша нет (каждое чтение = реальный PIO-обмен с
 * диском). Пути приходят уже нормализованными из path_resolve (Этап 9):
 * он снимает ".", ".." и повторные '/', так что дальше — только компоненты.
 * TODO по мере роста системы.
 */
#ifndef REDCATOS_VFS_H
#define REDCATOS_VFS_H

#include "types.h"
#include "sfs.h"     /* в т.ч. коды ошибок FS_* — они общие для sfs/vfs */
#include "procfs.h"  /* struct procfs_node — виртуальные файлы (Этап 11) */
#include "devfs.h"   /* struct devfs_node  — устройства /dev (второй монтич) */

struct pipe;         /* анонимный канал определён в pipe.h (только указатель) */
struct socket;       /* сокет определён в sock.h (только указатель)     */

/* «Открытый» inode: номер + прочитанная запись с диска.
 *
 * ЭТАП 11: появилось второе «измерение» — виртуальные файлы /proc.
 * pf == NULL означает «обычный файл SFS, все данные на диске»; иначе
 * pf->gen умеет их нарисовать из живых структур ядра. Сознательно два
 * поля, а не один указатель на «узел»: inode разносится по открытым
 * файлам и по fork'ам, поэтому аргумент (какой именно процесс описывает
 * эта копия) обязан жить в самой копии — иначе открытый fd показал бы
 * уже другую задачу после переиспользования слота таблицы.
 *
 * df — третий случай, `/dev` (вторая точка монтирования): узел устройства
 * ведёт себя иначе, чем рендерер pf. Он ПИШЕТСЯ (в /dev/null — молча
 * выбрасывается), а читается не «содержимым», а поведением. Поэтому два
 * указателя, а не один «любой виртуальный»: pf отвечает на запись EROFS
 * (так и должно быть для /proc), df обязан её принимать. Ни pf, ни df
 * не могут быть заполнены одновременно — инвариант держит devfs_lookup
 * и procfs_lookup, каждая из которых зануляет второе поле. */
struct vfs_inode {
    uint32_t ino;
    struct sfs_inode raw;    /* mode/size/блоки — для чтения этого файла */
    const struct procfs_node *pf;  /* NULL = файл SFS (см. procfs.h)      */
    uint32_t proc_pid;             /* аргумент рендерера: pid из /proc/PID */
    const struct devfs_node *df;   /* NULL = не устройство /dev           */
};

/* Вид объекта, лежащего в таблице fd задачи (переработка Этапа 9).
 * До Этапа 9 fd 0/1/2 были «магическими числами» для TTY; теперь это
 * СТАТИЧЕСКИЕ объекты с kind = FILE_TTY, и диспетчер read/write просто
 * смотрит на kind — ровно как f_op в Linux. Благодаря этому dup2 может
 * подменить stdout файлом или пайпом: на этом держатся |> и >>. */
enum file_kind {
    FILE_VFS = 0,             /* обычный файл/каталог на диске            */
    FILE_TTY,                 /* stdin/stdout: статические объекты        */
    FILE_PIPE,                /* конец анонимного канала (Этап 9)         */
    FILE_SOCK,                /* сокет (Этап 13): TCP/UDP                 */
};

#define ACC_R 1               /* разрешено чтение  (access & ACC_R)       */
#define ACC_W 2               /* разрешена запись  (access & ACC_W)       */

/* Открытый файл: то, что в Linux называется «open file description»
 * (struct file). Один объект держат несколько fd — свои и унаследованные
 * через fork/dup2. */
struct vfs_file {
    enum file_kind kind;      /* как диспетчеризовать read/write          */
    int access;               /* ACC_R | ACC_W — что разрешено этому fd   */
    int append;               /* O_APPEND: каждая запись в конец файла    */
    struct vfs_inode inode;   /* kind == FILE_VFS                         */
    uint32_t offset;          /* позиция (общая для всех держателей)      */
    int refs;                 /* 1 = open, +1 на каждый fork/dup2         */
    struct pipe *pipe;        /* kind == FILE_PIPE                        */
    struct socket *sock;      /* kind == FILE_SOCK (Этап 13)              */
};

/* Поиск по пути: "/etc/passwd" → inode. 0 — ок, <0 — код ошибки FS_*. */
int vfs_lookup(const char *path, struct vfs_inode *out);

/* Прочитать до len байт с позиции off. Возвращает число байт (0 = конец
 * файла) или <0. Читает «впритык» к границам блоков сама. */
int vfs_read(const struct vfs_inode *inode, uint32_t off, void *buf,
             uint32_t len);

/* Перечисление каталога: index — курсор (снаружи держите uint32_t = 0,
 * передавайте &index: функция сама двигает его вперёд, пропуская пустые
 * слоты, и оставляет на «следующем»). name_out — буфер ≥ 28 байт.
 * mode_out (Этап 8) — если не NULL, вернёт mode ЗАПИСИ (ребёнка): это
 * S_IFDIR/S_IFREG для d_type в getdents; стоит одного лишнего чтения
 * inode с диска, поэтому опционален. 0 — запись выдана, -1 — конец
 * каталога, <0 — код ошибки FS_*. */
int vfs_readdir(const struct vfs_inode *dir, uint32_t *index,
                char *name_out, uint32_t *ino_out, uint16_t *mode_out);

/* Записать len байт с позиции off (Этап 9: путь «> файла» до диска).
 * Неполные блоки — честный read-modify-write; рост файла аллоцирует
 * блоки; size догоняет конец записи. inode МУТИРУЕТ (size/блоки).
 * Возвращает число байт или <0 (FS_*). */
int vfs_write(struct vfs_inode *inode, uint32_t off, const void *buf,
              uint32_t len);

/* Создать обычный файл по пути (Этап 9): аллок свободного inode + запись
 * dentry в каталог родителя (слот растёт по необходимости). perm — только
 * 9 бит прав, S_IFREG накладывает сама. 0 — ok, <0 — FS_* (EEXIST/ENOSPC/
 * ENOTDIR/ENAMETOOLONG). */
int vfs_create(const char *path, uint16_t perm, struct vfs_inode *out);

/* --- каталоги и удаление (Этап 10) --------------------------------------- */

/* Создать каталог. Отличие от vfs_create — тип S_IFDIR в mode и ссылочная
 * счётность POSIX: у нового каталога links = 2 (себя + родителя), а у
 * РОДИТЕЛЯ links += 1 — по этому счётчику ls -l и узнавают «в каталоге
 * есть подкаталоги». 0 — ok, <0 — FS_*. */
int vfs_mkdir(const char *path, uint16_t perm, struct vfs_inode *out);

/* Удалить ОБЫЧНЫЙ ФАЙЛ: запись в родителе обнуляется (слот становится
 * «дыркой» — им воспользуется следующий dir_add_entry), блоки и inode
 * возвращаются в битмапы. На каталог — FS_EISDIR (Linux требует rmdir).
 * SIMPLIFIED: inode не держится, пока файл открыт (в настоящих ФС работает
 * ссылочный счётчик) — читать такой fd после unlink нельзя. */
int vfs_unlink(const char *path);

/* Удалить ПУСТОЙ каталог. Запрещено трогать "/" (FS_EBUSY) и непустые
 * (FS_ENOTEMPTY) — та же защита, что в Linux. */
int vfs_rmdir(const char *path);

/* Переместить/переименовать: oldpath → newpath. Родительские каталоги
 * могут быть разными (это и есть «перемещение»), перенос между ФС невозможен
 * (у нас ФС одна — SIMPLIFIED). Если newpath существует, он заменяется:
 * файл — всегда, каталог — только пустой. */
int vfs_rename(const char *oldpath, const char *newpath);

/* Обрезать файл. Поддерживается только size = 0 (O_TRUNC): блоки
 * освобождаются, чтобы куски старого файла не «светились» при новой
 * частичной записи. 0 — ok, <0. */
int vfs_truncate(struct vfs_inode *inode, uint32_t size);

/* Открыть для чтения. NULL — нет такого пути (или ошибка).
 * vfs_file_close снимает одну ссылку (см. refs выше), освобождает при 0.
 * vfs_file_get добавляет — при fork/dup2, чтобы держатели делили объект. */
struct vfs_file *vfs_open(const char *path);

/* Конструктор объекта-файла из inode (kind=FILE_VFS, refs=1, offset=0):
 * им пользуется sys_open, чтобы не плодить копипасту kmalloc-логики. */
struct vfs_file *vfs_file_new(const struct vfs_inode *ino);

int  vfs_file_read(struct vfs_file *f, void *buf, uint32_t len); /* байт / <0 */
int  vfs_file_write(struct vfs_file *f, const void *buf, uint32_t len);
void vfs_file_get(struct vfs_file *f);
void vfs_file_close(struct vfs_file *f);

#endif /* REDCATOS_VFS_H */
