/* userscontrol.c — все учётные записи в одной команде (§12.20).
 *
 * ЗАЧЕМ ОДНА КОМАНДА. Учётки были размазаны по двум программам: login
 * входил, useradd создавал — и на этом всё. Список учёток посмотреть было
 * нечем (только `cat /etc/passwd`, без пароля и без rudoers), сменить пароль
 * и удалить пользователя — тоже, хотя обе операции лежат ровно в тех же
 * двух файлах. Поэтому вместо четвёртой и пятой команды — одна точка входа
 * и один разбор argv:
 *
 *   userscontrol list                     все учётки таблицей
 *   userscontrol NAME                     карточка одной учётки
 *   userscontrol NAME [PASSWORD] add      создать        (нужен root)
 *   userscontrol NAME passwd [PASSWORD]   сменить пароль (нужен root)
 *   userscontrol NAME del                 удалить        (нужен root)
 *   userscontrol NAME rudoers_add         выдать rudo-права (кто сам в rudoers)
 *
 * ПОЧЕМУ «нужен root», А НЕ СВОЯ ПРОВЕРКА ПРАВ. Мы не изобретаем ACL:
 * делаем ровно то же, что useradd до нас, — сверяем getuid() с нулём
 * (§12.19). Запускается это через `rudo userscontrol ...`: rudo сам сверил
 * rudoers и пароль, setuid поднял uid до 0, и здесь уже не о чём спрашивать.
 * Непривилегированный вызов отваливается сразу и с ясной причиной, а не
 * посреди перезаписи /etc/shadow.
 *
 * ЕДИНСТВЕННОЕ ИСКЛЮЧЕНИЕ — rudoers_add: право на выдачу права держит не
 * только root, а любой, кто САМ уже в rudoers (root там автоматически).
 * Прежний способ — `echo alex >> /etc/rudoers` из root-шелла (docs §12.19)
 * — заменён командой с гейтом: тот же список rudoers, что у su/rudo, но
 * проверку делает сама команда (need_rudo), а не шелл, которому пофиг
 * (нет DAC).
 *
 * ФОРМАТЫ — libc/include/pwd.h: passwd «имя:x:uid:gid:gecos:home:shell»,
 * shadow «имя:соль:хэш». Пароль открытым текстом не встречается нигде: мы
 * его только хэшируем (pw_hash) и сравниваем (pw_check), а наружу отдаём
 * лишь «set/none».
 *
 * КАК ПЕРЕЗАПИСЫВАЮТСЯ ФАЙЛЫ В /etc: файл читается целиком, нужная строка
 * выкидывается (или заменяется), всё вместе кладётся во ВРЕМЕННЫЙ файл,
 * который rename'ом подменяет оригинал. Запись либо получается целиком,
 * либо /etc/passwd остаётся прежним — «обрезанного наполовину» файла не
 * бывает. Rename в SFS заменяет существующую цель (vfs_rename, правила
 * POSIX), поэтому пары «сначала unlink, потом создать» не нужно.
 *
 * SIMPLIFIED (честно): нет /etc/group и опций `-f -r`; home удаляется,
 * только если пуст (иначе честно остаётся на месте); «list» — единственное
 * действие без имени, поэтому под эту роль имя зарезервировано (reserved());
 * смена пароля «самому себе» не предусмотрена — только от root, как в
 * настоящем `passwd` без PAM; повторный пароль спрашивается только в
 * интерактивной форме, форма с PASSWORD в argv — для скриптов (как
 * chpasswd, только одна команда вместо двух).
 */
#include "stdio.h"
#include "string.h"
#include "syscall.h"                    /* getuid/open/read/write/ioctl     */
#include "pwd.h"                        /* pw_getpwnam/pw_shadow/pw_hash    */
#include "stat.h"                       /* stat — есть ли home              */
#include "termios.h"                    /* TCGETS/TCSETS: сырой режим       */

#define PASSWD "\\etc\\passwd"  /* пути — в стиле Windows (Этап 20)         */
#define SHADOW "\\etc\\shadow"
#define RUDOERS "\\etc\\rudoers"
#define FSIZE  4096                     /* весь файл обязан влезть целиком  */

/* --- мелкая работа со строками -------------------------------------------
 *
 * Разбор формата — копия того, что лежит в libc/pwd.c (там эти функции
 * static, а выносить их в libc ради одной программы значило бы тащить
 * парсер в /bin/ls, которому он не нужен). Склейка строк — как в useradd:
 * в libc есть printf в fd, но нет sprintf, а нам нужны именно строки. */

static int read_all(const char *path, char *out, int max)
{
    int fd = open(path, O_RDONLY, 0);

    if (fd < 0)
        return -1;

    int total = 0, n;
    while (total < max - 1 &&
           (n = read(fd, out + total, (size_t)(max - 1 - total))) > 0)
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
    int v = 0;

    while (*s >= '0' && *s <= '9')
        v = v * 10 + (*s++ - '0');
    return v;
}

/* Разложить строку passwd на поля записи. 0 — получилось. */
static int parse(const char *line, struct pw_entry *out)
{
    char num[16];

    if (field(line, 0, out->name, sizeof(out->name)) != 0 ||
        field(line, 2, num, sizeof(num)) != 0)
        return -1;
    out->uid = to_int(num);
    if (field(line, 3, num, sizeof(num)) != 0)
        return -1;
    out->gid = to_int(num);
    if (field(line, 5, out->home, sizeof(out->home)) != 0 ||
        field(line, 6, out->shell, sizeof(out->shell)) != 0)
        return -1;
    return 0;
}

static void app(char *d, int *n, int max, const char *s)
{
    while (*s && *n < max - 1)
        d[(*n)++] = *s++;
}

static void app_num(char *d, int *n, int max, int v)
{
    char tmp[12];
    int k = 0;

    if (v < 0) {
        if (*n < max - 1)
            d[(*n)++] = '-';
        v = -v;
    }
    do {
        tmp[k++] = (char)('0' + v % 10);
        v /= 10;
    } while (v && k < (int)sizeof(tmp));
    while (k > 0 && *n < max - 1)
        d[(*n)++] = tmp[--k];
}

/* Строка в колонку по ЛЕВОМУ краю: имя, home, shell. Наш printf ширину
 * умеет только для чисел (%-8s он проигнорирует — см. format() в stdio.c),
 * поэтому поле дополняем пробелами сами. */
static void app_pad(char *d, int *n, int max, const char *s, int w)
{
    int start = *n;

    app(d, n, max, s);
    while (*n < start + w && *n < max - 1)
        d[(*n)++] = ' ';
}

/* Число в колонку по ПРАВОМУ краю — uid/gid, как в ls -l. */
static void app_num_pad(char *d, int *n, int max, int v, int w)
{
    char tmp[16];
    int t = 0;

    app_num(tmp, &t, (int)sizeof(tmp), v);
    tmp[t] = '\0';                        /* app() ждёт строку, а не «куча
                                           * байтов с неизвестным концом»   */
    while (t < w && *n < max - 1) {
        d[(*n)++] = ' ';
        t++;                              /* иначе t не растёт и цикл штампует
                                           * пробелы до края буфера          */
    }
    app(d, n, max, tmp);
}

static void join(char *dst, const char *a, const char *b)
{
    while (*a)
        *dst++ = *a++;
    while (*b)
        *dst++ = *b++;
    *dst = '\0';
}

/* --- проверки имени и привилегий ----------------------------------------- */

static int name_ok(const char *s)
{
    if (!*s || strlen(s) >= PW_NAME_MAX - 1)
        return 0;
    for (; *s; s++) {
        char c = *s;
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == '_' || c == '-'))
            return 0;
    }
    return 1;
}

/* Слова-действия. Завести учётку с именем «list» нельзя: тогда
 * `userscontrol list` означал бы то ли «список», то ли «карточку
 * пользователя list» — гадать не о чем, мы просто запрещаем имя.
 * rudoers_add в списке — тем же правилом: имя не должно совпадать
 * ни с одним словом-действием. */
static int reserved(const char *s)
{
    return strcmp(s, "list") == 0 || strcmp(s, "add") == 0 ||
           strcmp(s, "del") == 0 || strcmp(s, "passwd") == 0 ||
           strcmp(s, "rudoers_add") == 0;
}

/* Общий отказ для действий, меняющих /etc: меняет может только тот, у кого
 * uid 0 (§12.19). У всех трёх действий причина одна — поэтому и написана
 * она одинаково, без вариаций «нельзя добавить / нельзя удалить». */
static int need_root(const char *what)
{
    if (getuid() == 0)
        return 0;
    fprintf(2, "userscontrol: only root can %s\n", what);
    return 1;
}

/* Право на выдачу rudo-прав — единственное действие, которым распоряжается
 * не «самый» root: выдаёт его любой, кто САМ в rudoers (root там
 * автоматически, поэтому в файл его не вписывают). getuid() смотрит на
 * ruid (§12.19): 0 даёт либо root-шелл, либо вызов из-под rudo (тот уже
 * сверил rudoers и пароль вызывающего), а прямой вызов от своего имени
 * проходит по той же pw_rudoers(), которой пользуются su/rudo. */
static int need_rudo(const char *what)
{
    if (getuid() == 0 || pw_rudoers(getlogin()))
        return 0;
    fprintf(2, "userscontrol: only a user from \\etc\\rudoers can %s\n", what);
    return 1;
}

/* Пароль задан? rec из shadow — «соль:хэш»; пустой хэш или вовсе
 * отсутствующая строка = пароля нет. Снаружи видно только «set/none»:
 * сам хэш наружу не уходит никогда. */
static const char *pass_state(const char *name)
{
    char rec[96];
    const char *colon;

    if (pw_shadow(name, rec, sizeof(rec)) != 0)
        return "none";
    colon = strchr(rec, ':');
    if (!colon || colon[1] == '\0')
        return "none";
    return "set";
}

/* --- перезапись /etc/passwd и /etc/shadow --------------------------------- */

/* Дописать в строку результата. -1 — не влезло. */
static int emit(char *out, int *o, const char *src, int len)
{
    if (*o + len + 1 >= FSIZE)
        return -1;
    for (int i = 0; i < len; i++)
        out[(*o)++] = src[i];
    return 0;
}

/* Переписать файл path, выкинув строку с именем name; repl != NULL —
 * заменить её на repl (заканчиваться '\n' он может и не быть). Если строки
 * не было и repl задан — дописываем в конец: смена пароля обязана работать
 * и для учётки, записанной в файл руками.
 * 0 — успех, -1 — прочитать/записать/подменить не удалось. */
static int rewrite(const char *path, const char *tmp,
                   const char *name, const char *repl, int *found)
{
    static char in[FSIZE], out[FSIZE];
    int hit = 0, o = 0;

    if (read_all(path, in, sizeof(in)) < 0)
        return -1;

    for (char *line = in; *line; ) {
        char *nl = strchr(line, '\n');
        int llen = nl ? (int)(nl - line) : (int)strlen(line);
        char k[PW_NAME_MAX];
        int same = (field(line, 0, k, (int)sizeof(k)) == 0 &&
                    strcmp(k, name) == 0);

        if (same) {
            hit = 1;
            if (repl) {                    /* заменить: своя строка целиком  */
                int rlen = (int)strlen(repl);
                if (rlen > 0 && repl[rlen - 1] == '\n')
                    rlen--;
                if (emit(out, &o, repl, rlen) < 0 ||
                    emit(out, &o, "\n", 1) < 0)
                    return -1;
            }                              /* иначе строка просто не идёт    */
        } else if (emit(out, &o, line, llen) < 0 ||
                   emit(out, &o, "\n", 1) < 0) {
            return -1;
        }
        if (!nl)
            break;
        line = nl + 1;
    }

    if (!hit && repl) {                    /* строки не было — дописать      */
        int rlen = (int)strlen(repl);

        if (rlen > 0 && repl[rlen - 1] == '\n')
            rlen--;
        if (emit(out, &o, repl, rlen) < 0 || emit(out, &o, "\n", 1) < 0)
            return -1;
    }
    if (found)
        *found = hit;

    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0)
        return -1;
    int rc = write(fd, out, (size_t)o);
    close(fd);
    if (rc != o) {                         /* не дописали — оригинал цел      */
        unlink(tmp);
        return -1;
    }
    if (rename(tmp, path) != 0) {          /* подмена атомарная: либо старый  */
        unlink(tmp);                       /* файл, либо новый целиком        */
        return -1;
    }
    return 0;
}

/* Дописать строку в конец файла — тем же способом, что и useradd (add). */
static int append_line(const char *path, const char *line, int len)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_APPEND, 0644);

    if (fd < 0)
        return -1;
    int rc = write(fd, line, (size_t)len);
    close(fd);
    return rc == len ? 0 : -1;
}

/* --- list: все учётки таблицей ------------------------------------------- */

static int do_list(void)
{
    static char buf[FSIZE];
    char row[192];
    int n = 0;

    if (read_all(PASSWD, buf, sizeof(buf)) < 0) {
        fprintf(2, "userscontrol: cannot read " PASSWD "\n");
        return 1;
    }

    /* Строка собирается в буфер и уходит ОДНИМ printf: stdout
     * буферизуется до '\n' (см. outc в stdio.c), и вставлять write(1,...)
     * между printf значило бы напечатать колонки не в том порядке. */
    int r = 0;
    app_pad(row, &r, (int)sizeof(row), "NAME", 10);
    app_pad(row, &r, (int)sizeof(row), "UID", 6);
    app_pad(row, &r, (int)sizeof(row), "GID", 6);
    app_pad(row, &r, (int)sizeof(row), "HOME", 18);
    app_pad(row, &r, (int)sizeof(row), "SHELL", 9);
    app(row, &r, (int)sizeof(row), "PASS");
    row[r] = '\0';
    printf("%s\n", row);

    for (char *line = buf; *line; ) {
        char *nl = strchr(line, '\n');
        struct pw_entry e;

        if (nl)
            *nl = '\0';
        if (parse(line, &e) == 0) {        /* комментарии и мусор молча мимо */
            r = 0;
            app_pad(row, &r, (int)sizeof(row), e.name, 10);
            app_num_pad(row, &r, (int)sizeof(row), e.uid, 5);
            app_pad(row, &r, (int)sizeof(row), "", 1);
            app_num_pad(row, &r, (int)sizeof(row), e.gid, 5);
            app_pad(row, &r, (int)sizeof(row), "", 1);
            app_pad(row, &r, (int)sizeof(row), e.home, 18);
            app_pad(row, &r, (int)sizeof(row), e.shell, 9);
            app(row, &r, (int)sizeof(row), pass_state(e.name));
            row[r] = '\0';
            printf("%s\n", row);
            n++;
        }
        if (!nl)
            break;
        line = nl + 1;
    }
    printf("userscontrol: %d accounts\n", n);
    return 0;
}

/* --- info: карточка одной учётки ------------------------------------------ */

static int do_info(const char *name)
{
    struct pw_entry e;
    struct stat st;

    if (pw_getpwnam(name, &e) != 0) {
        fprintf(2, "userscontrol: user '%s' not found\n", name);
        return 1;
    }

    printf("name: %s\n", e.name);
    printf("uid: %d (gid %d)\n", e.uid, e.gid);
    /* home показываем с оговоркой: для удаления и для «а есть ли он вообще»
     * вопрос «на месте ли каталог» важнее самого пути. */
    printf("home: %s%s\n", e.home,
           stat(e.home, &st) == 0 ? "" : " (no directory)");
    printf("shell: %s\n", e.shell);
    printf("password: %s\n", pass_state(name));
    printf("rudoers: %s\n", pw_rudoers(name) ? "yes" : "no");
    return 0;
}

/* --- add: создать учётку (был useradd) ------------------------------------ */

static int do_add(const char *name, const char *pass)
{
    struct pw_entry e;
    char line[256];
    char home[PW_PATH_MAX];
    int n = 0;

    if (!name_ok(name) || reserved(name)) {
        fprintf(2, "userscontrol: '%s' is not a valid user name\n", name);
        return 1;
    }
    if (need_root("add users"))
        return 1;
    if (pw_getpwnam(name, &e) == 0) {
        fprintf(2, "userscontrol: user '%s' already exists\n", name);
        return 1;
    }

    int uid = pw_nextuid();

    /* /home заводим при первом запуске: mkdir на существующий вернёт
     * EEXIST, и это нормально — нам важен результат. */
    mkdir("\\home", 0755);

    join(home, "\\home\\", name);
    if (mkdir(home, 0755) < 0) {
        fprintf(2, "userscontrol: cannot create home directory %s\n", home);
        return 1;
    }

    /* passwd: имя:x:uid:gid:gecos:home:shell */
    app(line, &n, (int)sizeof(line), name);
    app(line, &n, (int)sizeof(line), ":x:");
    app_num(line, &n, (int)sizeof(line), uid);
    app(line, &n, (int)sizeof(line), ":");
    app_num(line, &n, (int)sizeof(line), uid);   /* SIMPLIFIED: gid := uid */
    app(line, &n, (int)sizeof(line), ":");
    app(line, &n, (int)sizeof(line), name);
    app(line, &n, (int)sizeof(line), ":");
    app(line, &n, (int)sizeof(line), home);
    app(line, &n, (int)sizeof(line), ":\\bin\\sh\n");
    if (append_line(PASSWD, line, n) < 0) {
        fprintf(2, "userscontrol: cannot update \\etc\\passwd\n");
        return 1;
    }

    /* shadow: имя:соль:хэш (пароль ОТКРЫТЫМ ТЕКСТОМ не кладём никогда) */
    char salt[9];

    pw_makesalt(salt, 8);

    n = 0;
    app(line, &n, (int)sizeof(line), name);
    app(line, &n, (int)sizeof(line), ":");
    app(line, &n, (int)sizeof(line), salt);
    app(line, &n, (int)sizeof(line), ":");
    if (pass) {
        char hash[20];

        pw_hash(salt, pass, hash, (int)sizeof(hash));
        app(line, &n, (int)sizeof(line), hash);
    }
    /* pass == NULL → строка «name:salt::», хэш пуст: login примет только
     * пустой пароль (pw_check: пустое поле = пароль не задан). */
    app(line, &n, (int)sizeof(line), "\n");
    if (append_line(SHADOW, line, n) < 0) {
        fprintf(2, "userscontrol: cannot update \\etc\\shadow\n");
        return 1;
    }

    printf("userscontrol: created '%s' (uid %d), home %s\n", name, uid, home);
    if (!pass)
        printf("userscontrol: no password set\n");
    return 0;
}

/* --- passwd: сменить пароль ----------------------------------------------- */

/* Терминал в сырой режим: ICANON и ECHO выключены. Из интерактивного шелла
 * терминал УЖЕ сырой (sh выставил при старте), так что вызов идемпотентен —
 * но из-под init'а или пайпа режим надо выставить самим, иначе пароль уйдёт
 * на экран. Копия login/rudo (SIMPLIFIED: общий слой чтения строки
 * userland-программами пока не вынесен). */
static void raw_tty(void)
{
    struct termios t;

    if (ioctl(0, TCGETS, &t) == 0) {
        t.c_lflag = 0;
        ioctl(0, TCSETS, &t);
    }
}

/* Прочитать пароль-строку без эха. Возвращает длину, <0 — отмена.
 * Байта 3 здесь не бывает: Ctrl+C перехватывает kbd.c (§14.9). */
static int read_pass(char *out, int max)
{
    int len = 0;

    for (;;) {
        char c;

        if (read(0, &c, 1) != 1)
            return -1;

        unsigned char uc = (unsigned char)c;

        if (uc == '\r' || uc == '\n') {          /* Enter                  */
            write(1, "\n", 1);
            out[len] = '\0';
            return len;
        }
        if (uc == 8 || uc == 127) {              /* Backspace              */
            if (len > 0)
                len--;
            continue;
        }
        if (uc == 4 && len == 0)                 /* Ctrl+D на пустой строке*/
            return -1;
        if (uc < 32)                             /* прочие управляющие     */
            continue;
        if (len < max - 1)
            out[len++] = c;
    }
}

static int do_passwd(const char *name, const char *pass_arg)
{
    struct pw_entry e;
    char pass[64];
    char line[96];
    char salt[9], hash[20];

    if (need_root("change passwords"))
        return 1;
    if (pw_getpwnam(name, &e) != 0) {
        fprintf(2, "userscontrol: user '%s' not found\n", name);
        return 1;
    }

    if (pass_arg) {                              /* форма для скриптов     */
        if (strlen(pass_arg) >= sizeof(pass)) {
            fprintf(2, "userscontrol: password too long\n");
            return 1;
        }
        strcpy(pass, pass_arg);
    } else {                                     /* форма интерактивная    */
        char again[64];

        raw_tty();
        printf("New password for %s: ", name);
        flush();
        if (read_pass(pass, sizeof(pass)) < 0) {
            fprintf(2, "userscontrol: no password given\n");
            return 1;
        }
        printf("Repeat password: ");
        flush();
        if (read_pass(again, sizeof(again)) < 0) {
            fprintf(2, "userscontrol: no password given\n");
            return 1;
        }
        if (strcmp(pass, again) != 0) {
            fprintf(2, "userscontrol: passwords do not match\n");
            return 1;
        }
    }

    /* Пустой пароль = снять пароль совсем: пишем «имя::» без хэша, как это
     * делает useradd при создании без пароля, и pw_check принимает только
     * пустую строку. Такой записи PASS в list покажет как «none». */
    int n = 0;
    app(line, &n, (int)sizeof(line), name);
    app(line, &n, (int)sizeof(line), ":");
    if (pass[0]) {
        pw_makesalt(salt, 8);
        pw_hash(salt, pass, hash, (int)sizeof(hash));
        app(line, &n, (int)sizeof(line), salt);
        app(line, &n, (int)sizeof(line), ":");
        app(line, &n, (int)sizeof(line), hash);
    }
    app(line, &n, (int)sizeof(line), "\n");

    if (rewrite(SHADOW, "\\etc\\.shadow.tmp", name, line, NULL) != 0) {
        fprintf(2, "userscontrol: cannot update \\etc\\shadow\n");
        return 1;
    }
    printf(pass[0] ? "userscontrol: password for '%s' changed\n"
                   : "userscontrol: password for '%s' cleared\n", name);
    return 0;
}

/* --- del: удалить учётку -------------------------------------------------- */

static int do_del(const char *name)
{
    struct pw_entry e;
    struct stat st;

    if (need_root("remove users"))
        return 1;
    if (strcmp(name, "root") == 0) {
        /* Проверка не «ради аккуратности»: root снимает сам себя — и дальше
         * никто не сможет ни добавить, ни починить учётку, потому что
         * need_root() пропускает только uid 0. */
        fprintf(2, "userscontrol: cannot remove the root account\n");
        return 1;
    }
    if (pw_getpwnam(name, &e) != 0) {
        fprintf(2, "userscontrol: user '%s' not found\n", name);
        return 1;
    }

    /* Сначала записи, потом home: если каталог удалять первым, а запись
     * переписать не выйдет, останется учётка без домашнего каталога —
     * наоборот потери меньше. */
    if (rewrite(PASSWD, "\\etc\\.passwd.tmp", name, NULL, NULL) != 0) {
        fprintf(2, "userscontrol: cannot update \\etc\\passwd\n");
        return 1;
    }
    /* Строки в shadow может и не быть (учётку писали руками) — поэтому
     * результатом здесь не проверяемся, важен только успех перезаписи. */
    if (rewrite(SHADOW, "\\etc\\.shadow.tmp", name, NULL, NULL) != 0) {
        fprintf(2, "userscontrol: cannot update \\etc\\shadow\n");
        return 1;
    }
    printf("userscontrol: removed '%s' (uid %d)\n", name, e.uid);

    if (stat(e.home, &st) == 0 && rmdir(e.home) < 0)
        fprintf(2, "userscontrol: home %s left in place (not empty)\n",
                e.home);
    return 0;
}

/* --- rudoers_add: выдать rudo-права (§12.19) -------------------------------- */

static int do_rudoers_add(const char *name)
{
    struct pw_entry e;
    char line[PW_NAME_MAX + 2];
    int n = 0;

    if (!name_ok(name)) {
        fprintf(2, "userscontrol: '%s' is not a valid user name\n", name);
        return 1;
    }
    /* Право — у любого из rudoers, root автоматически (need_rudo). Этим
     * заменили прежний «echo alex >> /etc/rudoers» из root-шелла: гейт тот
     * же, что у su/rudo, но вызывает его сама команда, а не шелл, которому
     * права файла безразличны (нет DAC). */
    if (need_rudo("grant rudoers rights"))
        return 1;
    /* root дописывать незачем — он «в rudo» и так, тест это и проверяет. */
    if (strcmp(name, "root") == 0) {
        fprintf(2, "userscontrol: root is always in \\etc\\rudoers\n");
        return 1;
    }
    if (pw_getpwnam(name, &e) != 0) {
        fprintf(2, "userscontrol: user '%s' not found\n", name);
        return 1;
    }
    if (pw_rudoers(name)) {
        fprintf(2, "userscontrol: user '%s' is already in \\etc\\rudoers\n",
                name);
        return 1;
    }

    app(line, &n, (int)sizeof(line), name);
    app(line, &n, (int)sizeof(line), "\n");
    if (append_line(RUDOERS, line, n) < 0) {
        fprintf(2, "userscontrol: cannot update " RUDOERS "\n");
        return 1;
    }
    printf("userscontrol: '%s' added to \\etc\\rudoers\n", name);
    return 0;
}

/* --- разбор argv ---------------------------------------------------------- */

static void usage(void)
{
    fprintf(2, "usage: userscontrol list\n");
    fprintf(2, "       userscontrol NAME\n");
    fprintf(2, "       userscontrol NAME [PASSWORD] add\n");
    fprintf(2, "       userscontrol NAME passwd [PASSWORD]\n");
    fprintf(2, "       userscontrol NAME del\n");
    fprintf(2, "       userscontrol NAME rudoers_add\n");
}

int main(int argc, char **argv)
{
    const char *name, *last;

    if (argc < 2) {
        usage();
        return 1;
    }
    name = argv[1];
    last = argv[argc - 1];

    /* list — единственное действие, которому имя не нужно. */
    if (argc == 2 && strcmp(name, "list") == 0)
        return do_list();

    /* add — «имя [пароль] add»: действие стоит ПОСЛЕДНИМ, чтобы короткая
     * форма `userscontrol bob add` читалась как «сделай с bob добавление».
     * Ровно так же login вызывает нас: /bin/userscontrol NAME PASS add. */
    if (strcmp(last, "add") == 0) {
        if (argc < 3 || argc > 4) {
            usage();
            return 1;
        }
        return do_add(name, argc == 4 ? argv[2] : NULL);
    }
    if (argc >= 3 && strcmp(argv[2], "passwd") == 0) {
        if (argc > 4) {
            usage();
            return 1;
        }
        return do_passwd(name, argc == 4 ? argv[3] : NULL);
    }
    if (argc == 3 && strcmp(argv[2], "del") == 0)
        return do_del(name);
    if (argc == 3 && strcmp(argv[2], "rudoers_add") == 0)
        return do_rudoers_add(name);
    if (argc == 2)
        return do_info(name);

    usage();                                  /* опечатка: имя+пароль без
                                               * add — гадать не о чём     */
    return 1;
}
