/* pwd.c — парсер /etc/passwd и /etc/shadow + хэш пароля (Этап 10).
 *
 * Читаём файл ЦЕЛИКОМ в статический буфер (2 КиБ на passwd хватает с
 * запасом) и ищем строку указателем — так проще, чем read() по одному
 * символу, и одинаково работает для обоих файлов.
 *
 * Разбор строк ведём «вместо strtok»: функция field() выдаёт n-ю колонку
 * строки "a:b:c", потому что strtok мутирует буфер через статический
 * указатель, а нам бывает нужно искать по uid и по имени вперемешку.
 */
#include "pwd.h"
#include "syscall.h"
#include "string.h"

#define PWDBUF 2048

/* --- низкоуровневая работа с файлами -------------------------------------- */

/* Прочитать весь файл в out (всегда завершаем NUL). <0 — файла нет. */
static int read_all(const char *path, char *out, int max)
{
    int fd = open(path, O_RDONLY, 0);
    if (fd < 0)
        return -1;

    int total = 0, n;
    while (total < max - 1 &&
           (n = read(fd, out + total, max - 1 - total)) > 0)
        total += n;
    close(fd);
    out[total] = '\0';
    return total;
}

/* n-я колонка строки через ':' (нумерация с 0) → out. 0 — получилось. */
static int field(const char *line, int idx, char *out, int max)
{
    int i = 0;
    while (*line && i < idx) {
        if (*line == ':')
            i++;
        line++;
    }
    if (i != idx)
        return -1;

    int n = 0;
    while (*line && *line != ':' && n < max - 1)
        out[n++] = *line++;
    out[n] = '\0';
    return 0;
}

static int to_int(const char *s)
{
    int v = 0, neg = 0;
    if (*s == '-') { neg = 1; s++; }
    while (*s >= '0' && *s <= '9') {
        v = v * 10 + (*s - '0');
        s++;
    }
    return neg ? -v : v;
}

/* Разложить строку passwd на поля записи (name/uid/gid/home/shell). */
static int fill_entry(const char *line, struct pw_entry *out)
{
    char num[16];

    if (field(line, 0, out->name, sizeof(out->name)) != 0)
        return -1;
    if (field(line, 2, num, sizeof(num)) != 0)
        return -1;
    out->uid = to_int(num);
    if (field(line, 3, num, sizeof(num)) != 0)
        return -1;
    out->gid = to_int(num);
    if (field(line, 5, out->home, sizeof(out->home)) != 0)
        return -1;
    if (field(line, 6, out->shell, sizeof(out->shell)) != 0)
        return -1;
    return 0;
}

/* Общий «найти строку в файле по колонке idx»: ищем либо по строковому
 * ключу (skey != NULL), либо по числовому (иначе ikey). Одна функция
 * вместо двух почти одинаковых циклов — и никаких кастов указателей. */
static int find_in_passwd(int idx, const char *skey, int ikey,
                          struct pw_entry *out)
{
    static char fbuf[PWDBUF];
    if (read_all("/etc/passwd", fbuf, sizeof(fbuf)) < 0)
        return -1;

    for (char *line = fbuf; *line; ) {
        char *nl = strchr(line, '\n');
        if (nl)
            *nl = '\0';                  /* строка кончилась — режем здесь */

        char k[PW_NAME_MAX];
        if (field(line, idx, k, sizeof(k)) == 0) {
            int hit = skey ? (strcmp(k, skey) == 0) : (to_int(k) == ikey);
            if (hit)
                return fill_entry(line, out);
        }
        if (!nl)
            break;
        line = nl + 1;
    }
    return -1;
}

int pw_getpwnam(const char *name, struct pw_entry *out)
{
    return find_in_passwd(0, name, 0, out);
}

int pw_getpwuid(int uid, struct pw_entry *out)
{
    return find_in_passwd(2, NULL, uid, out);
}

/* Перебор /etc/passwd по номеру записи (0,1,2,…): 0 — запись номер n
 * есть (out заполнен), -1 — исчерпаны (или файла нет). Кривые строки
 * (fill_entry не разобралась) пропускаются молча и НЕ увеличивают
 * счётчик — «пустота» внутри файла не становится записью. Реализация —
 * тот же разбор, что в find_in_passwd, но с номером вместо ключа. */
int pw_enum(int n, struct pw_entry *out)
{
    static char fbuf[PWDBUF];
    if (read_all("/etc/passwd", fbuf, sizeof(fbuf)) < 0)
        return -1;

    int no = -1;                        /* ещё ни одной разобранной записи    */
    for (char *line = fbuf; *line; ) {
        char *nl = strchr(line, '\n');
        if (nl)
            *nl = '\0';
        if (fill_entry(line, out) == 0 && ++no == n)
            return 0;
        if (!nl)
            break;
        line = nl + 1;
    }
    return -1;
}

const char *getlogin(void)
{
    static char name[PW_NAME_MAX];
    static int tried;                     /* 0 = ещё не смотрели в /etc    */

    if (!tried) {
        tried = 1;
        struct pw_entry e;
        if (pw_getpwuid(getuid(), &e) == 0)
            strcpy(name, e.name);
        else
            strcpy(name, getuid() == 0 ? "root" : "user");
    }
    return name;
}

int pw_shadow(const char *name, char *out, int max)
{
    static char fbuf[PWDBUF];
    if (read_all("/etc/shadow", fbuf, sizeof(fbuf)) < 0)
        return -1;

    for (char *line = fbuf; *line; ) {
        char *nl = strchr(line, '\n');
        if (nl)
            *nl = '\0';

        char k[PW_NAME_MAX];
        if (field(line, 0, k, sizeof(k)) == 0 && strcmp(k, name) == 0) {
            const char *colon = strchr(line, ':');
            if (!colon)
                return -1;
            colon++;                      /* «имя:» → «соль:хэш»           */
            int n = 0;
            while (colon[n] && n < max - 1) {
                out[n] = colon[n];
                n++;
            }
            out[n] = '\0';
            return 0;
        }
        if (!nl)
            break;
        line = nl + 1;
    }
    return -1;
}

/* Есть ли имя в /etc/rudoers (su/rudo, §12.19). Читаем файл целиком,
 * как и passwd/shadow: он маленький, а правило одно — первое «слово»
 * строки (без пробелов и '#') есть имя или ALL; хвост строки
 * («ALL=(ALL) ALL») игнорируется. Файла нет — прав ни у кого. */
int pw_rudoers(const char *name)
{
    static char fbuf[PWDBUF];
    if (read_all("/etc/rudoers", fbuf, sizeof(fbuf)) < 0)
        return 0;

    for (char *line = fbuf; *line; ) {
        char *nl = strchr(line, '\n');
        if (nl)
            *nl = '\0';

        while (*line == ' ' || *line == '\t')
            line++;
        if (*line && *line != '#') {
            char k[PW_NAME_MAX];
            int i = 0;
            while (line[i] && line[i] != ' ' && line[i] != '\t' &&
                   i < (int)sizeof(k) - 1) {
                k[i] = line[i];
                i++;
            }
            k[i] = '\0';
            if (strcmp(k, name) == 0 || strcmp(k, "ALL") == 0)
                return 1;
        }
        if (!nl)
            break;
        line = nl + 1;
    }
    return 0;
}

/* Первый свободный uid (нужен userscontrol add): проходим по колонке uid
 * и берём максимум. Единственное место, где /etc/passwd читается «все
 * записи» — остальным нужен только один конкретный пользователь. */
int pw_nextuid(void)
{
    static char fbuf[PWDBUF];
    int max = 0;

    if (read_all("/etc/passwd", fbuf, sizeof(fbuf)) < 0)
        return 1000;                     /* файла нет — работать не на чем  */

    for (char *line = fbuf; *line; ) {
        char *nl = strchr(line, '\n');
        if (nl)
            *nl = '\0';

        char num[16];
        if (field(line, 2, num, sizeof(num)) == 0) {
            int v = to_int(num);
            if (v > max)
                max = v;
        }
        if (!nl)
            break;
        line = nl + 1;
    }
    return (max < 1000) ? 1000 : max + 1;
}

/* --- хэш пароля ----------------------------------------------------------- */
/* FNV-1a 64: три прохода — соль, пароль, соль. Повторная соль «переме-
 * шивает» и начало, и конец строки, а вставляемые между проходами
 * разделители не дают склеить «ab»+«c» и «a»+«bc» в один результат
 * (иначе коллизия была бы тривиальной). */
static unsigned long long fnv1a64(const char *salt, const char *pass)
{
    unsigned long long h = 0xcbf29ce484222325ULL;   /* FNV offset basis */

    for (int part = 0; part < 3; part++) {
        const char *s = (part == 1) ? pass : salt;
        while (*s) {
            h ^= (unsigned char)*s++;
            h *= 0x100000001b3ULL;                  /* FNV prime        */
        }
        h ^= (unsigned long long)(part + 1);
        h *= 0x100000001b3ULL;
    }
    return h;
}

void pw_hash(const char *salt, const char *pass, char *out, int outsz)
{
    static const char hex[] = "0123456789abcdef";
    unsigned long long h;

    if (outsz < 2)
        return;
    h = fnv1a64(salt, pass);

    int n = 16;                            /* 64 бита → 16 hex-символов   */
    if (outsz < n + 1)
        n = outsz - 1;
    for (int i = n - 1; i >= 0; i--) {
        out[i] = hex[h & 0xF];
        h >>= 4;
    }
    out[n] = '\0';
}

int pw_check(const char *rec, const char *pass)
{
    char salt[32], want[32], got[32];

    /* Пустая запись = пароль не задан. Принимаем только пустую строку —
     * «любой пароль подходит» было бы дырой, а не упрощением. */
    if (!rec || !rec[0])
        return pass[0] == '\0';

    if (field(rec, 0, salt, sizeof(salt)) != 0 ||
        field(rec, 1, want, sizeof(want)) != 0)
        return 0;                          /* битая запись — не пускаем    */
    if (want[0] == '\0')
        return pass[0] == '\0';

    pw_hash(salt, pass, got, sizeof(got));
    return strcmp(got, want) == 0;
}

void pw_makesalt(char *out, int n)
{
    static const char hex[] = "0123456789abcdef";
    unsigned v = (unsigned)getpid() * 2654435761u;   /* golden ratio hash */

    if (n < 1)
        n = 1;
    for (int i = 0; i < n; i++) {
        v = v * 1103515245u + 12345u;      /* LCG: тот же, что у glibc    */
        out[i] = hex[(v >> 16) & 0xF];
    }
    out[n] = '\0';
}
