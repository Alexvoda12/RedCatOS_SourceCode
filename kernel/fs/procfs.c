/* procfs.c — виртуальная ФС /proc (Этап 11).
 *
 * Файл сознательно маленький, и вся его «хитрость» в трёх решениях:
 *
 *   1) ДАННЫЕ РОЖДАЮТСЯ ПРИ ЧТЕНИИ. Ни одна строка /proc не лежит ни на
 *      диске, ни в RAM-кэше: gen_* читает живые структуры ядра в момент
 *      вызова. Поэтому cat /proc/uptime, запущенный дважды, отдаёт разное —
 *      и именно это делает /proc полезным, а не украшением.
 *
 *   2) НЕ НУЖЕН snprintf. В ядре форматирования в строку нет, и для
 *      четырёх файлов хватает двух помощников (p_ch/p_uint). Вытягивать
 *      ради этого kvprintf() на «свой sink» — значит трогать путь вывода,
 *      который обязан работать с первой секунды загрузки: плохой обмен
 *      ради красоты /proc не стоит риска. TODO: ksnprintf, когда
 *      форматирование в /proc разрастётся (появится /proc/net/...).
 *
 *   3) РЕНДЕРЕР — ЧИСТЫЙ КОД ПО ДАННЫМ. Никаких блокировок и памяти:
 *      буфер всегда стековый и ≤ PROC_RENDER_MAX. Это возможно потому,
 *      что kernel non-preemptive (§12.5): пока мы рендерим, никто не
 *      изменит таблицу задач из-под нас, а тик из ring 0 ничего не
 *      переключает (п. 19).
 */
#include "procfs.h"
#include "vfs.h"
#include "sfs.h"
#include "task.h"
#include "pit.h"        /* jiffies_get/PIT_HZ — /proc/uptime            */
#include "pmm.h"        /* pmm_*_count — /proc/meminfo                  */
#include "fb.h"         /* fb_* — /proc/fb: геометрия для GUI (Этап 27) */
#include "version.h"
#include "string.h"

/* --- сборка строки без snprintf ----------------------------------------- */

static int p_ch(char *b, uint32_t max, int off, char c)
{
    if (off + 1 < (int)max)
        b[off++] = c;
    return off;
}

static int p_str(char *b, uint32_t max, int off, const char *s)
{
    while (*s)
        off = p_ch(b, max, off, *s++);
    return off;
}

/* Число с выравниванием ВПРАВО пробелами (width — итоговая ширина).
 * %5u из printf здесь не нужен: в /proc ровно одно поле требует табуляции —
 * мегабайты в meminfo, и лучше их позиционировать честно, чем «примерно». */
static int p_uint(char *b, uint32_t max, int off, uint32_t v, int width)
{
    char tmp[10];                       /* 2^32 = 10 цифр, больше не бывает */
    int n = 0;

    do {
        tmp[n++] = (char)('0' + (v % 10));
        v /= 10;
    } while (v);

    for (int pad = n; pad < width; pad++)
        off = p_ch(b, max, off, ' ');
    while (n > 0) {
        n--;
        off = p_ch(b, max, off, tmp[n]);
    }
    return off;
}

static int p_done(char *b, uint32_t max, int off)
{
    if (off < (int)max)
        b[off] = '\0';
    return off;
}

/* --- рендереры ----------------------------------------------------------- */

static int gen_version(uint32_t arg, char *b, uint32_t max)
{
    (void)arg;
    int o = p_str(b, max, 0, "RedCatOS version " REDCATOS_VERSION
                             " i386 (gcc " __VERSION__ ")\n");
    return p_done(b, max, o);
}

static int gen_uptime(uint32_t arg, char *b, uint32_t max)
{
    (void)arg;
    uint64_t j = jiffies_get();
    uint32_t sec  = (uint32_t)(j / PIT_HZ);
    uint32_t frac = (uint32_t)(j % PIT_HZ);   /* сотые — тик 10 мс      */

    int o = p_uint(b, max, 0, sec, 1);
    o = p_ch(b, max, o, '.');
    if (frac < 10)
        o = p_ch(b, max, o, '0');
    o = p_uint(b, max, o, frac, 1);
    o = p_ch(b, max, o, '\n');
    /* SIMPLIFIED: Linux печатает вторым числом время простоя (idle).
     * У нас нет учёта простоя — а ставить в лог ноль, который «примерно
     * верный», хуже, чем не показывать поле вовсе. */
    return p_done(b, max, o);
}

static int gen_meminfo(uint32_t arg, char *b, uint32_t max)
{
    (void)arg;
    uint32_t total = pmm_total_count() * (4096u / 1024u);   /* страницы → КиБ */
    uint32_t used  = (pmm_total_count() - pmm_free_count()) * 4u;

    int o = p_str(b, max, 0, "MemTotal:     ");
    o = p_uint(b, max, o, total, 6);
    o = p_str(b, max, o, " kB\nMemUsed:      ");
    o = p_uint(b, max, o, used, 6);
    o = p_str(b, max, o, " kB\nMemFree:      ");
    o = p_uint(b, max, o, total - used, 6);
    o = p_str(b, max, o, " kB\n");
    return p_done(b, max, o);
}

/* /proc/<pid> — тот же формат, что у первого блока Linux /proc/PID/status,
 * но в шесть полей вместо двадцати: pid, имя, состояние, родитель, учётки.
 * Имя здесь — comm (basename образа), а НЕ пользователь: см. §12.5 п. 25. */
static int gen_pid(uint32_t arg, char *b, uint32_t max)
{
    struct task *t = task_by_pid((int)arg);
    if (!t)
        return p_done(b, max, 0);        /* задача умерла, пока искали    */

    const char *desc;
    char st;
    switch (t->state) {
    case TASK_READY:
    case TASK_RUNNING: st = 'R'; desc = "running";      break;
    case TASK_BLOCKED: st = 'S'; desc = "sleeping";     break;
    case TASK_ZOMBIE:  st = 'Z'; desc = "zombie";       break;
    default:           st = 'X'; desc = "dead";         break;
    }

    int o = p_str(b, max, 0, "Name:\t");
    o = p_str(b, max, o, t->comm);
    o = p_str(b, max, o, "\nState:\t");
    o = p_ch(b, max, o, st);
    o = p_str(b, max, o, " (");
    o = p_str(b, max, o, desc);
    o = p_str(b, max, o, ")\nPid:\t");
    o = p_uint(b, max, o, (uint32_t)t->pid, 1);
    o = p_str(b, max, o, "\nPPid:\t");
    o = p_uint(b, max, o, (uint32_t)(t->ppid < 0 ? 0 : t->ppid), 1);
    o = p_str(b, max, o, "\nUid:\t");
    o = p_uint(b, max, o, (uint32_t)t->uid, 1);
    o = p_str(b, max, o, "\nGid:\t");
    o = p_uint(b, max, o, (uint32_t)t->gid, 1);
    o = p_ch(b, max, o, '\n');
    return p_done(b, max, o);
}

/* /proc/fb (Этап 27): геометрия кадрового буфера для /bin/gui — одна
 * строка «VBE <w> <h> <bpp> <pitch> <phys>» или «TEXT», если VBE не было.
 * Формат машиночитаемый (пробелы — разделители, всё десятичное): gui
 * разбирает её сам и находит LFB по физадресу — VA = identity (см. fb.c).
 * SIMPLIFIED: полей масок каналов нет — принимаемые режимы 24/32 бита,
 * и сам fb.c красит пиксель тем же XRGB8888. */
static int gen_fb(uint32_t arg, char *b, uint32_t max)
{
    (void)arg;
    if (!fb_active())
        return p_done(b, max, p_str(b, max, 0, "TEXT\n"));

    int o = p_str(b, max, 0, "VBE ");
    o = p_uint(b, max, o, (uint32_t)fb_width_px(), 1);
    o = p_ch(b, max, o, ' ');
    o = p_uint(b, max, o, (uint32_t)fb_height_px(), 1);
    o = p_ch(b, max, o, ' ');
    o = p_uint(b, max, o, (uint32_t)fb_bpp(), 1);
    o = p_ch(b, max, o, ' ');
    o = p_uint(b, max, o, fb_pitch(), 1);
    o = p_ch(b, max, o, ' ');
    o = p_uint(b, max, o, fb_lfb_phys(), 1);
    o = p_ch(b, max, o, '\n');
    return p_done(b, max, o);
}

/* --- таблица статических записей ---------------------------------------- */

static const struct procfs_node proc_root     = { "",      1, NULL };
static const struct procfs_node proc_version  = { "version", 0, gen_version };
static const struct procfs_node proc_uptime   = { "uptime",  0, gen_uptime  };
static const struct procfs_node proc_meminfo  = { "meminfo", 0, gen_meminfo };
static const struct procfs_node proc_fb       = { "fb",      0, gen_fb      };
static const struct procfs_node proc_pid      = { NULL,      0, gen_pid     };

/* "self" — единственный псевдоним в /proc: он перечисляется вместе с
 * обычными файлами (см. массив ниже), но в lookup обрабатывается ДО цикла
 * и подменяется на pid ТЕКУЩЕЙ задачи. Иначе «какой процесс описывает
 * /proc/self» пришлось бы решать в sys_open, а путь к файлу умеют
 * открывать не только open: stat/getdents тоже спрашивают inode. */
static const struct procfs_node proc_self     = { "self",    0, gen_pid     };

static const struct procfs_node *const proc_static[] = {
    &proc_version, &proc_uptime, &proc_meminfo, &proc_fb, &proc_self,
};
#define PROC_STATIC_N ((uint32_t)(sizeof(proc_static) / sizeof(proc_static[0])))

/* Синтетические номера inode: диск их не выдаёт, но getdents/stat ждут
 * какое-то число. Статическим файлам — фиксированные, живым задачам — их
 * собственный pid: так `ls /proc` и `stat /proc/25` не спорят между собой. */
#define PROC_INO_BASE 0x100u

static int proc_pid_num(const char *name)
{
    uint32_t v = 0;
    for (const char *p = name; *p; p++) {
        if (*p < '0' || *p > '9')
            return -1;                  /* не число — не наш формат       */
        v = v * 10 + (uint32_t)(*p - '0');
    }
    if (v > 0x7fffffffu)
        return -1;
    return (int)v;
}

/* --- публичный интерфейс -------------------------------------------------- */

int procfs_is(const char *path)
{
    if (!path || path[0] != '/')
        return 0;
    if (strcmp(path, "/proc") == 0)
        return 1;
    return strncmp(path, "/proc/", 6) == 0;
}

/* Общий конструктор inode: SFS-поля (mode/uid/links) мы заполняем сами,
 * потому что диска здесь нет, а stat и getdents их спросят. */
static void proc_fill(struct vfs_inode *out, const struct procfs_node *n,
                      uint32_t ino, uint32_t pid)
{
    memset(&out->raw, 0, sizeof(out->raw));
    out->ino      = ino;
    out->raw.mode = n->is_dir ? (S_IFDIR | 0555) : (S_IFREG | 0444);
    out->raw.uid  = 0;                  /* /proc всегда «принадлежит root» */
    out->raw.links = n->is_dir ? 2 : 1;
    out->pf       = n;
    out->proc_pid = pid;
    out->df       = NULL;                /* /proc — не /dev: зануляем вторую
                                          * точку монтирования (см. vfs.h)  */
    if (!n->is_dir && n->gen) {
        char tmp[PROC_RENDER_MAX];
        int sz = n->gen(pid, tmp, sizeof(tmp));
        out->raw.size = sz > 0 ? (uint32_t)sz : 0;
    }
}

int procfs_lookup(const char *path, struct vfs_inode *out)
{
    const char *name = strcmp(path, "/proc") == 0 ? "" : path + 6;
    while (*name == '/')                 /* "/proc//uptime" == "/proc/uptime" */
        name++;

    if (!*name) {                        /* сам каталог /proc                 */
        proc_fill(out, &proc_root, PROC_INO_BASE, 0);
        return FS_OK;
    }
    if (strchr(name, '/'))               /* вложенности у нас нет            */
        return FS_ENOENT;

    /* "self" → pid того, кто спрашивает. task_current() — единственная
     * «живая» переменная во всём procfs: остальное мы читаем из счётчиков. */
    if (strcmp(name, "self") == 0) {
        struct task *t = task_current();
        if (!t)
            return FS_ENOENT;            /* до sched_init спрашивать рано   */
        proc_fill(out, &proc_pid, (uint32_t)t->pid, (uint32_t)t->pid);
        return FS_OK;
    }

    for (uint32_t i = 0; i < PROC_STATIC_N; i++)
        if (strcmp(name, proc_static[i]->name) == 0) {
            proc_fill(out, proc_static[i], PROC_INO_BASE + 1 + i, 0);
            return FS_OK;
        }

    int pid = proc_pid_num(name);
    /* pid 0 — idle-задача (swapper): у Linux /proc/0 нет, и у нас не будет.
     * В смыслах она не «процесс», а место, куда уходит планировщик, —
     * перечислять её в каталоге тем более нечего. */
    if (pid > 0 && task_by_pid(pid)) {
        proc_fill(out, &proc_pid, (uint32_t)pid, (uint32_t)pid);
        return FS_OK;
    }
    return FS_ENOENT;
}

int procfs_readdir(uint32_t *index, char *name_out, uint32_t *ino_out,
                   uint16_t *mode_out)
{
    uint32_t i = *index;

    if (i < PROC_STATIC_N) {
        const struct procfs_node *n = proc_static[i];
        strcpy(name_out, n->name);
        if (ino_out)   *ino_out   = PROC_INO_BASE + 1 + i;
        if (mode_out)  *mode_out  = (uint16_t)(S_IFREG | 0444);
        *index = i + 1;
        return 0;
    }

    /* Дальше — живые задачи: один слот таблицы = одна запись, поэтому
     * порядок может меняться между вызовами. Это нормально: getdents
     * держит курсор в f->offset, а Linux отдаёт /proc именно так. */
    uint32_t want = i - PROC_STATIC_N;
    uint32_t seen = 0;
    for (int k = 0; k < TASK_MAX; k++) {
        struct task *t = &task_table[k];
        if (t->state == TASK_FREE)
            continue;
        if (t->pid == 0)                  /* idle (swapper) — не перечисляем */
            continue;
        if (seen++ != want)
            continue;

        int pid = t->pid;
        int n = 0;
        char tmp[10];
        do { tmp[n++] = (char)('0' + (pid % 10)); pid /= 10; } while (pid);
        int o = 0;
        while (n > 0) name_out[o++] = tmp[--n];
        name_out[o] = '\0';

        if (ino_out)   *ino_out   = (uint32_t)t->pid;
        if (mode_out)  *mode_out  = (uint16_t)(S_IFREG | 0444);
        *index = i + 1;
        return 0;
    }
    return -1;                            /* конец каталога                  */
}

int procfs_size(const struct vfs_inode *ino)
{
    char tmp[PROC_RENDER_MAX];
    if (!ino->pf || !ino->pf->gen)
        return 0;
    return ino->pf->gen(ino->proc_pid, tmp, sizeof(tmp));
}

int procfs_read(const struct vfs_inode *ino, uint32_t off, void *buf,
                uint32_t len)
{
    char tmp[PROC_RENDER_MAX];
    if (!ino->pf || !ino->pf->gen)
        return 0;

    int total = ino->pf->gen(ino->proc_pid, tmp, sizeof(tmp));
    if (total <= 0 || off >= (uint32_t)total)
        return 0;                        /* прочитали «за концом» → 0      */

    uint32_t n = (uint32_t)total - off;
    if (n > len)
        n = len;
    memcpy(buf, tmp + off, n);
    return (int)n;
}
