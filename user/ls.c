/* ls.c — показать содержимое каталога (Этап 8; опция -l — Этап 11).
 *
 * Первое знакомство с вводом от ядра «что в каталоге» (Этап 8):
 * open("/path") → getdents(fd, buf, len) → парсинг linux_dirent → close.
 * Формат записи разобран в libc/include/dirent.h — сверяйтесь там.
 *
 * Цикл «пока getdents возвращает > 0» — канонический for-цикл настоящего
 * ls: ядро само отдаёт байты, сколько влезло, и останавливается нулём
 * (конец каталога).
 *
 * Что добавил Этап 11:
 *   · -l. getdents отдаёт только имя и тип, а длинной строке нужны права,
 *     владелец и размер — их даёт stat(2) на КАЖДУЮ запись. Поэтому в
 *     короткой форме stat не делаем вовсе: тип уже лежит в записи
 *     (D_TYPE), а лишнее открытие файла на каждое имя — чистая трата.
 *   · аргумент-ФАЙЛ. Настоящий ls в этом случае печатает одну строку, а
 *     не падает с ENOTDIR — именно поэтому `ls -l $(find ...)` работает
 *     в скриптах. Проверяем через stat, а не «на пробу открыть».
 *   · имя владельца из /etc/passwd (pw_getpwuid): колонка «0» вместо
 *     «root» заставляет каждый раз думать, а это ровно та информация,
 *     ради которой смотрят -l.
 *
 * TODO: колонка времени. Раскладка SFS не хранит mtime (см. stat.h), и
 * приписывать файлам «дату» из головы — враньё; когда время появится в
 * on-disk формате, сюда придёт и дата, и, вероятно, выравнивание колонок
 * по самой длинной записи (как делает настоящий ls, держа два прохода).
 *
 * SIMPLIFIED: только опция -l (попробовав любую другую, честно скажем
 * об ошибке, а не сделаем вид, что поняли); ширины колонок фиксированы;
 * порядок записей — как отдала ФС, сортировки нет.
 */
#include "stdio.h"
#include "string.h"
#include "syscall.h"
#include "stat.h"
#include "pwd.h"
#include "dirent.h"

static char buf[512];                   /* буфер записей: одна порция       */

/* --- вспомогательные форматтеры ---------------------------------------- */

/* Развернуть mode в строку вида "rwxr-xr--" (10 символов + NUL).
 * Первый символ — тип (из S_IFMT), дальше девять бит прав подряд:
 * бит0400 — «r» владельца, 0200 — «w», 0040 — «r» группы и т.д., то есть
 * i-й символ строки соответствует i-му биту, идущему от старшего к младшему. */
static void mode_str(uint16_t mode, char out[11])
{
    static const char bits[] = "rwxrwxrwx";

    out[0] = S_ISDIR(mode)  ? 'd'
           : S_ISCHR(mode)  ? 'c'
           : S_ISFIFO(mode) ? 'p'
           : '-';
    for (int i = 0; i < 9; i++)
        out[1 + i] = (mode & (0x100u >> i)) ? bits[i] : '-';
    /* setuid (§12.19): «x» владельца показываем как s/S — как в ls из
     * coreutils (S — если бит x не выставлен). sgid-бита у нас не бывает:
     * групп в ОС нет, SIMPLIFIED. */
    if (mode & S_ISUID)
        out[3] = (mode & 0x040u) ? 's' : 'S';
    out[10] = '\0';
}

/* Число → строка (fallback, если uid/gid не нашёлся в /etc/passwd). */
static const char *dec(int v, char *out)
{
    char tmp[12];
    int n = 0, i = 0;
    unsigned u = (unsigned)v;

    if (v < 0) {
        out[i++] = '-';
        u = (unsigned)(-(long)v);
    }
    do {
        tmp[n++] = (char)('0' + (u % 10));   /* uint32 — максимум 10 цифр */
        u /= 10;
    } while (u && n < (int)sizeof(tmp));
    while (n > 0)
        out[i++] = tmp[--n];
    out[i] = '\0';
    return out;
}

/* Дописать строку пробелами СПРАВА до ширины width.
 * В libc/src/stdio.c есть поле вида %5u и нулевой флаг, но флага '-' * (выравнивание влево) НЕТ — колонки имен дополняем сами, а не
 * расширяем форматтер, который обязан оставаться тривиальным. */
static void pad_r(char *dst, int cap, const char *s, int width)
{
    int i = 0;
    while (*s && i < cap - 1)
        dst[i++] = *s++;
    while (i < width && i < cap - 1)
        dst[i++] = ' ';
    dst[i] = '\0';
}

/* uid/gid → колонка шириной 8: имя из /etc/passwd, а если записи нет —
 * просто число (ровно так поступает настоящий ls при отсутствии записи). */
static void id_str(int id, char *dst, int cap)
{
    struct pw_entry e;
    char num[12];

    pad_r(dst, cap,
          pw_getpwuid(id, &e) == 0 ? e.name : dec(id, num), 8);
}

/* Собрать "dir/name" в out (cap байт). -1 — не влезло: укороченный путь
 * привёл бы stat к ДРУГОМУ файлу, что хуже явной ошибки. */
static int build_path(char *out, int cap, const char *dir, const char *name)
{
    int n = (int)strlen(dir);
    int m = (int)strlen(name);

    if (n + m + 1 > cap - 1)            /* +1 — добавляемый слэш           */
        return -1;
    memcpy(out, dir, (size_t)n);
    if (n > 0 && dir[n - 1] != '/')
        out[n++] = '/';
    memcpy(out + n, name, (size_t)m + 1);   /* +1 — копируем и NUL         */
    return 0;
}

/* --- вывод одной записи -------------------------------------------------- */

/* Короткая форма: имя (+ «/» у каталога). Цвет — ТОЛЬКО здесь: в длинной
 * форме (-l) имя заканчивает строку, которую грепят тесты («drwxr-xr-x
 * 3 root root 96 home»), и escape перед именем разорвал бы подстроку.
 * Каталоги — синим, как ls из coreutils (эскейп после «/», поэтому
 * подстроки вида «bin/» в логе остаются сплошными). */
static void put_short(const char *name, int is_dir)
{
    if (is_dir)
        printf("\033[1;34m%s/\033[0m\n", name);
    else
        printf("%s\n", name);
}

/* Строка вывода из УЖЕ собранного stat (file-аргумент свой stat делает
 * один раз в main, поэтому сюда он не переделывается). */
static void put_line(const struct stat *st, const char *name, int long_fmt)
{
    char mode[11];

    mode_str(st->st_mode, mode);
    if (!long_fmt) {
        put_short(name, S_ISDIR(st->st_mode));
        return;
    }

    char owner[16], grp[16];
    id_str(st->st_uid, owner, sizeof(owner));
    id_str(st->st_gid, grp, sizeof(grp));
    /* Времени нет (TODO в шапке) — поэтому строка и заканчивается именем. */
    printf("%s %3d %s%s %8d %s\n", mode, (int)st->st_nlink,
           owner, grp, (int)st->st_size, name);
}

/* --- main ---------------------------------------------------------------- */

int main(int argc, char **argv)
{
    /* Без аргументов — текущий каталог, как у настоящего ls. "." здесь
     * не хак: с Этапа 9 path_resolve в ядре склеивает относительный путь
     * с cwd задачи (и нормализует "."/".."), поэтому `cd /etc && ls`
     * показывает /etc, а не корень. Старый код держал здесь "/", пока VFS
     * принимал только абсолютные пути (Этапы 6-8). */
    const char *path = ".";
    int long_fmt = 0;

    for (int i = 1; i < argc; i++) {
        if (argv[i][0] != '-' || argv[i][1] == '\0') {
            path = argv[i];             /* последний путь выигрывает      */
            continue;
        }
        /* Настоящий ls разобрал бы кластер посимвольно — мы то же самое,
         * но знаем ровно одну опцию и не делаем вид, что поняли остальные. */
        for (const char *o = argv[i] + 1; *o; o++) {
            if (*o == 'l') {
                long_fmt = 1;
                continue;
            }
            fprintf(2, "ls: unknown option -%c (only -l is supported)\n", *o);
            return 1;
        }
    }

    struct stat st;
    int rc = stat(path, &st);
    if (rc != 0) {
        fprintf(2, "ls: %s: %s\n", path, strerror(-rc));
        return 1;
    }

    /* ls ФАЙЛА: одна строка. Ровно так делает настоящий ls — иначе
     * `ls /etc/passwd` падал бы с ENOTDIR, а с `-l` он особенно нужен. */
    if (!S_ISDIR(st.st_mode)) {
        const char *base = strrchr(path, '/');
        put_line(&st, base ? base + 1 : path, long_fmt);
        return 0;
    }

    /* Относительный путь (".", "bin/x") сюда приходит как есть и уходит в
     * open(), который в ядре пройдёт через path_resolve → cwd. */
    int fd = open(path, O_RDONLY, 0);
    if (fd < 0) {
        fprintf(2, "ls: %s: %s\n", path, strerror(-fd));
        return 1;
    }

    int bad = 0;
    for (;;) {
        int n = getdents(fd, buf, sizeof(buf));
        if (n < 0) {
            fprintf(2, "ls: getdents: %s\n", strerror(-n));
            close(fd);
            return 1;
        }
        if (n == 0)
            break;                      /* конец каталога                   */

        for (int off = 0; off < n; ) {  /* внутри порции — записи подряд    */
            struct linux_dirent *d = (struct linux_dirent *)(void *)(buf + off);
            if (d->d_name[0] == '.') {  /* скрытые — всегда (ls без -a)     */
                off += d->d_reclen;
                continue;
            }

            if (!long_fmt) {
                /* Короткая форма: тип уже в записи — stat был бы лишним
                 * открытием файла на каждое имя каталога. */
                put_short(d->d_name, D_TYPE(d) == DT_DIR);
            } else {
                char full[128];
                if (build_path(full, sizeof(full), path, d->d_name) != 0) {
                    fprintf(2, "ls: %s/%s: path too long\n",
                            path, d->d_name);
                    bad = 1;
                } else if ((rc = stat(full, &st)) != 0) {
                    /* Файл исчез между getdents и stat: настоящий ls
                     * тоже не рвёт весь вывод из-за одной записи. */
                    fprintf(2, "ls: %s: %s\n", full, strerror(-rc));
                    bad = 1;
                } else {
                    put_line(&st, d->d_name, 1);
                }
            }
            off += d->d_reclen;         /* следующая запись — по d_reclen   */
        }
    }

    close(fd);
    return bad;
}
