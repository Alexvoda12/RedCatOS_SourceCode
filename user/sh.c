/* sh.c — оболочка RedCatOS (Этап 9): пайпы, редиректы, история.
 *
 * Это ПЕРВАЯ настоящая программа пользовательского пространства, которая
 * управляет другими программами. Она целиком собрана из примитивов,
 * которые ядро отдало наружу:
 *
 *   fork + execve + waitpid   — запуск и ожидание команд;
 *   pipe + dup2               — «cmd1 | cmd2» (конец пайпа → fd 0/1);
 *   open + dup2               — «cmd < in», «cmd > out», «cmd >> out»;
 *   ioctl(TCSETS)             — сырой режим терминала: строку, эхо и
 *                                историю шелл рисует САМ — ровно ту роль,
 *                                которую в настоящем Linux играет
 *                                libreadline поверх bash.
 *
 * СТРУКТУРА ФАЙЛА (сверху вниз, как читать):
 *   1. redraw()       — как терминал рисует строку (ESC[K + \b);
 *   2. автодополнение— Tab: кандидаты из /bin и из каталога VFS;
 *   3. readline()     — строковый редактор: курсор, история, Tab;
 *   4. парсер         — строка → массив команд с | < > >>;
 *   5. builtins       — cd/history/help/exit (выполняются самим шеллом);
 *   6. run_pipeline() — fork-цепочка конвейера + перекрытия fd;
 *   7. run_script()   — `sh -s FILE`: сценарий построчно, затем интерактив;
 *   8. main           — цикл «приглашение → строка → разбор → запуск».
 *
 * SIMPLIFIED (честно, TODO):
 *   · нет кавычек-экранирований (\), нет переменных, нет ; и &;
 *   · `sh -s FILE` (Этап 38) не bash: нет shebang, переменных, циклов и
 *     inline-комментариев; одна строка = одна команда, '#' в начале
 *     строки пропускается, файл читается целиком (не больше 4 КиБ);
 *   · PATH = только /bin (нет окружения — env придёт с Этапом 11);
 *   · builtins не работают внутри пайпа (cd | ls — синтаксическая ошибка);
 *   · Ctrl+C шеллом НЕ обрабатывается: его перехватывает ядро (kbd.c) —
 *     с выделением мышью это копирование, без него прерывание текущей
 *     дочерней команды (см. docs §14.9); Ctrl+V вставляет буфер обмена.
 *     SIGINT как таблица обработчиков в системе по-прежнему нет —
 *     прерывание сделано флагом killed в ядре (см. docs §12.6);
 *   · автодополнение не знает о кавычках и переменных, а список
 *     совпадений обрезается на MAX_MATCH записях;
 *   · история — линейный массив с memmove, а не кольцо (см. history_add).
 */
#include "syscall.h"
#include "stdio.h"
#include "string.h"
#include "stdlib.h"
#include "termios.h"                  /* TCGETS/TCSETS, ICANON, ECHO       */
#include "kbd.h"                      /* KBD_KEY_UP/DOWN/...               */
#include "pwd.h"                      /* getlogin() — имя для приглашения  */
#include "dirent.h"                   /* linux_dirent + D_TYPE (Tab)       */

#define LINE_MAX   128                /* длина строки ввода                */
#define HIST_MAX   32                 /* сколько команд помним             */
#define MAX_CMDS   8                  /* максимум звеньев пайпа (8 x |)    */
#define MAX_ARGS   12                 /* аргументов на одну команду        */

/* --- история -------------------------------------------------------------- */

static char history[HIST_MAX][LINE_MAX];
static int  hist_len;                 /* записей сейчас (≤ HIST_MAX)       */

static void history_add(const char *line)
{
    if (!line[0])
        return;
    if (hist_len && !strcmp(history[hist_len - 1], line))
        return;                       /* не дублируем подряд (как в bash)  */
    if (hist_len == HIST_MAX) {
        /* Переполнение — вытесняем самую старую сдвигом вниз: HIST_MAX=32
         * строк по 128 байт, memmove на 4 КБ — копейки. SIMPLIFIED:
         * настоящее кольцо indices'ов экономит копирование, но путает
         * нумерацию в `history`. */
        memmove(&history[0], &history[1], (HIST_MAX - 1) * LINE_MAX);
        hist_len--;
    }
    strcpy(history[hist_len], line);
    hist_len++;
}

/* --- строковый редактор (raw-режим) --------------------------------------- */

/* Перерисовать строку целиком: приглашение + строка, «хвост» старой строки
 * съедается ESC [ K (EL), курсор возвращается на позицию cur.
 *
 * Почему перерисовка, а не точечная правка: наш TTY — это VGA-ячейки,
 * он умеет только писать и вытирать. Поэтому любое движение курсора
 * внутрь строки сводится к «напечатать всё заново и отступить \b».
 * Обычный набор в конец строки идёт БЕЗ перерисовки (см. readline) —
 * иначе серийный лог в тестах пополнился бы \r на каждую клавишу. */
static void redraw(const char *prompt, const char *buf, int len, int cur)
{
    write(1, "\r", 1);
    write(1, prompt, strlen(prompt));
    write(1, buf, len);
    write(1, "\033[K", 3);                 /* стереть остаток старой строки  */
    for (int i = len; i > cur; i--)
        write(1, "\b", 1);                 /* назад к курсору                */
    /* \b никогда не выполняется в колонке 0: движение заканчивается на
     * plen+cur, а plen = длина приглашения > 0. */
}

/* Добавить один байт строки. Обычный ASCII идёт тем же путём, что и
 * раньше; отдельная функция нужна UTF-8-последовательностям, которые
 * нельзя разрывать при перерисовке. */
static void line_put(char *buf, int *plen, int *pcur, char ch,
                     const char *prompt)
{
    if (*plen >= LINE_MAX - 1)
        return;
    if (*pcur == *plen) {
        buf[(*pcur)++] = ch;
        (*plen)++;
        write(1, &ch, 1);
    } else {
        for (int i = *plen; i > *pcur; i--)
            buf[i] = buf[i - 1];
        buf[(*pcur)++] = ch;
        (*plen)++;
        redraw(prompt, buf, *plen, *pcur);
    }
}

/* Подставить строку s вместо текущей (не рисуем — рисует redraw). */
static void set_line(char *buf, int *plen, const char *s)
{
    int n = 0;
    while (s[n] && n < LINE_MAX - 1)
        n++;
    memcpy(buf, s, n);
    *plen = n;
}

/* --- Tab-автодополнение ----------------------------------------------------
 *
 * Схема ровно как в bash/readline: смотрим на слово под курсором,
 * собираем кандидатов (имя команды → builtins + /bin, путь → каталог VFS)
 * и дальше одно из трёх:
 *   · один кандидат      — подставляем, каталог дополняем '/';
 *   · несколько, но есть общая часть — дотягиваем строку до неё;
 *   · общей части нет    — печатаем список и перерисовываем строку.
 */

#define MAX_MATCH   40                 /* сколько кандидатов помним         */
#define MATCH_NAME  LINE_MAX            /* длина одного: путь целиком        */

static char match[MAX_MATCH][MATCH_NAME];
static char mdir[MAX_MATCH];            /* 1 = каталог: после Tab ставим '/' */
static int  nmatch;

/* s начинается с p? strncmp в libc нет — сравниваем посимвольно. */
static int startswith(const char *s, const char *p)
{
    while (*p)
        if (*s++ != *p++)
            return 0;
    return 1;
}

/* Прочитать каталог dir и добавить записи, подходящие под typed.
 * insert — что подставлять перед именем ("" для /bin, "bin/" для пути).
 * Начало каталога по относительному пути берём у ядра через getcwd:
 * VFS принимает только абсолютные пути (см. ls.c). */
static void collect_dir(const char *dir, const char *insert, const char *typed)
{
    int fd = open(dir, O_RDONLY, 0);
    if (fd < 0)
        return;                          /* каталога нет → просто 0 кандидатов */
    static char dbuf[1024];              /* порция записей linux_dirent       */
    int il = strlen(insert);

    for (;;) {
        int n = getdents(fd, dbuf, sizeof(dbuf));
        if (n <= 0)
            break;                       /* 0 = конец каталога               */
        for (int off = 0; off < n; ) {
            struct linux_dirent *d = (struct linux_dirent *)(void *)(dbuf + off);
            const char *nm = d->d_name;
            /* Скрытые имена — только если пользователь сам начал с '.',
             * как в bash: иначе Tab на пустом аргументе выдал бы «.» и «..». */
            int hidden_ok = (nm[0] != '.' || typed[il] == '.');
            if (hidden_ok && il + (int)strlen(nm) < MATCH_NAME) {
                char full[MATCH_NAME];
                memcpy(full, insert, il);
                strcpy(full + il, nm);
                if (startswith(full, typed) && nmatch < MAX_MATCH) {
                    strcpy(match[nmatch], full);
                    mdir[nmatch] = (D_TYPE(d) == DT_DIR);
                    nmatch++;
                }
            }
            off += d->d_reclen;
        }
    }
    close(fd);
}

/* Является ли слово [ws..cur) ИМЕНЕМ КОМАНДЫ (а не аргументом/путём):
 * это первое слово строки или первое слово после '|'. */
static int is_cmd_word(const char *buf, int ws)
{
    int i = ws;
    while (i > 0 && (buf[i - 1] == ' ' || buf[i - 1] == '\t'))
        i--;
    if (i == 0)
        return 1;                        /* начало строки                    */
    if (buf[i - 1] == '|')
        return 1;                        /* первое слово после конвейера     */
    return 0;                            /* аргумент либо цель редиректа     */
}

/* Начало слова под курсором: разделители — пробел, таб, | < >. */
static int word_start(const char *buf, int cur)
{
    int i = cur;
    while (i > 0 && buf[i - 1] != ' ' && buf[i - 1] != '\t' &&
           buf[i - 1] != '|' && buf[i - 1] != '<' && buf[i - 1] != '>')
        i--;
    return i;
}

/* Собрать кандидаты для слова buf[ws..cur). */
static void collect(const char *buf, int ws, int cur, int cmd)
{
    char typed[MATCH_NAME];
    int tl = cur - ws;
    nmatch = 0;
    if (tl < 0 || tl >= MATCH_NAME)
        return;
    memcpy(typed, buf + ws, tl);
    typed[tl] = '\0';

    if (cmd) {
        static const char *const bi[] = { "cd", "history", "help", "exit" };
        static const char *const dos[] = { "dir", "type", "copy", "move",
                                           "del", "cls",  "md",   "rd" };
        for (int i = 0; i < 4; i++)
            if (startswith(bi[i], typed) && nmatch < MAX_MATCH) {
                strcpy(match[nmatch], bi[i]);
                mdir[nmatch] = 0;
                nmatch++;
            }
        for (unsigned i = 0; i < sizeof(dos) / sizeof(dos[0]); i++)
            if (startswith(dos[i], typed) && nmatch < MAX_MATCH) {
                strcpy(match[nmatch], dos[i]);  /* dos-алиасы (Этап 20) — тоже  */
                mdir[nmatch] = 0;
                nmatch++;
            }
        collect_dir("/bin", "", typed);  /* путь добавит сам exec_command    */
        return;
    }

    /* Путь: всё до последнего '/' или '\' внутри слова — каталог, остальное
     * — имя (оба разделителя, как в Windows, Этап 20). */
    int il = 0;
    for (int i = ws; i < cur; i++)
        if (buf[i] == '/' || buf[i] == '\\')
            il = i - ws + 1;
    if (il == 0) {
        char cwd[128];
        if (getcwd(cwd, sizeof(cwd)) < 0)
            strcpy(cwd, "/");
        collect_dir(cwd, "", typed);     /* относительный путь → от cwd      */
    } else {
        char insert[MATCH_NAME];
        memcpy(insert, buf + ws, il);
        insert[il] = '\0';
        collect_dir(insert, insert, typed);
    }
}

/* Сортировка вставками: ~40 коротких строк, читаемость важнее скорости.
 * Без неё список шёл бы в порядке inode каталога и выглядел случайным. */
static void sort_matches(void)
{
    for (int i = 1; i < nmatch; i++) {
        char tmp[MATCH_NAME];
        char td = mdir[i];
        int j = i;
        strcpy(tmp, match[i]);
        while (j > 0 && strcmp(match[j - 1], tmp) > 0) {
            strcpy(match[j], match[j - 1]);
            mdir[j] = mdir[j - 1];
            j--;
        }
        strcpy(match[j], tmp);
        mdir[j] = td;
    }
}

/* Длина самой длинной общей части всех кандидатов. */
static int common_len(void)
{
    int n = 0;
    for (;;) {
        char c = match[0][n];
        if (!c)
            return n;
        for (int i = 1; i < nmatch; i++)
            if (match[i][n] != c)
                return n;
        n++;
    }
}

/* Заменить слово buf[ws..*pcur) на s, поставив курсор ему вслед. */
static void set_word(char *buf, int *plen, int *pcur, int ws, const char *s)
{
    int sl = (int)strlen(s);
    int tail = *plen - *pcur;
    if (ws + sl + tail > LINE_MAX - 1)
        return;                          /* не влезло — молча не делаем       */
    memmove(buf + ws + sl, buf + *pcur, tail);
    memcpy(buf + ws, s, sl);
    *plen = ws + sl + tail;
    *pcur = ws + sl;
}

/* Обработчик Tab. */
static void complete(char *buf, int *plen, int *pcur, const char *prompt)
{
    int ws = word_start(buf, *pcur);
    collect(buf, ws, *pcur, is_cmd_word(buf, ws));

    if (nmatch == 0) {
        write(1, "\a", 1);               /* BEL: «не нашли», строка не менялась */
        return;
    }
    sort_matches();

    if (nmatch == 1) {
        set_word(buf, plen, pcur, ws, match[0]);
        if (mdir[0] && *pcur < LINE_MAX - 1) {
            memmove(buf + *pcur + 1, buf + *pcur, *plen - *pcur);
            buf[(*pcur)++] = '/';        /* каталог → можно продолжать Tab    */
            (*plen)++;
        }
        redraw(prompt, buf, *plen, *pcur);
        return;
    }

    int cl = common_len();
    if (cl > *pcur - ws) {               /* есть что дотягивать               */
        char common[MATCH_NAME];
        memcpy(common, match[0], cl);
        common[cl] = '\0';
        set_word(buf, plen, pcur, ws, common);
        redraw(prompt, buf, *plen, *pcur);
        return;
    }

    /* Неоднозначность: печатаем список, потом рисуем строку заново —
     * после списка курсор уже не там, где был. */
    write(1, "\n", 1);
    for (int i = 0; i < nmatch; i++) {
        if (mdir[i])                   /* каталог — синим, как в ls        */
            printf("\033[1;34m%s\033[0m  ", match[i]);
        else
            printf("%s  ", match[i]);
    }
    if (nmatch == MAX_MATCH)
        printf("...");                   /* SIMPLIFIED: дальше не считаем     */
    printf("\n");
    flush();
    redraw(prompt, buf, *plen, *pcur);
}

/* Прочитать строку с редактированием. Возвращает длину (0 = пусто)
 * или -1 при ошибке read. Сочетания Ctrl+A/E/K/L/U/W/Ctrl+C/Ctrl+D
 * здесь не обрабатываются: Ctrl+C/Ctrl+V перехватывает ядро (kbd.c —
 * выделение мышью, копирование и прерывание процесса), остальные
 * Ctrl+коды удалены. */
static int readline(char *out, const char *prompt)
{
    char buf[LINE_MAX];
    int len = 0;
    int cur = 0;                      /* курсор внутри строки: 0..len       */
    int idx = -1;                     /* позиция в истории; -1 = своя строка */
    int utf8_left = 0;                /* сколько continuation-байт ждём      */

    for (;;) {
        char c;
        if (read(0, &c, 1) != 1)
            return -1;
        unsigned char uc = (unsigned char)c;

        /* Кириллица приходит из kbd.c как UTF-8. continuation-байты
         * (0x80..0xBF) пересекаются с KBD_KEY_*, поэтому сначала
         * собираем последовательность по ведущему байту. */
        if (utf8_left > 0) {
            if ((uc & 0xC0) == 0x80) {
                line_put(buf, &len, &cur, c, prompt);
                idx = -1;
                utf8_left--;
                continue;
            }
            utf8_left = 0;            /* оборванная последовательность      */
        }
        if (uc >= 0xC2 && uc <= 0xF4) {
            line_put(buf, &len, &cur, c, prompt);
            idx = -1;
            utf8_left = (uc >= 0xF0) ? 3 : (uc >= 0xE0) ? 2 : 1;
            continue;
        }

        if (uc == '\r' || uc == '\n') {
            /* Enter: kbd шлёт '\r'; перевод строки печатаем сами —
             * в raw-режиме ядро уже ничего не дорисовывает. */
            write(1, "\n", 1);
            buf[len] = '\0';
            strcpy(out, buf);
            return len;
        }

        if (uc == 8) {                /* Backspace (код 8 от kbd) */
            if (cur > 0) {
                int start = cur - 1;
                int n;

                /* Кириллица в UTF-8 занимает два байта: стираем всю
                 * кодовую точку, а не половину. */
                while (start > 0 &&
                       ((unsigned char)buf[start] & 0xC0) == 0x80)
                    start--;
                n = cur - start;
                memmove(buf + start, buf + cur, (size_t)(len - cur));
                cur = start;
                len -= n;
                idx = -1;             /* строка правилась — история «кончилась» */
                /* Стираем хвост строки «стирающей тройкой», когда удаляли
                 * последний символ — путь, которым шло всё раньше. Удаление
                 * ВНУТРИ строки сдвигает байты после курсора, поэтому там
                 * нужна полная перерисовка. */
                if (cur == len) {
                    for (int i = 0; i < n; i++)
                        write(1, "\b \b", 3);
                } else {
                    redraw(prompt, buf, len, cur);
                }
            }
            continue;
        }

        if (uc == KBD_KEY_UP || uc == KBD_KEY_DOWN) {
            if (hist_len == 0)
                continue;
            if (uc == KBD_KEY_UP) {
                if (idx == -1)
                    idx = hist_len - 1;      /* первое нажатие — последняя */
                else if (idx > 0)
                    idx--;                   /* на самом старом замираем   */
            } else {
                if (idx == -1)
                    continue;
                idx++;
                if (idx >= hist_len)         /* вышли за последнюю → пусто  */
                    idx = -1;
            }
            set_line(buf, &len, idx >= 0 ? history[idx] : "");
            cur = len;                     /* подставленная строка — целиком */
            redraw(prompt, buf, len, cur);
            continue;
        }

        /* --- навигация: стрелки приходят от kbd как KBD_KEY_* -------------- */
        if (uc == KBD_KEY_LEFT) {
            if (cur > 0)
                cur--;
            redraw(prompt, buf, len, cur);
            continue;
        }
        if (uc == KBD_KEY_RIGHT) {
            if (cur < len)
                cur++;
            redraw(prompt, buf, len, cur);
            continue;
        }

        /* --- спецкоды строки: Tab (9) приходит от kbd ------------------------ */
        switch (uc) {
        case 9:                          /* Tab — автодополнение             */
            complete(buf, &len, &cur, prompt);
            idx = -1;
            continue;
        default:
            break;                       /* не наш код — возможно, символ     */
        }

        if (uc >= 32 && uc < 127) {          /* печатный символ */
            if (len < LINE_MAX - 1) {
                if (cur == len) {        /* хвост строки: один байт, как раньше */
                    buf[cur++] = c;
                    len++;
                    write(1, &c, 1);
                } else {                 /* середина: сдвиг + перерисовка      */
                    for (int i = len; i > cur; i--)
                        buf[i] = buf[i - 1];
                    buf[cur++] = c;
                    len++;
                    redraw(prompt, buf, len, cur);
                }
            }
            idx = -1;
            continue;
        }
        /* Остальное (Esc, Alt и прочие расширенные коды) — тихо игнорируем:
         * строка не должна пополняться мусором от незнакомых клавиш. */
    }
}

/* --- парсер: строка → команды --------------------------------------------- */

struct command {
    char *argv[MAX_ARGS + 1];         /* NULL-терминировано               */
    int   argc;
    char *infile;                     /* «< файл»   (NULL — нет)          */
    char *outfile;                    /* «>/>> файл» (NULL — нет)         */
    int   append;                     /* 1 = «>>»                        */
};

static struct command cmds[MAX_CMDS];
static int ncmds;

/* Пул строк: парсер копирует сюда токены NUL-терминированными, argv и
 * infile/outfile указывают внутрь пула. Один буфер — никаких malloc
 * (libc его пока не имеет, см. TODO в §12.3). */
static char pool[LINE_MAX * 2];
static char *pool_ptr;

static char *pool_put(const char *s, int n)
{
    if (pool_ptr + n + 1 > pool + sizeof(pool))
        return NULL;                  /* пул переполнен → «синтаксис-ошибка» */
    char *r = pool_ptr;
    memcpy(r, s, n);
    r[n] = '\0';
    pool_ptr += n + 1;
    return r;
}

/* Слово: буквы, пока не встретится разделитель (пробел/таб) или
 * оператор (| < >). Кавычки '...' и "..." группируют и УБИРАЮТСЯ —
 * это всё, что нам нужно для echo "hello world". */
static char *next_word(char **pp)
{
    char *p = *pp;
    char tmp[LINE_MAX];
    int n = 0;
    char quote = 0;

    while (*p == ' ' || *p == '\t')
        p++;
    if (!*p)
        return NULL;

    while (*p) {
        char ch = *p;
        if (!quote && (ch == ' ' || ch == '\t'))
            break;
        if (!quote && (ch == '|' || ch == '<' || ch == '>'))
            break;
        if (ch == '\'' || ch == '"') {
            if (quote == 0) { quote = ch; p++; continue; }
            if (quote == ch) { quote = 0; p++; continue; }
            /* другая кавычка внутри текущей — литерал (как в POSIX-sh) */
        }
        if (n >= LINE_MAX - 1)
            return NULL;
        tmp[n++] = ch;
        p++;
    }
    if (quote)
        return NULL;                  /* незакрытая кавычка               */
    *pp = p;
    return pool_put(tmp, n);
}

/* Разбор строки. Грамматика (SIMPLIFIED: без ; и &):
 *   pipeline := command ('|' command)*
 *   command  := word+ ['<' word] ['>' ['>' word]]
 * Возвращает 0 или -1 (синтаксическая ошибка). */
static int parse(char *line)
{
    ncmds = 1;
    memset(cmds, 0, sizeof(cmds));
    pool_ptr = pool;

    char *p = line;
    for (;;) {
        while (*p == ' ' || *p == '\t')
            p++;
        if (!*p)
            break;

        if (*p == '|') {
            p++;
            if (ncmds >= MAX_CMDS)
                return -1;
            ncmds++;
            continue;
        }

        struct command *c = &cmds[ncmds - 1];
        if (*p == '<') {
            p++;
            c->infile = next_word(&p);
            if (!c->infile)
                return -1;
            continue;
        }
        if (*p == '>') {
            p++;
            if (*p == '>') { p++; c->append = 1; }
            c->outfile = next_word(&p);
            if (!c->outfile)
                return -1;
            continue;
        }

        char *w = next_word(&p);
        if (!w)
            return -1;
        if (c->argc >= MAX_ARGS)
            return -1;
        c->argv[c->argc++] = w;
        c->argv[c->argc] = NULL;
    }

    for (int i = 0; i < ncmds; i++)
        if (!cmds[i].argc)             /* «| cat» без команды слева — ошибка */
            return -1;
    return 0;
}

/* --- builtins -------------------------------------------------------------- */

/* Короткие сообщения об ошибках. Полный errno-словарь — работа printf'а
 * с таблицей, а у нас SIMPLIFIED: только самые частые коды. */
/* Встроенная команда? 0 = выполнена здесь, -1 = нужен fork+exec.
 * Выполняются ТОЛЬКО вне пайпа (SIMPLIFIED: cd | ls не работает). */
static int builtin(void)
{
    if (ncmds != 1)
        return -1;
    struct command *c = &cmds[0];

    if (!strcmp(c->argv[0], "exit")) {
        /* Код выхода всегда 0: atoi в libc нет, а `exit 3` парсить
         * строкой — отдельная работа. TODO: разобрать число, если оно есть. */
        exit(0);
    }
    if (!strcmp(c->argv[0], "cd")) {
        const char *dir = c->argv[1] ? c->argv[1] : "/"; /* без HOME → корень */
        int rc = chdir(dir);
        if (rc < 0)
            fprintf(2, "\033[1;31msh: cd: %s: %s\033[0m\n", dir, strerror(-rc));
        return 0;
    }
    if (!strcmp(c->argv[0], "history")) {
        for (int i = 0; i < hist_len; i++)
            printf("%d  %s\n", i + 1, history[i]);
        return 0;
    }
    if (!strcmp(c->argv[0], "help")) {
        /* Наша справка: никакого man, зато всё, что реально умеет эта
         * оболочка — клавиши перечислены разом, потому что строковый
         * редактор здесь такой же продукт, как и парсер.
         * ТОЛЬКО латиница: см. комментарий в run_pipeline про шрифт
         * VGA (кодовая страница 437) — русский текст на экране не читается. */
        printf("\033[1;36mRedCatOS shell\033[0m"
               " -- own command interpreter (user/sh.c)\n\n");
        printf("\033[1;33mbuiltins:\033[0m  cd <dir>          change directory\n");
        printf("           history           list commands you typed\n");
        printf("           help              this text\n");
        printf("           exit              leave the shell\n");
        printf("\033[1;33mDOS aliases:\033[0m dir type copy move del cls md rd\n");
        printf("           (cmd.exe names for the same tools, case-insensitive;\n");
        printf("            paths accept C:\\ and \\ as in Windows)\n");
        printf("\033[1;33msyntax:\033[0m    cmd1 | cmd2       pipeline\n");
        printf("           cmd < file        read stdin from file\n");
        printf("           cmd > file        write stdout (>> appends)\n");
        printf("\033[1;33mkeys:\033[0m      Tab               complete names and paths\n");
        printf("           Up / Down         command history\n");
        printf("           Left / Right      move the cursor in line\n");
        printf("           Ctrl+C            copy selection / interrupt job\n");
        printf("           Ctrl+V            paste clipboard\n");
        printf("           mouse L-drag      select text for Ctrl+C\n");
        return 0;
    }
    return -1;
}

/* --- запуск конвейера ------------------------------------------------------ */

/* Имя команды → путь: «echo» → "/bin/echo" (SIMPLIFIED: единственный
 * каталог PATH; «./x», «bin/x» и любой путь с '\' или буквой диска
 * уходят в execve как есть — ядро разберёт оба стиля, Этап 20).
 *
 * Досовские алиасы (Этап 20, docs §20): dir/type/copy/move/del/cls/md/rd
 * — те же утилиты под именами из cmd. Сравнение без учёта регистра,
 * как и всё в Windows: набранное DIR работает так же, как dir. */
static int ci_equal(const char *a, const char *b)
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

static void exec_command(char *argv[])
{
    static const struct { const char *dos; const char *nix; } dos[] = {
        { "dir",  "ls"     }, { "type", "cat"    },
        { "copy", "cp"     }, { "move", "mv"     },
        { "del",  "rm"     }, { "cls",  "clear"  },
        { "md",   "mkdir"  }, { "rd",   "rmdir"  },
    };
    for (unsigned i = 0; i < sizeof(dos) / sizeof(dos[0]); i++)
        if (ci_equal(argv[0], dos[i].dos)) {
            argv[0] = (char *)dos[i].nix;
            break;
        }

    char c0 = argv[0][0];
    int rooted = (c0 == '/' || c0 == '\\') ||
                 (c0 && argv[0][1] == ':' &&
                  ((c0 >= 'a' && c0 <= 'z') || (c0 >= 'A' && c0 <= 'Z')));
    if (rooted) {
        execve(argv[0], argv);
        return;
    }
    char bin[LINE_MAX];
    if (strlen(argv[0]) + 6 > sizeof(bin))
        exit(127);
    memcpy(bin, "/bin/", 5);
    strcpy(bin + 5, argv[0]);
    execve(bin, argv);
}

/* Конвейер из ncmds команд. Классическая схема Unix:
 *
 *   родитель:  pipe() → fork() → [закрыть хвост] → ... → wait всех
 *   ребёнок i: [принять вход от i-1] → [отдать выход в i+1] → [редиректы]
 *              → exec
 *
 * EOF наступает сам: писатели закрывают свои копии pfd[1], читатель
 * видит writers == 0 → read вернёт 0 → cat завершается.
 *
 * Возврат — код выхода ПОСЛЕДНЕГО звена конвейера (код bash): его
 * спрашивает `sh -c`, а тот, в свою очередь, — init. Статус берём именно
 * по pid, а не «последний перехваченный»: дети завершаются в
 * НЕпредсказуемом порядке, и waitpid(-1) отдаёт их в том порядке, в
 * каком они успели. */
static int tty_raw_owned;           /* интерактив сеанса держит терминал raw */

static int run_pipeline(void)
{
    int in_fd = -1;                   /* вход текущего звена (из предыдущего) */
    int last_pid = -1;                /* pid последнего звена               */
    int last_status = 1;

    for (int i = 0; i < ncmds; i++) {
        struct command *c = &cmds[i];
        int pfd[2] = { -1, -1 };

        if (i + 1 < ncmds && pipe(pfd) < 0) {
            fprintf(2, "sh: pipe: %s\n", strerror(ENOMEM));
            break;
        }

        int pid = fork();
        if (pid < 0) {
            fprintf(2, "sh: fork failed\n");
            if (pfd[0] >= 0) close(pfd[0]);
            if (pfd[1] >= 0) close(pfd[1]);
            break;
        }

        if (pid == 0) {
            /* ---------- ребёнок ---------- */
            if (in_fd >= 0) { dup2(in_fd, 0); close(in_fd); }
            if (pfd[0] >= 0) close(pfd[0]);
            if (pfd[1] >= 0) { dup2(pfd[1], 1); close(pfd[1]); }

            /* Явные редиректы перекрывают пайп — как в настоящем sh,
             * последний перекрывает stdout/stdin победителя. */
            if (c->infile) {
                int fd = open(c->infile, O_RDONLY, 0);
                if (fd < 0) {
                    fprintf(2, "sh: %s: %s\n", c->infile, strerror(-fd));
                    exit(1);
                }
                dup2(fd, 0);
                close(fd);
            }
            if (c->outfile) {
                int flags = O_WRONLY | O_CREAT |
                            (c->append ? O_APPEND : O_TRUNC);
                int fd = open(c->outfile, flags, 0644);
                if (fd < 0) {
                    fprintf(2, "sh: %s: %s\n", c->outfile, strerror(-fd));
                    exit(1);
                }
                dup2(fd, 1);
                close(fd);
            }

            exec_command(c->argv);
            fprintf(2, "\033[1;31msh: %s: command not found\033[0m\n",
                    c->argv[0]);
            /* Подсказка — латиницей и только латиницей. Текстовый режим
             * VGA рисует аппаратный шрифт BIOS (кодовая страница 437), где
             * кириллицы нет: русская строка на экране превращается в
             * кракозябры, хотя на COM1 в логе она выглядит нормально —
             * та же участь ждёт и «запись сектора отклонена» из ata.c.
             * Полноценный свой шрифт с кириллицей = отдельная работа
             * (таблица глифов + загрузка в генератор знаков), см. docs §12.8. */
            fprintf(2, "\033[1;33msh: try 'help' to list all commands\033[0m\n");
            exit(127);                 /* код bash для «не найдено» */
        }

        /* ---------- родитель ---------- */
        if (in_fd >= 0) close(in_fd);
        if (pfd[1] >= 0) close(pfd[1]);
        in_fd = (pfd[0] >= 0) ? pfd[0] : -1;
        if (i == ncmds - 1) last_pid = pid;
    }
    if (in_fd >= 0) close(in_fd);      /* хвост, если fork оборвали по пути */
    if (last_pid < 0) return 1;        /* не успели форкнуть и последнее    */

    /* Ждём ВСЕ звенья: waitpid(-1) берёт любого ребёнка, а когда детей
     * не остаётся — возвращает -ECHILD и цикл кончается. Статус
     * запоминаем только для pid последнего звена (см. шапку). */
    int status, pid;
    while ((pid = waitpid(-1, &status, 0)) > 0)
        if (pid == last_pid)
            last_status = status;

    /* Ребёнок мог переключить режим терминала (cc REPL включает ICANON|ECHO,
     * §15) и умереть так, что вернуть прежний режим некому — например по
     * Ctrl-C из IRQ1: тогда строку и эхо дорисовывало бы ядро, а наша
     * line-редакция шелла получала бы готовые строки. Возвращаем raw, пока
     * владеем им (tty_raw_owned): в sh -c терминал наш и не трогается. */
    if (tty_raw_owned) {
        struct termios t;
        if (ioctl(0, TCGETS, &t) == 0 && t.c_lflag != 0) {
            t.c_lflag = 0;
            ioctl(0, TCSETS, &t);
        }
    }
    return last_status;
}

/* --- main ------------------------------------------------------------------ */

/* Этап 38: `sh -s <файл>` — построчно выполнить сценарий и ОСТАТЬСЯ в
 * интерактивной сессии. Так Проводник открывает .sh в Терминале: окно
 * показывает вывод скрипта, а затем приглашение, поэтому его не приходится
 * закрывать сразу после последней команды.
 *
 * SIMPLIFIED: сценарий — не bash. Нет shebang, переменных, циклов и
 * разбора inline-комментариев; одна строка = одна команда нашего парсера.
 * Строки, начинающиеся с '#', пропускаем, пустые — тоже. Файл читаем
 * целиком в 4 КиБ (больше — честно предупреждаем и обрезаем). */
static void run_script(const char *path)
{
    char sbuf[4097];
    int fd, n, line = 1, start = 0;

    fd = open(path, O_RDONLY, 0);
    if (fd < 0) {
        fprintf(2, "sh: %s: cannot open script\n", path);
        return;
    }
    n = read(fd, sbuf, sizeof(sbuf) - 1);
    close(fd);
    if (n < 0)
        n = 0;
    sbuf[n] = 0;
    if (n == (int)sizeof(sbuf) - 1)
        fprintf(2, "sh: %s: script truncated to %d bytes\n",
                path, (int)sizeof(sbuf) - 1);

    for (int i = 0; i <= n; i++) {
        if (i != n && sbuf[i] != '\n')
            continue;
        if (i < n)
            sbuf[i] = 0;
        {
            char *s = sbuf + start;
            int len;

            while (*s == ' ' || *s == '\t')
                s++;
            len = (int)strlen(s);
            while (len > 0 &&
                   (s[len - 1] == '\r' || s[len - 1] == ' ' ||
                    s[len - 1] == '\t'))
                s[--len] = 0;
            if (*s && *s != '#') {
                if (len >= LINE_MAX) {
                    fprintf(2, "sh: %s:%d: line too long (max %d)\n",
                            path, line, LINE_MAX - 1);
                } else {
                    char cmd[LINE_MAX];

                    strcpy(cmd, s);
                    if (parse(cmd) < 0) {
                        fprintf(2, "sh: %s:%d: syntax error\n", path, line);
                    } else if (builtin() != 0) {
                        run_pipeline();
                    }
                }
            }
        }
        start = i + 1;
        line++;
        if (i == n)
            break;
    }
}

int main(int argc, char **argv)
{
    /* --- sh -c «КОМАНДА» : выполнить строку и выйти ----------------------
     * Это то, чем init гоняет rc-скрипт (Этап 11): один процесс на строку,
     * а не интерактивная сессия. Отличий от интерактивного режима ровно
     * три, и все — про «не мешать»: сырой режим не включаем, приглашение
     * не рисуем, историю не пишем. */
    if (argc >= 3 && !strcmp(argv[1], "-c")) {
        char cline[LINE_MAX];
        if (strlen(argv[2]) >= sizeof(cline)) {
            fprintf(2, "sh: -c: command too long\n");
            return 2;
        }
        strcpy(cline, argv[2]);
        if (parse(cline) < 0) {
            fprintf(2, "sh: syntax error\n");
            return 2;
        }
        if (builtin() == 0)
            return 0;                   /* exit/cd/history — уже сделано    */
        return run_pipeline();
    }

    /* --- sh -s «ФАЙЛ» : выполнить сценарий и остаться в шелле ------------
     * Не return: ниже начинается обычный интерактив. Именно это нужно
     * Проводнику — Терминал после скрипта остаётся живым. */
    if (argc >= 3 && !strcmp(argv[1], "-s")) {
        fprintf(2, "sh: script %s\n", argv[2]);
        run_script(argv[2]);
    }

    /* 1. Переводим терминал в raw: ICANON и ECHO выключаем. С этого
     *    момента read(0) отдаёт сырые байты, а строку и эхо рисуем сами
     *    (функция readline выше — наш «libreadline»). */
    struct termios t;
    if (ioctl(0, TCGETS, &t) == 0) {
        t.c_lflag = 0;
        ioctl(0, TCSETS, &t);
        tty_raw_owned = 1;           /* и возвращаем его после каждого ребёнка */
    }

    char line[LINE_MAX];
    for (;;) {
        /* Приглашение как в cmd.exe (Этап 20, docs §20): «C:\...>» —
         * без имени пользователя, как в настоящем Windows: сеанс проще
         * всего различить по пути (у каждого свой домашний каталог),
         * а не по никнейму. Путь ядро отдаёт в каноне «/», здесь —
         * только внешний вид: диск C: и обратные слэши. */
        char cwd[128];
        if (getcwd(cwd, sizeof(cwd)) < 0)
            strcpy(cwd, "/");
        /* Приглашение собираем сами, а не через printf: readline обязан
         * уметь его перерисовывать (ему нужен сам текст), а sprintf
         * в libc нет.
         *
         * Цвет: весь prompt — ОДИН красный блок ESC[1;31m ... ESC[0m.
         * Так решаются две задачи разом: команды, набранные после
         * приглашения, печатаются обычным цветом, а текст приглашения
         * в серийном логе остаётся сплошной подстрокой («C:\...>» —
         * грепы в Makefile её ищут). Красный — не случайность:
         * RedCatOS = красный кот. */
        char prompt[192];               /* ≤127 + "C:" + "\" + ">" + escape */
        int cl = (int)strlen(cwd);
        if (cl + 14 >= (int)sizeof(prompt))
            cl = 0;                     /* защита от переполнения */
        int pl = 0;
        memcpy(prompt + pl, "\033[1;31m", 7); pl += 7;
        memcpy(prompt + pl, "C:", 2);       pl += 2;
        for (int i = 0; i < cl; i++)
            prompt[pl++] = (cwd[i] == '/') ? '\\' : cwd[i];
        prompt[pl++] = '>';
        memcpy(prompt + pl, "\033[0m", 4); pl += 4;
        prompt[pl] = '\0';
        write(1, prompt, pl);

        int n = readline(line, prompt);
        /* Этап 27: EOF на stdin (read вернул −1: пайп закрыт — например,
         * GUI закрыл окно терминала и прикончил пайпы) завершает шелл,
         * как в bash: команд больше читать неоткуда, приглашение в пустоту
         * — только мусор в EPIPE-петле. Пустая строка Enter (n == 0) по-прежнему
         * просто рисует новое приглашение. Интерактивный tty read не возвращает
         * 0 (блокируется до ввода), так что −1 здесь = честный конец потока. */
        if (n < 0)
            exit(0);
        if (n == 0)                   /* пустая строка — новое приглашение */
            continue;

        history_add(line);

        if (parse(line) < 0) {
            fprintf(2, "\033[1;31msh: syntax error\033[0m\n");
            continue;
        }
        if (builtin() == 0)
            continue;
        run_pipeline();
    }
}
