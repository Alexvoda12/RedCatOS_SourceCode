/* ed.c — построчный редактор RedCatOS.
 *
 * В системе не было НИ ОДНОГО редактора файлов: sh правит только строку
 * команды (своя libreadline), а создать содержимое файла можно было лишь
 * echo-редиректом и перечитать cat-ом. ed закрывает эту дыру и показывает,
 * как устроен редактор вообще — в том числе без malloc, которого в нашей
 * libc нет.
 *
 * Устройство (по мотивам классического ed Кена Томпсона):
 *
 *   1. Весь файл лежит в text[] одним куском байт, строки разделены '\n'.
 *      lstart[i] — смещение начала i-й строки (нумерация с 0), а
 *      lstart[nlines] == used — граница хвоста, поэтому строка с номером N
 *      (1-based) занимает [lstart[N-1], lstart[N]) и кончается '\n'.
 *      «Один буфер + таблица смещений» даёт вставку и удаление ОДНОЙ
 *      операцией memmove: правка середины файла не требует ни перебора
 *      строк, ни аллокатора.
 *
 *   2. Ввод канонический: строку собирает ядро (ICANON) и оно же печатает
 *      эхо. Такой режим приходится включать самому — sh держит терминал в
 *      raw для своей readline, и дети наследуют raw (см. tty_canonical_on).
 *      Отличие чтения терминала от файлного — в read_line().
 *
 *   3. У каждой команды есть АДРЕС (5, ., $, 3,7, %) — «какие строки
 *      затронуть»; без адреса команда решает сама (см. справку h).
 *
 * SIMPLIFIED (сознательно, это учебник):
 *   · буфер фиксированный: 48 КиБ и 1024 строки — больше не берём;
 *   · экранных строк нет: вывод «номер:строка», а не картина на VGA;
 *   · обработчиков сигналов нет: Ctrl-C прерывает ed целиком
 *     (ядро, docs §14.9 — выход с кодом 130), а не «выходит из
 *     режима» как в vi; прервать набор строк можно только строкой «.»;
 *   · строка, РАВНАЯ «.», завершает ввод; «..х» вводится как есть,
 *     экранирования «\..» из настоящего ed нет;
 *   · строка ввода длиннее 127 символов обрезается ядром (TTY_LINE_MAX).
 *
 * Сообщения намеренно латиницей: VGA-шрифт в текстовом режиме CP437,
 * русский текст в user-пространстве выглядел бы мусором (в отличие от
 * klog, который идёт только в COM1).
 *
 * ЭТАП 37: в графическом сеансе ed больше не строчный редактор — он
 * просит /bin/gui открыть нативный Блокнот (Этап 36). В текстовой
 * консоли без GUI остаётся этот же строчный ed, чтобы скрипты и
 * iso-test работали как раньше. Полноэкранный vim — отдельная команда.
 */
#include "stdio.h"
#include "string.h"
#include "syscall.h"                   /* open/read/write/close, коды ошибок */
#include "termios.h"                   /* TCGETS: stdin — терминал?           */

#define TEXT_MAX  (48 * 1024)          /* вместимость текста, байт            */
#define MAX_LINES 1024                 /* предел числа строк                  */
#define INPUT_MAX 128                  /* строка ввода: ровно TTY_LINE_MAX    */

/* --- буфер ---------------------------------------------------------------- */

static char text[TEXT_MAX];            /* строки, разделённые '\n'           */
static int  lstart[MAX_LINES + 1];     /* смещения начал; [nlines] == used   */
static int  nlines;                    /* сколько строк                      */
static int  used;                      /* сколько байт занято в text         */
static int  cur;                       /* текущая строка: 1..nlines, 0 — нет */
static int  dirty;                     /* есть несохранённые правки          */
static int  is_tty;                    /* stdin — терминал, а не файл        */
static char fname[128];                /* имя файла; "" — не задано          */

/* Недочитанный хвост stdin: файл (и пайп) отдаёт сколько просят — сразу
 * несколько строк, — а терминал ровно одну. Без этой защиты первый же
 * read() в `ed < file` принёс бы три строки одной «строкой». */
static char pend[512];
static int  pend_n, pend_i;

/* --- мелкие помощники ------------------------------------------------------ */

static int off_of(int n)               /* смещение строки N (1-based)        */
{
    return lstart[n - 1];
}

static int len_of(int n)               /* её длина без завершающего '\n'     */
{
    return lstart[n] - lstart[n - 1] - 1;
}

static const char *plural(int n)       /* «line/lines» для сообщений         */
{
    return n == 1 ? "line" : "lines";
}

static void set_name(const char *s)    /* запомнить имя файла (без strdup)   */
{
    int i = 0;
    while (s[i] && i < (int)sizeof(fname) - 1) {
        fname[i] = s[i];
        i++;
    }
    fname[i] = '\0';
}

/* Печать строки N: номер, двоеточие и тело. Симметрия с вводом важна:
 * ровно такой вид даёт grep-проверки вида "2:alpha line". */
static void print_line(int n)
{
    printf("%d:", n);
    int off = off_of(n), len = len_of(n);
    for (int i = 0; i < len; i++)
        putchar(text[off + i]);
    putchar('\n');
}

static void print_range(int lo, int hi)
{
    for (int n = lo; n <= hi; n++)
        print_line(n);
}

/* --- правки буфера --------------------------------------------------------- */

/* Вставить строку s ПЕРЕД позицией pos (0-based). 0 — ок, -1 — не влезло.
 * Две операции: освободить место в text[] сдвигом хвоста и сдвинуть хвост
 * таблицы смещений. */
static int insert_line(int pos, const char *s)
{
    int len = (int)strlen(s);

    if (nlines >= MAX_LINES || used + len + 1 > TEXT_MAX)
        return -1;

    int at = lstart[pos];              /* куда вставляем (0-based: at ==     *
                                        * смещение строки pos)               */
    memmove(text + at + len + 1, text + at, used - at);
    memcpy(text + at, s, len);
    text[at + len] = '\n';
    used += len + 1;

    /* Хвост таблицы уезжает вправо: строка pos (и все после неё) теперь
     * начинается на len+1 байтов правее. Обход ОТ ПОСЛЕДНЕЙ строки к
     * первой: идти снизу вверх — значило бы на каждом шаге читать уже
     * перезаписанное lstart[i+1] и получить сломанные смещения. */
    for (int i = nlines; i >= pos; i--)
        lstart[i + 1] = lstart[i] + len + 1;
    lstart[pos] = at;                  /* новая строка начинается ровно там, */
                                       /* где начиналась старая              */
    nlines++;
    return 0;
}

/* Удалить строку pos (0-based): хвост text[] сдвигается влево, хвост
 * таблицы — тоже. */
static void delete_line(int pos)
{
    int at = lstart[pos], end = lstart[pos + 1], delta = end - at;

    memmove(text + at, text + end, used - end);
    used -= delta;

    for (int i = pos + 1; i < nlines; i++)
        lstart[i] = lstart[i + 1] - delta;
    /* lstart[pos] уже равен at — это и есть начало «пришедшей на смену»
     * строки (бывшей pos+1): её смещение сдвинулось ровно на delta. */
    nlines--;
}

/* --- файл <-> буфер -------------------------------------------------------- */

/* Загрузить файл. 0 — ок, -ENOENT — файла нет (редактор создаст новый),
 * -ERANGE — не влезло в буфер (править такое нельзя: правка обрезанного
 * файла и последующая запись уничтожили бы данные). */
static int load_file(const char *path)
{
    int truncated = 0;
    int fd = open(path, O_RDONLY, 0);

    nlines = 0;
    used = 0;
    cur = 0;
    dirty = 0;
    if (fd < 0)
        return fd;

    for (;;) {
        int room = TEXT_MAX - 1 - used;
        if (room <= 0) {
            truncated = 1;
            break;
        }
        int n = read(fd, text + used, room);
        if (n < 0) {
            close(fd);
            return n;
        }
        if (n == 0)
            break;
        used += n;
    }
    close(fd);

    /* Текстовый файл обязан кончаться '\n' — иначе у последней строки нет
     * границы. Дописываем (POSIX-шно и предсказуемо при повторной записи). */
    if (used > 0 && text[used - 1] != '\n') {
        if (used < TEXT_MAX - 1)
            text[used++] = '\n';
        else
            truncated = 1;
    }

    /* Нарезка: каждая '\n' — конец строки и начало следующей. */
    lstart[0] = 0;
    for (int i = 0; i < used; i++) {
        if (text[i] != '\n')
            continue;
        if (nlines == MAX_LINES)
            return -ERANGE;             /* строк больше не принимаем          */
        nlines++;
        lstart[nlines] = i + 1;
    }
    return truncated ? -ERANGE : 0;
}

/* Записать буфер в файл. 0 — ок, < 0 — -errno. Кусками по 4 КиБ: SFS
 * переписывает блоки, а 48 КиБ одним вызовом write — это лишняя вера
 * в чужие внутренности. */
static int save_file(const char *path)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);

    if (fd < 0)
        return fd;

    int rc = 0;
    for (int off = 0; off < used; ) {
        int chunk = used - off;
        if (chunk > 4096)
            chunk = 4096;
        int n = write(fd, text + off, chunk);
        if (n <= 0) {
            rc = n < 0 ? n : -EIO;      /* короткая запись — тоже ошибка     */
            break;
        }
        off += n;
    }
    /* close() здесь ни о чём не говорит: в ядре он возвращает только
     * 0 или -EBADF (refs-- в vfs_file_close), а блоки уже записаны
     * write() — он в SFS пишет сразу, без «отложенного флаша».
     * Поэтому итог сохранения решает только rc от write. */
    close(fd);
    return rc;
}

/* Записать и обновить состояние. 0 — ок, -1 — ошибка (сообщение напечатано). */
static int do_save(const char *path)
{
    int rc = save_file(path);

    if (rc < 0) {
        fprintf(2, "ed: %s: %s\n", path, strerror(-rc));
        return -1;
    }
    set_name(path);                     /* новое имя становится основным     */
    dirty = 0;
    printf("ed: %s: wrote %d %s\n", path, nlines, plural(nlines));
    return 0;
}

/* --- терминал -------------------------------------------------------------- */

/* Шелл (см. sh.c) один раз переводит терминал в raw и НЕ возвращает:
 * в raw-режиме read(0) отдаёт по одному байту, а эхо рисует сам readline.
 * Наследуем этот режим — и вот почему это важно: для редактора нужна
 * обычная построчность ядра (ICANON) и его эхо, иначе каждая нажатая
 * клавиша превращалась бы в отдельную строку буфера.
 *
 * Поэтому переключаем режим на время работы и обязательно возвращаем,
 * как было: readline шелла живёт только в raw, а терминал в системе ОДИН
 * (termios в ядре — глобальная переменная, а не на задачу). */
static struct termios saved_t;         /* режим при входе в ed              */

static void tty_canonical_on(void)
{
    if (ioctl(0, TCGETS, &saved_t) != 0)
        return;                        /* stdin — не терминал: менять нечего */
    struct termios t = saved_t;
    t.c_lflag = ICANON | ECHO;         /* строку собирает ядро, эхо его же   */
    ioctl(0, TCSETS, &t);
    is_tty = 1;
}

static void tty_restore(void)
{
    if (is_tty)
        ioctl(0, TCSETS, &saved_t);    /* вернули raw — шелл снова работает   */
}

/* --- ввод ------------------------------------------------------------------ */

/* Прочитать строку ввода. Длина >= 0 (0 — пустая строка), -1 — конец ввода.
 *
 * flush() обязателен: stdout буферизуется построчно, а приглашение "* "
 * перевода строки не содержит и само себя в ядро не вытолкнет — перед
 * блокирующимся read() пользователь не дождался бы его.
 *
 * У терминала и у файла читаются РАЗНЫЕ вещи: tty_readline отдаёт ровно
 * одну строку и без '\n', а файл — сколько попало в буфер, с '\n' и
 * почти всегда несколькими строками сразу (см. pend). */
static int read_line(char *buf, int cap)
{
    flush();

    if (is_tty) {
        int n = read(0, buf, cap - 1);
        if (n < 0)
            return -1;
        while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r'))
            n--;
        buf[n] = '\0';
        return n;
    }

    int n = 0;
    for (;;) {
        if (pend_i >= pend_n) {         /* хвоста нет — новая порция         */
            pend_n = read(0, pend, sizeof(pend));
            pend_i = 0;
            if (pend_n <= 0) {          /* конец файла                       */
                buf[n] = '\0';
                return n > 0 ? n : -1;
            }
        }
        char c = pend[pend_i++];
        if (c == '\n')
            break;
        if (c == '\r')
            continue;
        if (n < cap - 1)
            buf[n++] = c;
    }
    buf[n] = '\0';
    return n;
}

/* Режим вставки (a/i): читаем строки, пока не придёт строка «.».
 * 0 — ок, -1 — буфер переполнен (сообщение напечатано). */
static int insert_text(int pos)
{
    char buf[INPUT_MAX];

    for (;;) {
        if (read_line(buf, sizeof(buf)) < 0)
            break;                      /* EOF: вставка закрыта сама собой   */
        if (buf[0] == '.' && buf[1] == '\0')
            break;

        if (insert_line(pos, buf) < 0) {
            fprintf(2, "ed: buffer full: %d lines / %d bytes\n",
                    MAX_LINES, TEXT_MAX);
            return -1;
        }
        dirty = 1;
        pos++;
        cur = pos;                      /* текущая = только что вставленная  */
    }
    return 0;
}

/* --- разбор адресов -------------------------------------------------------- */

/* Один адрес: 5 | . | $ | N. Возвращает 1 — адрес был, 0 — нет. */
static int parse_addr(char **pp, int *out)
{
    char *p = *pp;
    int v;

    if (*p == '.') {
        v = cur > 0 ? cur : 1;          /* текущая                            */
        p++;
    } else if (*p == '$') {
        v = nlines > 0 ? nlines : 1;    /* последняя                          */
        p++;
    } else if (*p >= '0' && *p <= '9') {
        v = 0;
        while (*p >= '0' && *p <= '9') {
            v = v * 10 + (*p - '0');
            if (v > 999999)             /* дальше некуда: всё равно не влезет */
                v = 999999;
            p++;
        }
    } else {
        return 0;
    }
    *pp = p;
    *out = v;
    return 1;
}

/* Диапазон [addr][,addr] → lo..hi (1-based, включительно). Возвращает 1 —
 * адрес задан явно, 0 — нет (тогда границы решает вызывающая команда).
 * Пропущенная правая граница («5,») — до конца, пропущенная левая («,5») —
 * с начала, одна запятая («,») — весь файл: как в настоящем ed. */
static int parse_range(char **pp, int *lo, int *hi)
{
    char *p = *pp;
    int a, b;

    if (*p == '%') {                    /* % — весь файл, короче 1,$         */
        *lo = 1;
        *hi = nlines;
        *pp = p + 1;
        return 1;
    }

    int have_first = parse_addr(&p, &a);
    if (!have_first && *p != ',')
        return 0;                       /* ни адреса, ни запятой             */
    if (!have_first)
        a = 1;                          /* «,7»: с первой строки             */

    if (*p != ',') {                    /* одиночный адрес                   */
        *lo = *hi = a;
        *pp = p;
        return 1;
    }

    p++;
    *hi = parse_addr(&p, &b) ? b : (nlines > 0 ? nlines : 1);
    *lo = a;
    *pp = p;
    return 1;
}

static int check_range(int lo, int hi)
{
    if (nlines == 0) {
        fprintf(2, "ed: empty buffer\n");
        return 0;
    }
    if (lo < 1 || lo > nlines) {
        fprintf(2, "ed: no line %d\n", lo);
        return 0;
    }
    if (hi < lo || hi > nlines) {
        fprintf(2, "ed: no line %d\n", hi);
        return 0;
    }
    return 1;
}

/* --- справка --------------------------------------------------------------- */

/* printf здесь нельзя писать напрямую: в тексте есть '%' («% — whole file»),
 * а это спецификатор формата. %s отдаёт строку как есть. */
static const char help_text[] =
    "ed - line editor. Address first, command after it.\n"
    "\n"
    "addresses:  5      line 5\n"
    "            .      current line\n"
    "            $      last line\n"
    "            3,7    lines 3 through 7\n"
    "            %      whole file\n"
    "commands:   a      append lines after the address (end with a line \".\")\n"
    "            i      insert lines before the address\n"
    "            d      delete the addressed lines\n"
    "            p      print them (no address = whole file)\n"
    "            w F    write to file F, then F becomes the edited file\n"
    "            q      quit (q! quits and discards changes)\n"
    "            wq, x  write and quit\n"
    "            =      line number of the address (no address = count)\n"
    "            h      this help\n"
    "\n"
    "Without an address a/i/d use the current line; an empty line prints\n"
    "the current one and steps to the next one, while a lone address\n"
    "(5, $, 3,7) prints the addressed lines.\n";

/* --- разбор и исполнение одной команды ------------------------------------- */

/* Возвращает 1 — выйти из редактора, 0 — продолжать. */
static int do_command(char *s)
{
    char *p = s;
    int lo = 1, hi = nlines;
    int have = parse_range(&p, &lo, &hi);

    while (*p == ' ' || *p == '\t')
        p++;

    int cmd = *p++;
    int quit_after = 0;

    if (cmd == 'x') {                   /* x — то же, что wq                 */
        cmd = 'w';
        quit_after = 1;
    } else if (cmd == 'w' && *p == 'q') {
        quit_after = 1;
    }

    switch (cmd) {
    case '\0':                          /* пустая строка                     */
        if (nlines == 0)
            return 0;
        if (have) {                     /* «5», «$», «3,7» в одиночку:       *
                                         * адрес сам по себе = показать его  */
            if (!check_range(lo, hi))
                return 0;
            print_range(lo, hi);
            cur = hi;
            return 0;
        }
        if (cur < 1)
            cur = 1;
        print_line(cur);
        if (cur < nlines)
            cur++;                      /* ...и шагнуть дальше: Enter листает */
        return 0;

    case 'h':
    case '?':
        printf("%s", help_text);
        return 0;

    case '=':
        printf("%d\n", have ? hi : nlines);
        return 0;

    case 'p':
        if (nlines == 0)                /* пусто — печатать нечего, молча     */
            return 0;
        if (!have) {
            lo = 1;
            hi = nlines;
        }
        if (!check_range(lo, hi))
            return 0;
        print_range(lo, hi);
        cur = hi;
        return 0;

    case 'd':
        if (nlines == 0) {
            fprintf(2, "ed: empty buffer\n");
            return 0;
        }
        if (!have)
            lo = hi = cur > 0 ? cur : 1;
        if (!check_range(lo, hi))
            return 0;
        for (int n = hi; n >= lo; n--)  /* сверху вниз: номера не «плывут»    */
            delete_line(n - 1);
        dirty = 1;
        /* Курсор — на строке перед удаленным куском; если удалили всё,
         * некуда вставлять и смотреть — cur = 0. */
        cur = (lo > 1) ? lo - 1 : (nlines > 0 ? 1 : 0);
        return 0;

    case 'a':
    case 'i': {
        int pos;
        if (have)
            pos = (cmd == 'a') ? lo : lo - 1;   /* после адреса / перед ним  */
        else if (cur > 0)
            pos = (cmd == 'a') ? cur : cur - 1;
        else
            pos = (cmd == 'a') ? nlines : 0;    /* файла ещё нет: в конец/начало */
        if (pos < 0)
            pos = 0;
        if (pos > nlines)
            pos = nlines;
        insert_text(pos);
        return 0;
    }

    case 'w':
        if (quit_after && *p == 'q')
            p++;                        /* это было «wq», а не имя файла     */
        while (*p == ' ' || *p == '\t')
            p++;
        {
            const char *to = (!quit_after && *p) ? p
                                                 : (fname[0] ? fname : NULL);
            if (!to) {
                fprintf(2, "ed: no file name: w FILE\n");
                return 0;
            }
            if (do_save(to) < 0)
                return 0;               /* не записалось — не выходим        */
            return quit_after ? 1 : 0;
        }

    case 'q':
        if (*p == '!')                  /* q! — выйти, забыв правки           */
            return 1;
        if (dirty) {
            fprintf(2, "ed: unsaved changes: w first (or q!)\n");
            return 0;
        }
        return 1;

    default:
        fprintf(2, "ed: unknown command '%c', try h\n",
                cmd >= 32 && cmd < 127 ? cmd : '?');
        return 0;
    }
}

/* --- main ------------------------------------------------------------------ */

/* Открыть файл для правки: 0 — ок, -1 — сообщение напечатано, выходить. */
static int open_arg(const char *path)
{
    int rc;

    set_name(path);
    rc = load_file(fname);
    if (rc == -ENOENT) {
        printf("ed: %s: new file\n", fname);
        return 0;
    }
    if (rc == -ERANGE) {                /* править обрезанное = терять данные */
        fprintf(2, "ed: %s: too big for this editor (max %d lines, %d bytes)\n",
                fname, MAX_LINES, TEXT_MAX);
        return -1;
    }
    if (rc < 0) {
        fprintf(2, "ed: %s: %s\n", fname, strerror(-rc));
        return -1;
    }
    printf("ed: %s: read %d %s\n", fname, nlines, plural(nlines));
    cur = nlines;                       /* текущая — последняя: «a» продолжит */
    return 0;
}

/* Этап 37: в графическом сеансе ed — не строчный редактор, а команда
 * «открой Блокнот». Мост — два крошечных файла в /root (см. user/gui.c):
 * gui создаёт .gui-live, пока жив, и раз в ≤250 мс смотрит .gui-edit.
 * Здесь мы пишем туда путь и выходим; окно откроет сам GUI.
 *
 * На live-CD корень SFS read-only, поэтому файловый мост может быть
 * недоступен. Тогда тот же путь уходит через SYS_GUIEDIT (ядро хранит
 * одну строку; см. kernel/proc/syscall.c), а GUI забирает её на своём
 * тике. Если GUI нет вовсе, syscall возвращает ENODEV.
 *
 * В ТЕКСТОВОЙ консоли (GUI не запущен) остаётся прежний строчный ed —
 * так скрипты, iso-test и привычный console-редактор не ломаются.
 * Полноэкранный vim — отдельная команда, docs §28. */
static int request_notepad(const char *path)
{
    char abs[256];
    int fd, n = 0;
    int marker, queued = 0;

    if (path && *path) {
        /* GUI живёт в своём cwd (/), поэтому относительный путь шелла
         * обязан стать абсолютным здесь, пока cwd ещё наш. */
        if (*path == '/' || *path == '\\' ||
            (path[0] && path[1] == ':')) {
            while (path[n] && n < (int)sizeof(abs) - 1) {
                abs[n] = path[n];
                n++;
            }
        } else {
            char cwd[200];
            if (getcwd(cwd, sizeof(cwd)) < 0)
                cwd[0] = 0;
            for (int i = 0; cwd[i] && n < (int)sizeof(abs) - 2; i++)
                abs[n++] = cwd[i];
            if (n == 0 || (abs[n - 1] != '/' && abs[n - 1] != '\\'))
                abs[n++] = '/';
            for (int i = 0; path[i] && n < (int)sizeof(abs) - 1; i++)
                abs[n++] = path[i];
        }
        abs[n] = 0;
    } else {
        abs[0] = 0;
    }

    /* Обычный диск: сначала файловый мост — он же метка «GUI жив». */
    marker = open("/root/.gui-live", O_RDONLY, 0);
    if (marker >= 0) {
        close(marker);
        fd = open("/root/.gui-edit", O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd >= 0) {
            if (n > 0)
                write(fd, abs, n);
            close(fd);
            queued = 1;
        }
    }

    /* Read-only live-CD (или не удалось записать файл): kernel-очередь.
     * ENODEV здесь — нормальный признак текстовой консоли. */
    if (!queued && gui_edit_queue(abs) == 0)
        queued = 1;

    if (!queued) {
        if (marker >= 0) {
            fprintf(2, "ed: cannot queue Notepad request\n");
            return -1;
        }
        return 0;                      /* GUI не запущен — обычный ed       */
    }

    printf("ed: Notepad request: %s\n", n ? abs : "(untitled)");
    flush();
    return 1;
}

int main(int argc, char **argv)
{
    char buf[INPUT_MAX];
    int req;

    if (argc > 2) {
        fprintf(2, "usage: ed [FILE]\n");
        return 1;
    }

    req = request_notepad(argc == 2 ? argv[1] : NULL);
    if (req > 0)
        return 0;                      /* окно откроет живой /bin/gui       */
    if (req < 0)
        return 1;

    /* Оба возврата ниже идут через tty_restore(): шелл обязан получить
     * терминал ровно в том виде, в каком отдал (см. шапку tty_canonical_on). */
    tty_canonical_on();
    printf("ed: line editor (h = help, q = quit)\n");

    if (argc == 2 && open_arg(argv[1]) < 0) {
        tty_restore();
        return 1;
    }

    for (;;) {
        printf("* ");
        flush();
        if (read_line(buf, sizeof(buf)) < 0) {
            printf("\n");               /* stdin кончился: строка с "* " —    *
                                        * на экран, а не приклеена к шеллу   */
            break;
        }
        if (do_command(buf))
            break;
    }
    tty_restore();
    return 0;
}
