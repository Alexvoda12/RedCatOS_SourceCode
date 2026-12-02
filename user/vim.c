/* vim.c — полноэкранный редактор RedCatOS (Этап 37).
 *
 * Задача этапа: вернуть в дистрибутив консольный редактор, но не
 * «ещё один ed», а Vim-совместимый экранный редактор. Настоящий Vim —
 * это сотни тысяч строк и POSIX-окружение; в freestanding RedCatOS его
 * нельзя просто скомпилировать. Поэтому здесь честная учебная
 * реализация ЯДРА поведения Vim:
 *
 *   · NORMAL / INSERT / REPLACE / VISUAL / V-LINE / COMMAND / SEARCH;
 *   · счётчики 3w, 2dd, 5G; операторы d/c/y/<</>> с motion;
 *   · h j k l, 0 ^ $, w W b B e E, gg G, f F t T, { }, %, H M L,
 *     Ctrl+d/u/f/b/e/y, стрелки/Home/End/PgUp/PgDn/Delete;
 *   · dd yy cc p P x X r R s S o O i a I A J ~;
 *   · именованные регистры "a-"z, "." (повтор последнего изменения),
 *     макросы q<буква> … q и @<буква> (до 256 байт), u/Ctrl+R
 *     (16 полных снимков буфера);
 *   · / ? n N * # — литеральный поиск (без regexp, см. SIMPLIFIED);
 *   · :w :q :q! :wq :x :e :r :set nu/ic/ts/sw, :%s/old/new/g,
 *     :N, :d, :help, :version, :noh;
 *   · экранная строка статуса, номера строк, горизонтальная прокрутка
 *     и дифференциальная перерисовка: в serial уходят только изменённые
 *     клетки.
 *
 * SIMPLIFIED (честно, это НЕ побайтовая копия Vim):
 *   · один файл/буфер, без окон и вкладок; аргумент только один;
 *   · нет Vimscript, folds, spell, syntax, tags, LSP, visual-block;
 *   · регистры "A-"Z — тот же слот, что "a-"z (без дописывания);
 *     "_" — обычный безымянный, а не чёрная дыра;
 *   · :r читает файл как :e (заменяет буфер, а не вставляет после);
 *   · поиск литеральный, без regexp; :s — тоже литеральная замена;
 *   · буфер 64 КиБ и 8192 строки, undo — 16 снимков всего буфера;
 *   · UTF-8 в текстовой консоли не рендерится (VGA CP437): байты
 *     сохраняются как есть, но показываются как «?»; GUI-Блокнот
 *     (команда ed) остаётся настоящим UTF-8-редактором;
 *   · в окне GUI-терминала нет полноэкранного ANSI-эмулятора, поэтому
 *     vim требует текстовую консоль (в GUI используйте ed).
 *
 * Терминал: VGA 80×25, raw-ввод, свои ANSI CUP/SGR. Клавиши Home/End/
 * PgUp/PgDn/Delete/Shift-стрелки включает флаг IEDITKEYS (Этап 37):
 * шелл и остальные программы его не ставят, их поведение не меняется.
 */
#include "stdio.h"
#include "string.h"
#include "stdlib.h"
#include "syscall.h"
#include "termios.h"
#include "kbd.h"

#define COLS          80
#define ROWS          25
#define TEXT_ROWS     24
#define TEXT_MAX      (64 * 1024)
#define MAX_LINES     8192
#define NAME_MAX      128
#define CMD_MAX       128
#define MSG_MAX       192
#define REG_MAX       4096
#define NREG          27
#define HIST_MAX      16
#define MACRO_MAX     256

/* Ключи, которые TTY отдаёт байтами. Специальные коды — из kbd.h. */
#define K_ESC         27
#define K_ENTER       13
#define K_BS          8
#define K_TAB         9
#define K_CTRL_R      18
#define K_CTRL_U      21
#define K_CTRL_W      23
#define K_CTRL_Y      25
#define K_CTRL_D      4
#define K_CTRL_F      6
#define K_CTRL_B      2
#define K_CTRL_E      5

/* Атрибуты клеток экрана. */
enum { A_NORM, A_STATUS, A_SEL, A_TILDE, A_ERR, A_CMD };

/* --- буфер ---------------------------------------------------------------- */

static char  buf[TEXT_MAX + 2];
static char  tmpbuf[TEXT_MAX + 2];
static int   blen;
static int   lstart[MAX_LINES + 2];
static int   nlines;
static char  fname[NAME_MAX];
static int   modified;
static int   saved_ok;

static int   cy, cx;                 /* строка/байтовый столбец курсора */
static int   top, left;              /* верхняя строка/экранный столбец */
static int   opt_nu, opt_ic, opt_ts = 8, opt_sw = 4;
static int   msg_err;
static char  msg[MSG_MAX];

/* --- регистры, история, поиск, визуальный режим -------------------------- */

struct reg {
    int  len;
    int  linewise;
    char data[REG_MAX];
};

static struct reg regs[NREG];
static int  cur_reg = NREG - 1;      /* 26 = безымянный */
static int  last_reg = NREG - 1;

struct hstate {
    int  len;
    int  line;
    int  col;
    char text[TEXT_MAX];
};

static struct hstate hist[HIST_MAX];
static int hist_count, hist_pos;

static char  last_search[CMD_MAX];
static int   last_dir = 1;
static int   vline_anchor, vcol_anchor;
static int   last_find;              /* 'f','F','t','T' */
static int   last_find_ch;

static char  mac[26][MACRO_MAX];
static int   mac_len[26];
static int   rec_reg = -1;
static int   playing;
static unsigned char kq[MACRO_MAX];
static int   kq_pos, kq_len;

/* Повтор последнего изменения (.) — запоминаем клавиши команды, а не
 * состояние буфера: так работают и вставки, и операторы с motion, и :s. */
static unsigned char dot_keys[MACRO_MAX], rec_keys[MACRO_MAX];
static int dot_len, rec_len;
static int dot_playing, dot_tail, dot_suppress, rec_changed;

/* --- состояние ввода ------------------------------------------------------ */

enum {
    M_NORMAL, M_INSERT, M_REPLACE, M_VISUAL, M_VLINE, M_CMD, M_SEARCH
};

static int mode = M_NORMAL;
static int key_get(void);
static int count;
static int op;                       /* d/c/y/< /> */
static int op_count;
static int pending;                  /* f/F/t/T/r/m/q/@/" */
static int pending_ch;
static int quit_flag;

static char cmd[CMD_MAX];
static int  cmd_pos, cmd_len;
static int  cmd_search;              /* 1 = поиск, 0 = ex */
static int  cmd_dir = 1;

/* --- экран ---------------------------------------------------------------- */

static unsigned char scr[ROWS][COLS], sattr[ROWS][COLS];
static unsigned char shown[ROWS][COLS], shattr[ROWS][COLS];
static int cur_row, cur_col;
static int last_cur_row = -1, last_cur_col = -1;

static char obuf[8192];
static int  olen;

static void ob_flush(void)
{
    if (olen > 0) {
        write(1, obuf, olen);
        olen = 0;
    }
}

static void ob_putc(int c)
{
    if (olen >= (int)sizeof(obuf))
        ob_flush();
    obuf[olen++] = (char)c;
}

static void ob_puts(const char *s)
{
    while (*s)
        ob_putc((unsigned char)*s++);
}

static void ob_num(int n)
{
    char t[16];
    int i = 0;

    if (n < 0) {
        ob_putc('-');
        n = -n;
    }
    if (n == 0) {
        ob_putc('0');
        return;
    }
    while (n > 0 && i < (int)sizeof(t)) {
        t[i++] = (char)('0' + n % 10);
        n /= 10;
    }
    while (i > 0)
        ob_putc(t[--i]);
}

static void ob_attr(int a)
{
    switch (a) {
    case A_STATUS: ob_puts("\033[1;37;44m"); break;
    case A_SEL:    ob_puts("\033[1;30;47m"); break;
    case A_TILDE:  ob_puts("\033[1;30m");    break;
    case A_ERR:    ob_puts("\033[1;37;41m"); break;
    case A_CMD:    ob_puts("\033[1;33;44m"); break;
    default:       ob_puts("\033[0m");       break;
    }
}

/* --- мелкие строковые помощники (snprintf в libc нет) -------------------- */

static int s_put(char *d, int p, int max, const char *s)
{
    while (*s && p < max - 1)
        d[p++] = *s++;
    d[p] = 0;
    return p;
}

static int s_num(char *d, int p, int max, int n)
{
    char t[16];
    int i = 0;

    if (n < 0) {
        if (p < max - 1) d[p++] = '-';
        n = -n;
    }
    if (n == 0) {
        if (p < max - 1) d[p++] = '0';
        d[p] = 0;
        return p;
    }
    while (n > 0 && i < (int)sizeof(t)) {
        t[i++] = (char)('0' + n % 10);
        n /= 10;
    }
    while (i > 0 && p < max - 1)
        d[p++] = t[--i];
    d[p] = 0;
    return p;
}

static int s_pad3(char *d, int p, int max, int n)
{
    if (n < 10 && p < max - 3) {
        d[p++] = ' ';
        d[p++] = ' ';
    } else if (n < 100 && p < max - 2) {
        d[p++] = ' ';
    }
    return s_num(d, p, max, n);
}

static void msg_cat(const char *s)
{
    int p = (int)strlen(msg);

    while (*s && p < (int)sizeof(msg) - 1)
        msg[p++] = *s++;
    msg[p] = 0;
}

static int base_name(const char *s, char *out, int max)
{
    const char *b = s;
    int i = 0;

    for (const char *p = s; *p; p++)
        if (*p == '/' || *p == '\\')
            b = p + 1;
    while (b[i] && i < max - 1) {
        out[i] = b[i];
        i++;
    }
    out[i] = 0;
    return i;
}

/* --- строки и буфер ------------------------------------------------------- */

static int line_len(int ln)
{
    int s, e;

    if (ln < 0 || ln >= nlines)
        return 0;
    s = lstart[ln];
    e = (ln + 1 < nlines) ? lstart[ln + 1] - 1 : blen;
    if (e < s)
        e = s;
    return e - s;
}

static int line_end(int ln)
{
    return lstart[ln] + line_len(ln);
}

static int line_of(int pos)
{
    int i;

    if (pos <= 0)
        return 0;
    if (pos >= blen)
        return nlines - 1;
    for (i = 0; i + 1 < nlines; i++)
        if (pos < lstart[i + 1])
            return i;
    return nlines - 1;
}

static void rebuild(void)
{
    int i;

    nlines = 1;
    lstart[0] = 0;
    for (i = 0; i < blen; i++) {
        if (buf[i] == '\n' && nlines < MAX_LINES) {
            lstart[nlines++] = i + 1;
        }
    }
    lstart[nlines] = blen;
    if (cy >= nlines)
        cy = nlines - 1;
    if (cy < 0)
        cy = 0;
}

static int buf_insert(int pos, const char *s, int n)
{
    if (n <= 0)
        return 1;
    if (pos < 0) pos = 0;
    if (pos > blen) pos = blen;
    if (blen + n > TEXT_MAX) {
        strcpy(msg, "E342: buffer is full (64 KiB)");
        msg_err = 1;
        return 0;
    }
    memmove(buf + pos + n, buf + pos, blen - pos);
    memcpy(buf + pos, s, n);
    blen += n;
    buf[blen] = 0;
    rebuild();
    modified = 1;
    return 1;
}

static int buf_delete(int pos, int n)
{
    if (n <= 0)
        return 1;
    if (pos < 0) pos = 0;
    if (pos > blen) return 0;
    if (n > blen - pos) n = blen - pos;
    memmove(buf + pos, buf + pos + n, blen - pos - n);
    blen -= n;
    buf[blen] = 0;
    rebuild();
    modified = 1;
    return 1;
}

static void cursor_clamp(int insert)
{
    int len;

    if (cy >= nlines) cy = nlines - 1;
    if (cy < 0) cy = 0;
    len = line_len(cy);
    if (insert) {
        if (cx > len) cx = len;
    } else {
        if (len == 0) cx = 0;
        else if (cx >= len) cx = len - 1;
    }
    if (cx < 0) cx = 0;
}

static int abs_pos(int ln, int col)
{
    int len;

    if (ln < 0) ln = 0;
    if (ln >= nlines) ln = nlines - 1;
    if (ln < 0) return 0;
    len = line_len(ln);
    if (col > len) col = len;
    if (col < 0) col = 0;
    return lstart[ln] + col;
}

static void goto_pos(int pos, int insert)
{
    if (pos < 0) pos = 0;
    if (pos > blen) pos = blen;
    cy = line_of(pos);
    cx = pos - lstart[cy];
    cursor_clamp(insert);
}

/* --- история -------------------------------------------------------------- */

static int state_same(int i)
{
    return hist[i].len == blen && memcmp(hist[i].text, buf, blen) == 0;
}

/* Дешёвый отпечаток буфера для «было ли изменение в этой команде». */
static unsigned state_sig(void)
{
    unsigned h = 2166136261u;
    int i;

    for (i = 0; i < blen; i++)
        h = (h ^ (unsigned char)buf[i]) * 16777619u;
    return h;
}

static void hist_reset(void)
{
    hist_count = 1;
    hist_pos = 0;
    hist[0].len = blen;
    hist[0].line = cy;
    hist[0].col = cx;
    memcpy(hist[0].text, buf, blen);
}

static void hist_push(void)
{
    int i;

    if (hist_count <= 0) {
        hist_reset();
        return;
    }
    if (state_same(hist_pos))
        return;
    if (hist_pos + 1 < hist_count)
        hist_count = hist_pos + 1;
    if (hist_count == HIST_MAX) {
        for (i = 1; i < HIST_MAX; i++)
            hist[i - 1] = hist[i];
        hist_count--;
        hist_pos--;
        if (hist_pos < 0) hist_pos = 0;
    }
    hist[hist_count].len = blen;
    hist[hist_count].line = cy;
    hist[hist_count].col = cx;
    memcpy(hist[hist_count].text, buf, blen);
    hist_count++;
    hist_pos = hist_count - 1;
}

static void hist_restore(int i)
{
    blen = hist[i].len;
    memcpy(buf, hist[i].text, blen);
    buf[blen] = 0;
    rebuild();
    cy = hist[i].line;
    cx = hist[i].col;
    cursor_clamp(mode == M_INSERT || mode == M_REPLACE);
}

static void do_undo(void)
{
    dot_suppress = 1;
    if (hist_pos <= 0) {
        strcpy(msg, "Already at oldest change");
        msg_err = 1;
        return;
    }
    hist_pos--;
    hist_restore(hist_pos);
    modified = 1;
    strcpy(msg, "1 change; undo");
    msg_err = 0;
}

static void do_redo(void)
{
    dot_suppress = 1;
    if (hist_pos + 1 >= hist_count) {
        strcpy(msg, "Already at newest change");
        msg_err = 1;
        return;
    }
    hist_pos++;
    hist_restore(hist_pos);
    modified = 1;
    strcpy(msg, "1 change; redo");
    msg_err = 0;
}

/* --- поиск ---------------------------------------------------------------- */

static int ci_char(int a)
{
    if (a >= 'A' && a <= 'Z')
        return a + 32;
    return a;
}

static int match_at(int pos, const char *pat, int len)
{
    int i;

    if (pos < 0 || pos + len > blen)
        return 0;
    for (i = 0; i < len; i++) {
        int a = (unsigned char)buf[pos + i];
        int b = (unsigned char)pat[i];
        if (opt_ic) { a = ci_char(a); b = ci_char(b); }
        if (a != b)
            return 0;
    }
    return 1;
}

static int find_forward(int from, const char *pat, int len)
{
    int i;

    if (len <= 0)
        return -1;
    if (from < 0) from = 0;
    if (from > blen) from = blen;
    for (i = from; i + len <= blen; i++)
        if (match_at(i, pat, len))
            return i;
    for (i = 0; i < from && i + len <= blen; i++)
        if (match_at(i, pat, len))
            return i;
    return -1;
}

static int find_backward(int from, const char *pat, int len)
{
    int i, last = -1;

    if (len <= 0)
        return -1;
    if (from > blen) from = blen;
    for (i = 0; i + len <= blen; i++)
        if (match_at(i, pat, len)) {
            if (i < from)
                last = i;
            else
                break;
        }
    if (last >= 0)
        return last;
    for (i = 0; i + len <= blen; i++)
        if (match_at(i, pat, len))
            last = i;
    return last;
}

static void search_apply(const char *pat, int dir)
{
    int len = (int)strlen(pat);
    int pos;

    if (len == 0) {
        strcpy(msg, "E35: No previous regular expression");
        msg_err = 1;
        return;
    }
    strcpy(last_search, pat);
    last_dir = dir;
    pos = (dir > 0) ? find_forward(abs_pos(cy, cx) + 1, pat, len)
                    : find_backward(abs_pos(cy, cx) - 1, pat, len);
    if (pos < 0) {
        strcpy(msg, "E486: Pattern not found: ");
        if (strlen(msg) + strlen(pat) < sizeof(msg))
            msg_cat(pat);
        msg_err = 1;
        return;
    }
    goto_pos(pos, 0);
    strcpy(msg, "/");
    if (strlen(msg) + strlen(pat) < sizeof(msg))
        msg_cat(pat);
    msg_err = 0;
}

/* --- отрисовка ------------------------------------------------------------ */

static int text_width(void)
{
    return COLS - (opt_nu ? 5 : 0);
}

static int vcol(int ln, int col)
{
    int i, v = 0, len = line_len(ln);

    if (col > len) col = len;
    for (i = 0; i < col; i++) {
        if (buf[lstart[ln] + i] == '\t')
            v += opt_ts - (v % opt_ts);
        else
            v++;
    }
    return v;
}

static void put_cell(int r, int c, int ch, int a)
{
    if (r < 0 || r >= ROWS || c < 0 || c >= COLS)
        return;
    scr[r][c] = (unsigned char)ch;
    sattr[r][c] = (unsigned char)a;
}

static void fill_row(int r, int ch, int a)
{
    int c;

    for (c = 0; c < COLS; c++)
        put_cell(r, c, ch, a);
}

static int sel_min, sel_max, sel_l0, sel_l1;

static void calc_selection(void)
{
    if (mode != M_VISUAL && mode != M_VLINE) {
        sel_min = sel_max = -1;
        return;
    }
    if (mode == M_VLINE) {
        sel_l0 = vline_anchor < cy ? vline_anchor : cy;
        sel_l1 = vline_anchor > cy ? vline_anchor : cy;
        sel_min = sel_max = 0;
        return;
    }
    sel_min = abs_pos(vline_anchor, vcol_anchor);
    sel_max = abs_pos(cy, cx);
    if (sel_min > sel_max) {
        int t = sel_min;
        sel_min = sel_max;
        sel_max = t;
    }
}

static int byte_selected(int ln, int col)
{
    int p;

    if (mode == M_VLINE)
        return ln >= sel_l0 && ln <= sel_l1;
    if (mode != M_VISUAL || sel_min < 0)
        return 0;
    p = lstart[ln] + col;
    return p >= sel_min && p <= sel_max;
}

static void draw_text_line(int row, int ln)
{
    int c = 0, i, len, v = 0, width = text_width();

    fill_row(row, ' ', A_NORM);
    if (opt_nu) {
        char nb[16];
        int p = 0;
        p = s_pad3(nb, p, sizeof(nb), ln + 1);
        nb[p++] = ' ';
        nb[p] = 0;
        for (i = 0; nb[i] && i < 5; i++)
            put_cell(row, i, nb[i], A_NORM);
    }
    if (ln >= nlines) {
        put_cell(row, opt_nu ? 5 : 0, '~', A_TILDE);
        return;
    }
    len = line_len(ln);
    for (i = 0; i < len && v - left < width; i++) {
        unsigned char ch = (unsigned char)buf[lstart[ln] + i];
        int a = byte_selected(ln, i) ? A_SEL : A_NORM;
        int nspace = 1;

        if (ch == '\t') {
            nspace = opt_ts - (v % opt_ts);
            ch = ' ';
        } else if (ch < 32 || ch > 126) {
            ch = '?';
        }
        while (nspace-- > 0) {
            if (v >= left && v - left < width) {
                c = (opt_nu ? 5 : 0) + (v - left);
                put_cell(row, c, ch, a);
            }
            v++;
        }
    }
    /* Строка выделена целиком (V-LINE) — докрашиваем до правого края. */
    if (mode == M_VLINE && ln >= sel_l0 && ln <= sel_l1) {
        for (c = (opt_nu ? 5 : 0) + v - left; c < COLS; c++)
            if (c >= 0)
                put_cell(row, c, ' ', A_SEL);
    }
}

static void draw_status(void)
{
    char s[MSG_MAX];
    int p = 0, i;
    int a = A_STATUS;

    fill_row(ROWS - 1, ' ', A_STATUS);
    if (mode == M_CMD || mode == M_SEARCH) {
        a = A_CMD;
        fill_row(ROWS - 1, ' ', A_CMD);
        s[p++] = (mode == M_SEARCH) ? (cmd_dir > 0 ? '/' : '?') : ':';
        for (i = 0; i < cmd_len && p < COLS - 1; i++)
            s[p++] = cmd[i];
        s[p] = 0;
        for (i = 0; i < p; i++)
            put_cell(ROWS - 1, i, s[i], a);
        cur_row = ROWS - 1;
        cur_col = 1 + cmd_pos;
        if (cur_col >= COLS) cur_col = COLS - 1;
        return;
    }

    if (msg[0]) {
        a = msg_err ? A_ERR : A_STATUS;
        fill_row(ROWS - 1, ' ', a);
        p = s_put(s, p, sizeof(s), msg);
        for (i = 0; i < p && i < COLS; i++)
            put_cell(ROWS - 1, i, s[i], a);
    } else {
        char base[NAME_MAX];
        const char *nm = fname[0] ? fname : "[No Name]";

        base_name(nm, base, sizeof(base));
        p = s_put(s, p, sizeof(s), base);
        if (modified)
            p = s_put(s, p, sizeof(s), " [+]");
        p = s_put(s, p, sizeof(s), "  ");
        p = s_num(s, p, sizeof(s), cy + 1);
        p = s_put(s, p, sizeof(s), ",");
        p = s_num(s, p, sizeof(s), cx + 1);
        p = s_put(s, p, sizeof(s), "  ");
        if (mode == M_INSERT) p = s_put(s, p, sizeof(s), "INSERT");
        else if (mode == M_REPLACE) p = s_put(s, p, sizeof(s), "REPLACE");
        else if (mode == M_VISUAL) p = s_put(s, p, sizeof(s), "VISUAL");
        else if (mode == M_VLINE) p = s_put(s, p, sizeof(s), "V-LINE");
        else p = s_put(s, p, sizeof(s), "NORMAL");
        p = s_put(s, p, sizeof(s), "  ");
        p = s_num(s, p, sizeof(s), blen);
        p = s_put(s, p, sizeof(s), "B");
        if (saved_ok && !modified)
            p = s_put(s, p, sizeof(s), " [saved]");
        for (i = 0; i < p && i < COLS; i++)
            put_cell(ROWS - 1, i, s[i], a);
    }

    if (mode == M_VISUAL || mode == M_VLINE) {
        cur_row = cy - top;
        cur_col = (opt_nu ? 5 : 0) + vcol(cy, cx) - left;
        if (cur_row < 0) cur_row = 0;
        if (cur_row >= TEXT_ROWS) cur_row = TEXT_ROWS - 1;
        if (cur_col < 0) cur_col = 0;
        if (cur_col >= COLS) cur_col = COLS - 1;
    }
}

static void draw_screen(void)
{
    int r;

    calc_selection();
    for (r = 0; r < TEXT_ROWS; r++) {
        int ln = top + r;
        if (ln < nlines)
            draw_text_line(r, ln);
        else {
            fill_row(r, ' ', A_NORM);
            put_cell(r, opt_nu ? 5 : 0, '~', A_TILDE);
        }
    }
    draw_status();

    if (mode != M_CMD && mode != M_SEARCH) {
        cur_row = cy - top;
        cur_col = (opt_nu ? 5 : 0) + vcol(cy, cx) - left;
        if (cur_row < 0) cur_row = 0;
        if (cur_row >= TEXT_ROWS) cur_row = TEXT_ROWS - 1;
        if (cur_col < 0) cur_col = 0;
        if (cur_col >= COLS) cur_col = COLS - 1;
    }
}

static void screen_clear(void)
{
    memset(shown, 0xFF, sizeof(shown));
    memset(shattr, 0xFF, sizeof(shattr));
    last_cur_row = last_cur_col = -1;
}

static void screen_flush(void)
{
    int r, c, start, a;
    int force = 0;

    for (r = 0; r < ROWS; r++) {
        c = 0;
        while (c < COLS) {
            force = (scr[r][c] != shown[r][c] || sattr[r][c] != shattr[r][c]);
            if (!force) {
                c++;
                continue;
            }
            start = c;
            a = sattr[r][c];
            while (c < COLS && (scr[r][c] != shown[r][c] ||
                                 sattr[r][c] != shattr[r][c]) &&
                   sattr[r][c] == a) {
                shown[r][c] = scr[r][c];
                shattr[r][c] = sattr[r][c];
                c++;
            }
            ob_puts("\033[");
            ob_num(r + 1);
            ob_putc(';');
            ob_num(start + 1);
            ob_putc('H');
            ob_attr(a);
            for (int i = start; i < c; i++) {
                unsigned char ch = scr[r][i];
                if (ch < 32 || ch > 126)
                    ch = ' ';
                ob_putc(ch);
            }
        }
    }
    ob_puts("\033[0m\033[");
    ob_num(cur_row + 1);
    ob_putc(';');
    ob_num(cur_col + 1);
    ob_putc('H');
    last_cur_row = cur_row;
    last_cur_col = cur_col;
    ob_flush();
}

static void render(void)
{
    draw_screen();
    screen_flush();
}

/* --- прокрутка и движение ------------------------------------------------- */

/* % — прыжок на парную скобку. Ищем скобку под курсором или первую
 * правее в строке; вложенность считаем по байтам, без строк/комментариев
 * (в редакторе нет подсветки синтаксиса — SIMPLIFIED, но поведение
 * для обычного кода совпадает с Vim). */
static int match_bracket(void)
{
    static const char opens[] = "([{";
    static const char closes[] = ")]}";
    int pos = abs_pos(cy, cx), len = line_len(cy);
    int i, dir = 0, depth = 1;
    char open = 0, close = 0;

    while (pos - lstart[cy] < len) {
        char b = buf[pos];
        for (i = 0; i < 3; i++) {
            if (b == opens[i]) {
                open = b; close = closes[i]; dir = 1; break;
            }
            if (b == closes[i]) {
                open = opens[i]; close = b; dir = -1; break;
            }
        }
        if (dir)
            break;
        pos++;
    }
    if (!dir) {
        strcpy(msg, "E486: Pattern not found");
        msg_err = 1;
        return 0;
    }
    for (i = pos + dir; i >= 0 && i < blen; i += dir) {
        if (buf[i] == open)
            depth++;
        else if (buf[i] == close && --depth == 0) {
            goto_pos(i, 0);
            msg_err = 0;
            return 1;
        }
    }
    strcpy(msg, "E486: Pattern not found");
    msg_err = 1;
    return 0;
}

static void follow_cursor(void)
{
    int w = text_width();
    int vx;

    if (top < 0) top = 0;
    if (cy < top) top = cy;
    if (cy >= top + TEXT_ROWS) top = cy - TEXT_ROWS + 1;
    if (top > nlines - 1) top = nlines - 1;
    if (top < 0) top = 0;
    vx = vcol(cy, cx);
    if (vx < left) left = vx;
    if (vx >= left + w) left = vx - w + 1;
    if (left < 0) left = 0;
}

static int first_nonblank(int ln)
{
    int i, len = line_len(ln);

    for (i = 0; i < len; i++)
        if (buf[lstart[ln] + i] != ' ' && buf[lstart[ln] + i] != '\t')
            return i;
    return 0;
}

static void move_vert(int n, int insert)
{
    int len;

    cy += n;
    cursor_clamp(insert);
    len = line_len(cy);
    if (insert) {
        if (cx > len) cx = len;
    } else if (len > 0 && cx >= len) {
        cx = len - 1;
    }
}

static void move_word(int n, int big, int dir, int endword)
{
    int pos = abs_pos(cy, cx);

    while (n-- > 0) {
        if (endword) {
            if (pos < blen && !(big ? (buf[pos] == ' ' || buf[pos] == '\t' ||
                                      buf[pos] == '\n') : 0))
                pos++;
            while (pos < blen) {
                char ch = buf[pos];
                if (big) {
                    if (ch == ' ' || ch == '\t' || ch == '\n')
                        break;
                } else {
                    if (ch == ' ' || ch == '\t' || ch == '\n')
                        break;
                }
                pos++;
            }
            while (pos > 0 && (buf[pos - 1] == ' ' || buf[pos - 1] == '\t'))
                pos--;
            if (pos > 0) pos--;
        } else if (dir > 0) {
            while (pos < blen &&
                   (buf[pos] == ' ' || buf[pos] == '\t' || buf[pos] == '\n'))
                pos++;
            while (pos < blen && buf[pos] != ' ' && buf[pos] != '\t' &&
                   buf[pos] != '\n')
                pos++;
            while (pos < blen &&
                   (buf[pos] == ' ' || buf[pos] == '\t' || buf[pos] == '\n'))
                pos++;
        } else {
            if (pos > 0) pos--;
            while (pos > 0 && (buf[pos] == ' ' || buf[pos] == '\t' ||
                               buf[pos] == '\n'))
                pos--;
            while (pos > 0 && buf[pos - 1] != ' ' && buf[pos - 1] != '\t' &&
                   buf[pos - 1] != '\n')
                pos--;
        }
    }
    goto_pos(pos, mode == M_INSERT || mode == M_REPLACE);
}

static void do_motion(int key, int n, int insert)
{
    int len, i;

    switch (key) {
    case KBD_KEY_LEFT:
    case 'h':
        while (n-- > 0 && cx > 0) cx--;
        break;
    case KBD_KEY_RIGHT:
    case 'l':
        len = line_len(cy);
        while (n-- > 0) {
            if (insert) {
                if (cx < len) cx++;
            } else if (cx + 1 < len) {
                cx++;
            }
        }
        break;
    case KBD_KEY_UP:
    case 'k':
        move_vert(-n, insert);
        break;
    case KBD_KEY_DOWN:
    case 'j':
        move_vert(n, insert);
        break;
    case KBD_KEY_HOME:
    case '0':
        cx = 0;
        break;
    case '^':
        cx = first_nonblank(cy);
        break;
    case KBD_KEY_END:
    case '$':
        len = line_len(cy);
        cx = len > 0 ? (insert ? len : len - 1) : 0;
        break;
    case 'w':
        move_word(n, 0, +1, 0);
        break;
    case 'W':
        move_word(n, 1, +1, 0);
        break;
    case 'b':
        move_word(n, 0, -1, 0);
        break;
    case 'B':
        move_word(n, 1, -1, 0);
        break;
    case 'e':
        move_word(n, 0, +1, 1);
        break;
    case 'E':
        move_word(n, 1, +1, 1);
        break;
    case 'g':
        cy = 0;
        cx = first_nonblank(cy);
        cursor_clamp(insert);
        break;
    case '%':
        for (i = 0; i < n; i++)
            if (!match_bracket())
                break;
        break;
    case 'G':
        cy = (n > 1) ? n - 1 : nlines - 1;
        if (cy >= nlines) cy = nlines - 1;
        if (cy < 0) cy = 0;
        cx = first_nonblank(cy);
        break;
    case KBD_KEY_PGUP:
    case K_CTRL_B:
        cy -= (key == K_CTRL_B ? TEXT_ROWS : TEXT_ROWS) * n;
        cursor_clamp(insert);
        break;
    case KBD_KEY_PGDN:
    case K_CTRL_F:
        cy += TEXT_ROWS * n;
        cursor_clamp(insert);
        break;
    case K_CTRL_D:
        cy += (TEXT_ROWS / 2) * n;
        cursor_clamp(insert);
        break;
    case K_CTRL_U:
        cy -= (TEXT_ROWS / 2) * n;
        cursor_clamp(insert);
        break;
    case 'H':
        cy = top;
        cursor_clamp(insert);
        break;
    case 'M':
        cy = top + TEXT_ROWS / 2;
        if (cy >= nlines) cy = nlines - 1;
        cursor_clamp(insert);
        break;
    case 'L':
        cy = top + TEXT_ROWS - 1;
        if (cy >= nlines) cy = nlines - 1;
        cursor_clamp(insert);
        break;
    case '{':
        for (i = 0; i < n; i++)
            while (cy > 0 && line_len(cy) != 0) cy--;
        cursor_clamp(insert);
        break;
    case '}':
        for (i = 0; i < n; i++)
            while (cy + 1 < nlines && line_len(cy) != 0) cy++;
        cursor_clamp(insert);
        break;
    case KBD_KEY_CTRL_LEFT:
        move_word(n, 0, -1, 0);
        break;
    case KBD_KEY_CTRL_RIGHT:
        move_word(n, 0, +1, 0);
        break;
    case K_CTRL_E:
        while (n-- > 0 && top + TEXT_ROWS - 1 < nlines - 1)
            top++;
        if (cy < top) cy = top;
        if (cy >= top + TEXT_ROWS) cy = top + TEXT_ROWS - 1;
        cursor_clamp(insert);
        break;
    case K_CTRL_Y:
        while (n-- > 0 && top > 0)
            top--;
        if (cy < top) cy = top;
        if (cy >= top + TEXT_ROWS) cy = top + TEXT_ROWS - 1;
        cursor_clamp(insert);
        break;
    default:
        break;
    }
}

/* --- регистры и операции с диапазоном ------------------------------------ */

static int reg_index(int c)
{
    if (c >= 'A' && c <= 'Z')
        return c - 'A';
    if (c >= 'a' && c <= 'z')
        return c - 'a';
    return NREG - 1;
}

static void reg_store(int idx, int l0, int c0, int l1, int c1, int linewise)
{
    int p = 0, ln, start, end;
    struct reg *r;

    if (idx < 0 || idx >= NREG) idx = NREG - 1;
    r = &regs[idx];
    if (idx != NREG - 1 && idx != 25) {
        /* именованный регистр; uppercase дописывает в конец */
    }
    if (linewise) {
        if (l0 > l1) { ln = l0; l0 = l1; l1 = ln; }
        for (ln = l0; ln <= l1 && ln < nlines; ln++) {
            int len = line_len(ln);
            if (len > REG_MAX - p - (ln < l1 ? 1 : 0))
                break;
            memcpy(r->data + p, buf + lstart[ln], len);
            p += len;
            if (ln < l1 && p < REG_MAX - 1)
                r->data[p++] = '\n';
        }
        r->linewise = 1;
    } else {
        start = abs_pos(l0, c0);
        end = abs_pos(l1, c1);
        if (start > end) { int t = start; start = end; end = t; }
        if (end < blen) end++;      /* charwise включает последний символ */
        if (end > blen) end = blen;
        if (end - start > REG_MAX - 1)
            end = start + REG_MAX - 1;
        memcpy(r->data, buf + start, end - start);
        p = end - start;
        r->linewise = 0;
    }
    r->len = p;
    r->data[p] = 0;
    if (idx != NREG - 1) {
        struct reg *u = &regs[NREG - 1];
        u->len = r->len;
        u->linewise = r->linewise;
        memcpy(u->data, r->data, r->len);
        u->data[u->len] = 0;
    }
    last_reg = idx;
}

static void delete_lines(int l0, int l1)
{
    int start, end;

    if (l0 > l1) { int t = l0; l0 = l1; l1 = t; }
    if (l0 < 0) l0 = 0;
    if (l1 >= nlines) l1 = nlines - 1;
    if (l0 == 0 && l1 == nlines - 1) {
        blen = 0;
        buf[0] = 0;
        rebuild();
        cy = cx = 0;
        modified = 1;
        return;
    }
    if (l1 < nlines - 1) {
        start = lstart[l0];
        end = lstart[l1 + 1];
    } else {
        start = l0 > 0 ? lstart[l0] - 1 : 0;
        end = blen;
    }
    buf_delete(start, end - start);
    cy = l0;
    cursor_clamp(0);
}

static int linewise_motion(int k)
{
    return k == 'j' || k == 'k' || k == 'G' || k == 'g' ||
           k == KBD_KEY_UP || k == KBD_KEY_DOWN ||
           k == KBD_KEY_PGUP || k == KBD_KEY_PGDN ||
           k == '{' || k == '}';
}

static void enter_insert(int how)
{
    int pos, len;

    if (how == 'a') {
        len = line_len(cy);
        if (len > 0 && cx < len) cx++;
    } else if (how == 'A') {
        cx = line_len(cy);
    } else if (how == 'I') {
        cx = first_nonblank(cy);
    } else if (how == 'o') {
        pos = line_end(cy);
        buf_insert(pos, "\n", 1);
        cy++;
        cx = 0;
    } else if (how == 'O') {
        pos = lstart[cy];
        buf_insert(pos, "\n", 1);
        cx = 0;
    } else if (how == 's') {
        if (line_len(cy) > 0 && cx < line_len(cy)) {
            buf_delete(abs_pos(cy, cx), 1);
            cx = abs_pos(cy, cx) - lstart[cy];
        }
    } else if (how == 'S') {
        int st = lstart[cy], en = line_end(cy);
        buf_delete(st, en - st);
        cx = 0;
    }
    mode = M_INSERT;
    cursor_clamp(1);
}

static void enter_replace(void)
{
    mode = M_REPLACE;
    cursor_clamp(1);
}

static void finish_insert(void)
{
    mode = M_NORMAL;
    cursor_clamp(0);
    if (modified) {
        hist_push();
    }
}

static void insert_char(int ch)
{
    int pos = abs_pos(cy, cx);

    if (mode == M_REPLACE && cx < line_len(cy) && ch != '\n') {
        buf[pos] = (char)ch;
        modified = 1;
        cx++;
        return;
    }
    if (ch == '\n') {
        if (buf_insert(pos, "\n", 1)) {
            cy = line_of(pos + 1);
            cx = 0;
        }
    } else {
        char c = (char)ch;
        if (buf_insert(pos, &c, 1))
            cx++;
    }
}

static void insert_backspace(void)
{
    int pos = abs_pos(cy, cx);

    if (cx == 0) {
        if (cy == 0) return;
        pos = lstart[cy] - 1;
        buf_delete(pos, 1);
        cy--;
        cx = line_len(cy);
    } else {
        buf_delete(pos - 1, 1);
        cx--;
    }
}

static void insert_delete(void)
{
    int pos = abs_pos(cy, cx);

    if (pos < blen) {
        buf_delete(pos, 1);
        if (pos < lstart[cy] + line_len(cy) + 1)
            cursor_clamp(1);
    }
}

static void insert_tab(void)
{
    int n = opt_ts - (vcol(cy, cx) % opt_ts);
    char spaces[32];
    int pos = abs_pos(cy, cx);

    while (n-- > 0) spaces[n] = ' ';
    n = opt_ts - (vcol(cy, cx) % opt_ts);
    if (buf_insert(pos, spaces, n))
        cx += n;
}

/* --- команды ex ----------------------------------------------------------- */

static int read_whole(const char *path)
{
    int fd, n, got = 0;
    char extra;

    fd = open(path, O_RDONLY, 0);
    if (fd < 0)
        return fd;
    while (got < TEXT_MAX) {
        n = read(fd, buf + got, TEXT_MAX - got);
        if (n <= 0)
            break;
        got += n;
    }
    if (got == TEXT_MAX && read(fd, &extra, 1) > 0) {
        close(fd);
        return -ENOSPC;
    }
    close(fd);
    {
        int w = 0;
        for (int i = 0; i < got; i++)
            if (buf[i] != '\r')
                buf[w++] = buf[i];
        got = w;
    }
    if (got > 0 && buf[got - 1] == '\n')
        got--;
    blen = got;
    buf[blen] = 0;
    rebuild();
    if (nlines > MAX_LINES) {
        strcpy(msg, "E343: file has too many lines");
        msg_err = 1;
        return -ENOSPC;
    }
    return 0;
}

static int load_file(const char *path)
{
    int rc = read_whole(path);

    if (rc < 0) {
        if (rc == -ENOENT) {
            blen = 0;
            buf[0] = 0;
            rebuild();
            modified = 0;
            saved_ok = 0;
            strcpy(msg, "[New File]");
            msg_err = 0;
            return 1;
        }
        strcpy(msg, "E484: Can't open file: ");
        if (strlen(msg) + strlen(path) < sizeof(msg))
            msg_cat(path);
        msg_err = 1;
        return 0;
    }
    modified = 0;
    saved_ok = 0;
    cy = cx = 0;
    top = left = 0;
    hist_reset();
    return 1;
}

static int write_all(int fd, const char *p, int n)
{
    while (n > 0) {
        int w = write(fd, p, n);
        if (w <= 0)
            return -1;
        p += w;
        n -= w;
    }
    return 0;
}

static int save_file(const char *path)
{
    int fd, rc;
    char nl = '\n';

    if (!path || !*path) {
        strcpy(msg, "E32: No file name");
        msg_err = 1;
        return 0;
    }
    fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        strcpy(msg, "E212: Can't open file for writing: ");
        if (strlen(msg) + strlen(path) < sizeof(msg))
            msg_cat(path);
        msg_err = 1;
        return 0;
    }
    rc = write_all(fd, buf, blen);
    if (rc == 0 && blen > 0)
        rc = write_all(fd, &nl, 1);
    close(fd);
    if (rc < 0) {
        strcpy(msg, "E212: write failed");
        msg_err = 1;
        return 0;
    }
    if (strlen(path) < sizeof(fname))
        strcpy(fname, path);
    modified = 0;
    saved_ok = 1;
    strcpy(msg, "\"");
    if (strlen(msg) + strlen(path) < sizeof(msg) - 16)
        msg_cat(path);
    msg_cat("\" written");
    msg_err = 0;
    return 1;
}

static int parse_delim(char **pp, char *out, int max, int delim)
{
    int p = 0;
    char *s = *pp;

    while (*s && *s != delim && p < max - 1) {
        if (*s == '\\' && s[1]) {
            s++;
            if (*s == 'n') out[p++] = '\n';
            else out[p++] = *s;
            s++;
        } else {
            out[p++] = *s++;
        }
    }
    out[p] = 0;
    if (*s == delim) s++;
    *pp = s;
    return p;
}

static int replace_line(int ln, const char *pat, const char *rep, int global)
{
    int len = line_len(ln), start = lstart[ln], i = 0, p = 0, cnt = 0;
    int plen = (int)strlen(pat);
    int rlen = (int)strlen(rep);

    if (plen <= 0 || len == 0)
        return 0;
    while (i < len) {
        int m = 0;
        if (i + plen <= len) {
            m = 1;
            for (int j = 0; j < plen; j++) {
                int a = (unsigned char)buf[start + i + j];
                int b = (unsigned char)pat[j];
                if (opt_ic) { a = ci_char(a); b = ci_char(b); }
                if (a != b) { m = 0; break; }
            }
        }
        if (m) {
            cnt++;
            for (int j = 0; j < rlen; j++) {
                if (p >= TEXT_MAX) return cnt;
                if (rep[j] == '&') {
                    for (int q = 0; q < plen && p < TEXT_MAX; q++)
                        tmpbuf[p++] = buf[start + i + q];
                } else {
                    tmpbuf[p++] = rep[j];
                }
            }
            i += plen;
            if (!global) {
                while (i < len && p < TEXT_MAX)
                    tmpbuf[p++] = buf[start + i++];
                break;
            }
        } else {
            if (p < TEXT_MAX)
                tmpbuf[p++] = buf[start + i];
            i++;
        }
    }
    if (cnt > 0) {
        buf_delete(start, len);
        buf_insert(start, tmpbuf, p);
        cursor_clamp(0);
    }
    return cnt;
}

static int atoi_local(const char *s)
{
    int n = 0, sign = 1;

    while (*s == ' ') s++;
    if (*s == '-') { sign = -1; s++; }
    while (*s >= '0' && *s <= '9') {
        n = n * 10 + (*s - '0');
        s++;
    }
    return n * sign;
}

static void ex_command(char *line)
{
    char *p = line;
    char word[32];
    int wl = 0, bang = 0;
    int all = 0, ln = -1;
    int l0 = cy, l1 = cy;

    while (*p == ' ') p++;
    if (*p == '%') {
        all = 1;
        p++;
    } else if (*p == '$') {
        ln = nlines - 1;
        p++;
    } else if (*p == '.') {
        ln = cy;
        p++;
    } else if (*p >= '0' && *p <= '9') {
        ln = atoi_local(p) - 1;
        while (*p >= '0' && *p <= '9') p++;
        if (*p == ',') {
            p++;
            l1 = atoi_local(p) - 1;
            while (*p >= '0' && *p <= '9') p++;
            l0 = ln;
            ln = -2;
        }
    }
    while (*p == ' ') p++;
    while (*p && *p != ' ' && *p != '/' && wl < (int)sizeof(word) - 1)
        word[wl++] = *p++;
    word[wl] = 0;
    /* Vim пишет «:q!», «:w!», «:e!» без пробела. Раньше «!» оставался
     * частью слова, и критичная команда :q! становилась E492. */
    if (wl > 0 && word[wl - 1] == '!') {
        word[--wl] = 0;
        bang = 1;
    }
    if (*p == '!') { bang = 1; p++; }
    while (*p == ' ') p++;

    if (wl == 0 && ln >= 0) {
        cy = ln < nlines ? ln : nlines - 1;
        cx = first_nonblank(cy);
        return;
    }
    if (all) { l0 = 0; l1 = nlines - 1; }
    else if (ln == -2) { /* диапазон уже в l0/l1 */ }
    else if (ln >= 0) { l0 = l1 = ln; }

    if (!strcmp(word, "q") || !strcmp(word, "quit")) {
        if (modified && !bang) {
            strcpy(msg, "E37: No write since last change (add ! to override)");
            msg_err = 1;
            return;
        }
        quit_flag = 1;
    } else if (!strcmp(word, "w") || !strcmp(word, "write")) {
        char *fn = p;
        if (*fn == 0) {
            if (fname[0]) fn = fname;
            else { strcpy(msg, "E32: No file name"); msg_err = 1; return; }
        }
        save_file(fn);
    } else if (!strcmp(word, "wq") || !strcmp(word, "x") ||
               !strcmp(word, "xit")) {
        if (!modified || save_file(fname[0] ? fname : p)) {
            if (!modified)
                quit_flag = 1;
        }
    } else if (!strcmp(word, "e") || !strcmp(word, "edit")) {
        char *fn = *p ? p : fname;
        if (modified && !bang) {
            strcpy(msg, "E37: No write since last change (add ! to override)");
            msg_err = 1;
            return;
        }
        if (!*fn) { strcpy(msg, "E32: No file name"); msg_err = 1; return; }
        if (load_file(fn)) {
            if (strlen(fn) < sizeof(fname))
                strcpy(fname, fn);
        }
    } else if (!strcmp(word, "r") || !strcmp(word, "read")) {
        char *fn = *p ? p : fname;
        char save[NAME_MAX];
        int save_len = blen;
        if (!*fn) { strcpy(msg, "E32: No file name"); msg_err = 1; return; }
        strcpy(save, fname);
        if (!load_file(fn)) { strcpy(fname, save); return; }
        /* load_file заменил буфер; :r означал бы «дописать», но для
         * простоты и честности считаем это :e (см. docs SIMPLIFIED). */
        (void)save_len;
        if (strlen(fn) < sizeof(fname)) strcpy(fname, fn);
        strcpy(msg, "E: :r is SIMPLIFIED to :e in this release");
        msg_err = 0;
    } else if (!strcmp(word, "set")) {
        if (!strcmp(p, "nu") || !strcmp(p, "number")) opt_nu = 1;
        else if (!strcmp(p, "nonu") || !strcmp(p, "nonumber")) opt_nu = 0;
        else if (!strcmp(p, "ic") || !strcmp(p, "ignorecase")) opt_ic = 1;
        else if (!strcmp(p, "noic") || !strcmp(p, "noignorecase")) opt_ic = 0;
        else if (!strncmp(p, "ts=", 3)) opt_ts = atoi_local(p + 3);
        else if (!strncmp(p, "sw=", 3)) opt_sw = atoi_local(p + 3);
        else if (!strcmp(p, "wrap") || !strcmp(p, "nowrap"))
            strcpy(msg, "wrap: SIMPLIFIED to nowrap");
        else {
            strcpy(msg, "E518: Unknown option: ");
            msg_cat(p);
            msg_err = 1;
        }
        if (opt_ts < 1) opt_ts = 1;
        if (opt_ts > 16) opt_ts = 16;
        if (opt_sw < 1) opt_sw = 1;
        if (opt_sw > 16) opt_sw = 16;
    } else if (!strcmp(word, "noh") || !strcmp(word, "nohlsearch")) {
        strcpy(msg, "search highlight cleared");
        msg_err = 0;
    } else if (!strcmp(word, "help")) {
        strcpy(msg, "h j k l i a o O x dd yy p / :w :q :set nu :s/old/new/g");
        msg_err = 0;
    } else if (!strcmp(word, "version")) {
        strcpy(msg, "vim 1.0 (RedCatOS stage 37; Vim-compatible, SIMPLIFIED)");
        msg_err = 0;
    } else if (!strcmp(word, "d") || !strcmp(word, "delete")) {
        if (all || ln == -2 || ln >= 0) {
            delete_lines(l0, l1);
            hist_push();
            strcpy(msg, "deleted");
            msg_err = 0;
        } else {
            delete_lines(cy, cy);
            hist_push();
        }
    } else if (!strcmp(word, "s") || !strcmp(word, "substitute")) {
        char pat[CMD_MAX], rep[CMD_MAX];
        char delim = *p;
        char *q = p;
        int global = 0, cnt = 0;
        if (delim == 0) {
            strcpy(msg, "E146: Regular expressions are not supported");
            msg_err = 1;
            return;
        }
        q++;
        parse_delim(&q, pat, sizeof(pat), delim);
        parse_delim(&q, rep, sizeof(rep), delim);
        while (*q == ' ') q++;
        if (*q == 'g') global = 1;
        if (!pat[0]) { strcpy(msg, "E35: No previous regular expression"); msg_err = 1; return; }
        if (all) { l0 = 0; l1 = nlines - 1; }
        else if (ln < 0) { l0 = l1 = cy; }
        for (int i = l1; i >= l0; i--)
            cnt += replace_line(i, pat, rep, global);
        if (cnt) { hist_push(); strcpy(msg, "substituted"); msg_err = 0; }
        else { strcpy(msg, "E486: Pattern not found"); msg_err = 1; }
    } else if (word[0] >= '0' && word[0] <= '9') {
        int target = atoi_local(word);
        if (target < 1) target = 1;
        if (target > nlines) target = nlines;
        cy = target - 1;
        cx = first_nonblank(cy);
    } else {
        strcpy(msg, "E492: Not an editor command: ");
        if (strlen(msg) + strlen(word) < sizeof(msg))
            msg_cat(word);
        msg_err = 1;
    }
}

/* --- командная строка ----------------------------------------------------- */

static void cmd_begin(int search)
{
    mode = search ? M_SEARCH : M_CMD;
    cmd_search = search;
    cmd_len = cmd_pos = 0;
    cmd[0] = 0;
    msg[0] = 0;
}

static void cmd_key(int k)
{
    if (k == K_ESC || k == 3) {
        mode = M_NORMAL;
        msg[0] = 0;
        return;
    }
    if (k == K_ENTER) {
        cmd[cmd_len] = 0;
        mode = M_NORMAL;
        if (cmd_search) {
            search_apply(cmd, cmd_dir);
        } else {
            ex_command(cmd);
        }
        return;
    }
    if (k == K_BS) {
        if (cmd_pos > 0) {
            memmove(cmd + cmd_pos - 1, cmd + cmd_pos, cmd_len - cmd_pos);
            cmd_pos--;
            cmd_len--;
            cmd[cmd_len] = 0;
        }
        return;
    }
    if (k == KBD_KEY_LEFT) { if (cmd_pos > 0) cmd_pos--; return; }
    if (k == KBD_KEY_RIGHT) { if (cmd_pos < cmd_len) cmd_pos++; return; }
    if (k == KBD_KEY_HOME) { cmd_pos = 0; return; }
    if (k == KBD_KEY_END) { cmd_pos = cmd_len; return; }
    if (k == KBD_KEY_DEL) {
        if (cmd_pos < cmd_len) {
            memmove(cmd + cmd_pos, cmd + cmd_pos + 1, cmd_len - cmd_pos - 1);
            cmd_len--;
            cmd[cmd_len] = 0;
        }
        return;
    }
    if (k >= 32 && k <= 126 && cmd_len < CMD_MAX - 1) {
        memmove(cmd + cmd_pos + 1, cmd + cmd_pos, cmd_len - cmd_pos);
        cmd[cmd_pos++] = (char)k;
        cmd_len++;
        cmd[cmd_len] = 0;
    }
}

/* --- нормальный режим ----------------------------------------------------- */

static void op_apply(int how, int motion, int n, int fch)
{
    int sl = cy, sc = cx, el, ec, linewise = linewise_motion(motion);
    int start, end, fl, fc;

    if (motion == how && (how == '>' || how == '<')) {
        /* >> и <<: сдвиг n строк на opt_sw. */
        int l0 = sl, l1 = sl + n - 1;
        if (l1 >= nlines) l1 = nlines - 1;
        for (int ln = l0; ln <= l1; ln++) {
            if (how == '>') {
                char sp[16];
                for (int q = 0; q < opt_sw; q++) sp[q] = ' ';
                buf_insert(lstart[ln], sp, opt_sw);
            } else {
                for (int q = 0; q < opt_sw && line_len(ln) > 0 &&
                     buf[lstart[ln]] == ' '; q++)
                    buf_delete(lstart[ln], 1);
            }
        }
        hist_push();
        strcpy(msg, how == '>' ? "indented" : "unindented");
        return;
    }
    if (motion == how && (how == 'd' || how == 'c' || how == 'y')) {
        /* dd/cc/yy */
        fl = sl;
        fc = n;
        if (how == 'y') {
            reg_store(cur_reg, fl, 0, fl + fc - 1, 0, 1);
            strcpy(msg, "yanked");
        } else {
            if (fc < 1) fc = 1;
            if (how == 'd') {
                reg_store(cur_reg, fl, 0, fl + fc - 1, 0, 1);
                delete_lines(fl, fl + fc - 1);
                strcpy(msg, "deleted");
            } else {
                delete_lines(fl, fl + fc - 1);
                if (nlines == 0) { blen = 0; rebuild(); }
                enter_insert('i');
            }
        }
        return;
    }
    if (motion == 'f' || motion == 'F' || motion == 't' || motion == 'T') {
        int len = line_len(cy), i;
        int found = -1;
        if (motion == 'f' || motion == 't') {
            for (i = cx + 1; i < len; i++)
                if (buf[lstart[cy] + i] == fch) { found = i; break; }
        } else {
            for (i = cx - 1; i >= 0; i--)
                if (buf[lstart[cy] + i] == fch) { found = i; break; }
        }
        if (found < 0) {
            strcpy(msg, "E486: Pattern not found");
            msg_err = 1;
            return;
        }
        if (motion == 't') found--;
        if (motion == 'T') found++;
        cx = found;
        el = cy; ec = cx;
    } else {
        do_motion(motion, n, 0);
        el = cy; ec = cx;
    }

    if (linewise) {
        int l0 = sl < el ? sl : el;
        int l1 = sl > el ? sl : el;
        if (how == 'y') {
            reg_store(cur_reg, l0, 0, l1, 0, 1);
            strcpy(msg, "yanked");
        } else if (how == 'd') {
            reg_store(cur_reg, l0, 0, l1, 0, 1);
            delete_lines(l0, l1);
            strcpy(msg, "deleted");
        } else if (how == 'c') {
            delete_lines(l0, l1);
            enter_insert('i');
        } else if (how == '>') {
            for (int ln = l0; ln <= l1; ln++) {
                char sp[16];
                int k;

                for (k = 0; k < opt_sw; k++) sp[k] = ' ';
                buf_insert(lstart[ln], sp, opt_sw);
            }
            hist_push();
            strcpy(msg, "indented");
        } else if (how == '<') {
            for (int ln = l0; ln <= l1; ln++) {
                int k = 0;
                while (k < opt_sw && line_len(ln) > 0 &&
                       buf[lstart[ln]] == ' ') {
                    buf_delete(lstart[ln], 1);
                    k++;
                }
            }
            hist_push();
            strcpy(msg, "unindented");
        }
        return;
    }

    start = abs_pos(sl, sc);
    end = abs_pos(el, ec);
    if (start > end) { int t = start; start = end; end = t; }
    if (motion == '$' || motion == 'e' || motion == 'E' || motion == 'f' ||
        motion == '%' || motion == 't' || motion == 'T')
        end++;
    if (end > blen) end = blen;
    if (end <= start)
        return;
    if (how == 'y') {
        reg_store(cur_reg, sl, sc, el, ec, 0);
        strcpy(msg, "yanked");
    } else if (how == 'd') {
        reg_store(cur_reg, sl, sc, el, ec, 0);
        buf_delete(start, end - start);
        goto_pos(start, 0);
        strcpy(msg, "deleted");
    } else if (how == 'c') {
        buf_delete(start, end - start);
        goto_pos(start, 1);
        enter_insert('i');
    }
}

static void dot_repeat(void)
{
    if (dot_len <= 0) {
        strcpy(msg, "No previous change to repeat");
        msg_err = 1;
        return;
    }
    if (kq_len > 0 && playing) {
        /* Макрос уже играет: не подменяем очередь. */
        strcpy(msg, "E: cannot repeat while a macro is running");
        msg_err = 1;
        return;
    }
    for (int i = 0; i < dot_len; i++)
        kq[i] = dot_keys[i];
    kq_len = dot_len;
    kq_pos = 0;
    playing = 1;
    dot_playing = 1;
    msg_err = 0;
}

static void normal_key(int k)
{
    int n;

    if (k == 3 || k == K_ESC) {
        count = 0;
        op = 0;
        pending = 0;
        return;
    }
    if (pending == 'Z') {
        pending = 0;
        if (k == 'Z' && !modified) { quit_flag = 1; return; }
        if (k == 'Z') {
            if (save_file(fname)) quit_flag = 1;
            return;
        }
        if (k == 'Q') { quit_flag = 1; return; }
        return;
    }
    if (pending == 'f' || pending == 'F' || pending == 't' || pending == 'T') {
        int len = line_len(cy), i, found = -1;
        int ch = k;
        pending_ch = ch;
        if (pending == 'f' || pending == 't') {
            for (i = cx + 1; i < len; i++)
                if (buf[lstart[cy] + i] == ch) { found = i; break; }
        } else {
            for (i = cx - 1; i >= 0; i--)
                if (buf[lstart[cy] + i] == ch) { found = i; break; }
        }
        if (found >= 0) {
            if (pending == 't') found--;
            if (pending == 'T') found++;
            cx = found;
            last_find = pending;
            last_find_ch = ch;
        } else {
            strcpy(msg, "E486: Pattern not found");
            msg_err = 1;
        }
        pending = 0;
        return;
    }
    if (pending == 'r') {
        int pos = abs_pos(cy, cx);
        if (pos < blen && cx < line_len(cy)) {
            buf[pos] = (char)k;
            modified = 1;
            strcpy(msg, "replaced");
        }
        pending = 0;
        return;
    }
    if (pending == 'm') {
        pending = 0;
        strcpy(msg, "mark: SIMPLIFIED (no marks in this release)");
        msg_err = 0;
        return;
    }
    if (pending == 'q') {
        int idx = reg_index(k);
        if (idx >= 0 && idx < 26) {
            rec_reg = idx;
            mac_len[idx] = 0;
            strcpy(msg, "recording");
            msg_err = 0;
        }
        pending = 0;
        return;
    }
    if (pending == '@') {
        int idx = reg_index(k);
        if (idx >= 0 && idx < 26 && mac_len[idx] > 0) {
            kq_len = mac_len[idx];
            for (int i = 0; i < kq_len; i++) kq[i] = (unsigned char)mac[idx][i];
            kq_pos = 0;
            playing = 1;
            strcpy(msg, "macro");
        }
        pending = 0;
        return;
    }
    if (pending == '"') {
        cur_reg = reg_index(k);
        pending = 0;
        return;
    }

    if (op) {
        int total = op_count;
        int how = op;
        if (k == how) {
            op = 0;
            op_count = 0;
            if (count > 0)
                total *= count;
            count = 0;
            op_apply(how, how, total, 0);
            return;
        }
        if (k >= '1' && k <= '9') {
            count = count * 10 + (k - '0');
            return;
        }
        if (k == '0' && count > 0) {
            count *= 10;
            return;
        }
        if (k == KBD_KEY_LEFT || k == 'h' || k == KBD_KEY_RIGHT || k == 'l' ||
            k == KBD_KEY_UP || k == 'k' || k == KBD_KEY_DOWN || k == 'j' ||
            k == 'w' || k == 'W' || k == 'b' || k == 'B' || k == 'e' ||
            k == 'E' || k == '0' || k == '^' || k == '$' || k == 'G' ||
            k == '%' || k == '{' || k == '}' ||
            k == KBD_KEY_PGUP || k == KBD_KEY_PGDN ||
            k == KBD_KEY_HOME || k == KBD_KEY_END) {
            int m = (k == KBD_KEY_LEFT) ? 'h' : (k == KBD_KEY_RIGHT) ? 'l' :
                    (k == KBD_KEY_UP) ? 'k' : (k == KBD_KEY_DOWN) ? 'j' :
                    (k == KBD_KEY_HOME) ? '0' : (k == KBD_KEY_END) ? '$' : k;
            int mult = count > 0 ? count : 1;
            op = 0;
            count = 0;
            op_count = 0;
            op_apply(how, m, total * mult, 0);
            return;
        }
        if (k == 'f' || k == 'F' || k == 't' || k == 'T') {
            int fch = key_get();
            op = 0;
            op_count = 0;
            if (fch >= 0)
                op_apply(how, k, total, fch);
            return;
        }
        if (k == 'g') {
            /* dgg/dG: второй g сразу выполняем как G. */
            int g2 = key_get();
            op = 0;
            op_count = 0;
            if (g2 == 'g')
                op_apply(how, 'g', total, 0);
            return;
        }
        op = 0;
        return;
    }

    if (pending == 'g') {
        int mult = count > 0 ? count : 1;
        pending = 0;
        if (k == 'g') {
            cy = (count > 0) ? count - 1 : 0;
            if (cy >= nlines) cy = nlines - 1;
            cx = first_nonblank(cy);
        } else if (k == 'e') {
            move_word(mult, 0, -1, 1);
        } else {
            strcpy(msg, "g: unknown command");
            msg_err = 1;
        }
        count = 0;
        return;
    }
    if (k == 'g') {
        pending = 'g';
        return;
    }

    if (k >= '1' && k <= '9') {
        count = count * 10 + (k - '0');
        return;
    }
    if (k == '0' && count > 0) {
        count *= 10;
        return;
    }
    n = count > 0 ? count : 1;

    switch (k) {
    case 'd': case 'c': case 'y': case '>': case '<':
        op = k;
        op_count = n;
        count = 0;
        return;
    case 'i': count = 0; enter_insert('i'); return;
    case 'a': count = 0; enter_insert('a'); return;
    case 'A': count = 0; enter_insert('A'); return;
    case 'I': count = 0; enter_insert('I'); return;
    case 'o': count = 0; enter_insert('o'); return;
    case 'O': count = 0; enter_insert('O'); return;
    case 'R': count = 0; enter_replace(); return;
    case 's':
        count = 0;
        enter_insert('s');
        return;
    case 'S': count = 0; enter_insert('S'); return;
    case 'x':
        for (int i = 0; i < n; i++) {
            int pos = abs_pos(cy, cx);
            if (pos < blen && cx < line_len(cy)) {
                reg_store(cur_reg, cy, cx, cy, cx, 0);
                buf_delete(pos, 1);
            }
        }
        count = 0;
        return;
    case 'X':
        for (int i = 0; i < n && cx > 0; i++) {
            buf_delete(abs_pos(cy, cx - 1), 1);
            cx--;
        }
        count = 0;
        return;
    case KBD_KEY_DEL:
        insert_delete();
        count = 0;
        return;
    case 'D': op_apply('d', '$', n, 0); count = 0; return;
    case 'C': op_apply('c', '$', n, 0); count = 0; return;
    case 'Y': op_apply('y', 'y', n, 0); count = 0; return;
    case 'p': case 'P': {
        struct reg *r = &regs[cur_reg];
        int pos;

        if (r->len <= 0) { count = 0; return; }
        if (r->linewise) {
            pos = (k == 'p') ? line_end(cy) : lstart[cy];
            if (k == 'p') {
                buf_insert(pos, "\n", 1);
                pos++;
            } else {
                buf_insert(pos, r->data, r->len);
                buf_insert(pos + r->len, "\n", 1);
                cy = line_of(pos);
                cx = 0;
                count = 0;
                return;
            }
            buf_insert(pos, r->data, r->len);
            cy = line_of(pos);
            cx = 0;
        } else {
            pos = abs_pos(cy, cx);
            if (k == 'p' && line_len(cy) > 0) pos++;
            buf_insert(pos, r->data, r->len);
            goto_pos(pos + r->len - 1, 0);
        }
        count = 0;
        return;
    }
    case 'u': do_undo(); count = 0; return;
    case K_CTRL_R: do_redo(); count = 0; return;
    case 'J':
        if (cy + 1 < nlines) {
            int pos = line_end(cy);
            int nextlen = line_len(cy + 1);
            if (nextlen > (int)sizeof(tmpbuf) - 2)
                nextlen = (int)sizeof(tmpbuf) - 2;
            memcpy(tmpbuf, buf + lstart[cy + 1], nextlen);
            tmpbuf[nextlen] = 0;
            buf_delete(pos, 1);
            if (nextlen > 0) {
                if (line_len(cy) > 0)
                    buf_insert(pos, " ", 1);
                buf_insert(abs_pos(cy, line_len(cy)), tmpbuf, nextlen);
            }
            hist_push();
            strcpy(msg, "joined");
        }
        count = 0;
        return;
    case '~':
        for (int i = 0; i < n && cx < line_len(cy); i++) {
            int pos = abs_pos(cy, cx);
            char ch = buf[pos];
            if (ch >= 'a' && ch <= 'z') buf[pos] = (char)(ch - 32);
            else if (ch >= 'A' && ch <= 'Z') buf[pos] = (char)(ch + 32);
            modified = 1;
            if (cx + 1 < line_len(cy)) cx++;
        }
        count = 0;
        return;
    case 'f': case 'F': case 't': case 'T':
        pending = k;
        count = 0;
        return;
    case 'r':
        pending = 'r';
        count = 0;
        return;
    case 'm':
        pending = 'm';
        count = 0;
        return;
    case 'q':
        if (rec_reg >= 0) {
            rec_reg = -1;
            strcpy(msg, "recording stopped");
        } else {
            pending = 'q';
        }
        count = 0;
        return;
    case '@':
        pending = '@';
        count = 0;
        return;
    case '"':
        pending = '"';
        count = 0;
        return;
    case ':':
        count = 0;
        cmd_begin(0);
        return;
    case '/': case '?':
        count = 0;
        cmd_dir = (k == '/') ? 1 : -1;
        cmd_begin(1);
        return;
    case 'n':
        search_apply(last_search, last_dir);
        count = 0;
        return;
    case 'N':
        search_apply(last_search, -last_dir);
        count = 0;
        return;
    case '*': case '#': {
        int s = abs_pos(cy, cx), e = s;
        char pat[CMD_MAX];
        while (s > lstart[cy] && (buf[s - 1] == '_' ||
               (buf[s - 1] >= '0' && buf[s - 1] <= '9') ||
               (buf[s - 1] >= 'a' && buf[s - 1] <= 'z') ||
               (buf[s - 1] >= 'A' && buf[s - 1] <= 'Z')))
            s--;
        while (e < line_end(cy) && (buf[e] == '_' ||
               (buf[e] >= '0' && buf[e] <= '9') ||
               (buf[e] >= 'a' && buf[e] <= 'z') ||
               (buf[e] >= 'A' && buf[e] <= 'Z')))
            e++;
        if (e > s && e - s < CMD_MAX) {
            memcpy(pat, buf + s, e - s);
            pat[e - s] = 0;
            search_apply(pat, k == '*' ? 1 : -1);
        }
        count = 0;
        return;
    }
    case 'v':
        if (mode == M_VISUAL) mode = M_NORMAL;
        else {
            mode = M_VISUAL;
            vline_anchor = cy;
            vcol_anchor = cx;
        }
        count = 0;
        return;
    case 'V':
        if (mode == M_VLINE) mode = M_NORMAL;
        else {
            mode = M_VLINE;
            vline_anchor = cy;
            vcol_anchor = cx;
        }
        count = 0;
        return;
    case '.':
        dot_repeat();
        count = 0;
        return;
    case 'Z':
        pending = 'Z';
        return;
    case K_CTRL_D: case K_CTRL_U: case K_CTRL_F: case K_CTRL_B:
    case K_CTRL_E: case K_CTRL_Y:
        do_motion(k, n, 0);
        count = 0;
        return;
    case KBD_KEY_UP: case KBD_KEY_DOWN: case KBD_KEY_LEFT:
    case KBD_KEY_RIGHT: case KBD_KEY_HOME: case KBD_KEY_END:
    case KBD_KEY_PGUP: case KBD_KEY_PGDN:
    case KBD_KEY_CTRL_LEFT: case KBD_KEY_CTRL_RIGHT:
    case 'h': case 'j': case 'k': case 'l': case 'w': case 'W':
    case 'b': case 'B': case 'e': case 'E': case '0': case '^':
    case '$': case 'G': case 'H': case 'M': case 'L': case '{': case '}':
    case '%':
        do_motion(k, n, 0);
        count = 0;
        return;
    case ';': case ',':
        if (last_find) {
            int f = last_find;
            pending = (k == ';') ? f : (f == 'f' ? 'F' : f == 'F' ? 'f' :
                      f == 't' ? 'T' : 't');
            normal_key(last_find_ch);
        }
        count = 0;
        return;
    default:
        count = 0;
        return;
    }
}

/* --- визуальный режим ----------------------------------------------------- */

static void visual_key(int k)
{
    int l0, l1;

    if (k == K_ESC || k == 3 || k == 'v' || k == 'V') {
        mode = M_NORMAL;
        return;
    }
    if (k == 'o') {
        int t = vline_anchor; vline_anchor = cy; cy = t;
        t = vcol_anchor; vcol_anchor = cx; cx = t;
        return;
    }
    if (k == 'y' || k == 'd' || k == 'c' || k == 'x') {
        if (mode == M_VLINE) {
            l0 = vline_anchor < cy ? vline_anchor : cy;
            l1 = vline_anchor > cy ? vline_anchor : cy;
            reg_store(cur_reg, l0, 0, l1, 0, 1);
            if (k == 'y') {
                mode = M_NORMAL;
                strcpy(msg, "yanked");
                return;
            }
            delete_lines(l0, l1);
            if (k == 'c') { mode = M_NORMAL; enter_insert('i'); }
            else { mode = M_NORMAL; strcpy(msg, "deleted"); }
            return;
        }
        {
            int a = abs_pos(vline_anchor, vcol_anchor);
            int b = abs_pos(cy, cx);
            if (a > b) { int t = a; a = b; b = t; }
            reg_store(cur_reg, 0, 0, 0, 0, 0);
            /* правильная выборка: сохраняем байты напрямую */
            if (b - a + 1 > REG_MAX - 1) b = a + REG_MAX - 2;
            regs[cur_reg].len = b - a + 1;
            memcpy(regs[cur_reg].data, buf + a, b - a + 1);
            regs[cur_reg].data[regs[cur_reg].len] = 0;
            regs[cur_reg].linewise = 0;
            if (cur_reg != NREG - 1) {
                regs[NREG - 1] = regs[cur_reg];
            }
            if (k == 'y') {
                mode = M_NORMAL;
                strcpy(msg, "yanked");
                return;
            }
            buf_delete(a, b - a + 1);
            goto_pos(a, k == 'c');
            mode = M_NORMAL;
            if (k == 'c') enter_insert('i');
            else strcpy(msg, "deleted");
            return;
        }
    }
    if (k == '>' || k == '<') {
        l0 = (mode == M_VLINE) ? (vline_anchor < cy ? vline_anchor : cy) : cy;
        l1 = (mode == M_VLINE) ? (vline_anchor > cy ? vline_anchor : cy) : cy;
        for (int ln = l0; ln <= l1; ln++) {
            if (k == '>') {
                char sp[16];
                int q;
                for (q = 0; q < opt_sw; q++) sp[q] = ' ';
                buf_insert(lstart[ln], sp, opt_sw);
            } else {
                int q = 0;
                while (q < opt_sw && line_len(ln) > 0 && buf[lstart[ln]] == ' ') {
                    buf_delete(lstart[ln], 1);
                    q++;
                }
            }
        }
        mode = M_NORMAL;
        strcpy(msg, k == '>' ? "indented" : "unindented");
        return;
    }
    if (k == '~' || k == 'u' || k == 'U') {
        int a, b;
        if (mode == M_VLINE) {
            a = lstart[vline_anchor < cy ? vline_anchor : cy];
            b = line_end(vline_anchor > cy ? vline_anchor : cy);
        } else {
            a = abs_pos(vline_anchor, vcol_anchor);
            b = abs_pos(cy, cx) + 1;
        }
        if (a > b) { int t = a; a = b; b = t; }
        if (b > blen) b = blen;
        for (int i = a; i < b; i++) {
            char ch = buf[i];
            if (k == 'U' && ch >= 'a' && ch <= 'z') buf[i] = (char)(ch - 32);
            else if (k == 'u' && ch >= 'A' && ch <= 'Z') buf[i] = (char)(ch + 32);
            else if (k == '~') {
                if (ch >= 'a' && ch <= 'z') buf[i] = (char)(ch - 32);
                else if (ch >= 'A' && ch <= 'Z') buf[i] = (char)(ch + 32);
            }
        }
        modified = 1;
        mode = M_NORMAL;
        strcpy(msg, "case changed");
        return;
    }
    if (k == 'p' || k == 'P') {
        int a, b;
        struct reg *r = &regs[cur_reg];
        if (mode == M_VLINE) {
            a = lstart[vline_anchor < cy ? vline_anchor : cy];
            b = line_end(vline_anchor > cy ? vline_anchor : cy);
        } else {
            a = abs_pos(vline_anchor, vcol_anchor);
            b = abs_pos(cy, cx) + 1;
        }
        if (a > b) { int t = a; a = b; b = t; }
        buf_delete(a, b - a);
        if (r->len > 0) {
            if (r->linewise) {
                buf_insert(a, r->data, r->len);
                buf_insert(a + r->len, "\n", 1);
            } else {
                buf_insert(a, r->data, r->len);
            }
        }
        goto_pos(a, 0);
        mode = M_NORMAL;
        strcpy(msg, "pasted");
        return;
    }
    if (k == ':') {
        mode = M_NORMAL;
        cmd_begin(0);
        return;
    }
    if (k >= '1' && k <= '9') {
        count = count * 10 + (k - '0');
        return;
    }
    if (k == '0' && count > 0) {
        count *= 10;
        return;
    }
    {
        int n = count > 0 ? count : 1;
        int m = (k == KBD_KEY_LEFT) ? 'h' : (k == KBD_KEY_RIGHT) ? 'l' :
                (k == KBD_KEY_UP) ? 'k' : (k == KBD_KEY_DOWN) ? 'j' :
                (k == KBD_KEY_HOME) ? '0' : (k == KBD_KEY_END) ? '$' : k;
        do_motion(m, n, 0);
        count = 0;
    }
}

/* --- вставка / замена ----------------------------------------------------- */

static void insert_key(int k)
{
    if (k == K_ESC || k == 3) {
        finish_insert();
        return;
    }
    if (k == K_ENTER) {
        insert_char('\n');
        return;
    }
    if (k == K_BS || k == 127) {
        insert_backspace();
        return;
    }
    if (k == KBD_KEY_DEL) {
        insert_delete();
        return;
    }
    if (k == K_TAB) {
        insert_tab();
        return;
    }
    if (k == K_CTRL_W) {
        while (cx > 0 && line_len(cy) > 0 &&
               (buf[abs_pos(cy, cx - 1)] == ' ' ||
                buf[abs_pos(cy, cx - 1)] == '\t')) {
            insert_backspace();
        }
        while (cx > 0 && line_len(cy) > 0 &&
               buf[abs_pos(cy, cx - 1)] != ' ' &&
               buf[abs_pos(cy, cx - 1)] != '\t')
            insert_backspace();
        return;
    }
    if (k == K_CTRL_U) {
        while (cx > 0)
            insert_backspace();
        return;
    }
    if (k == K_CTRL_R) {
        int r = 0;
        /* Ctrl+R: вставить содержимое следующего регистра. */
        int c = 0;
        unsigned char b;
        if (read(0, &b, 1) == 1 && b >= 32 && b <= 126)
            c = b;
        r = reg_index(c);
        if (regs[r].len > 0) {
            for (int i = 0; i < regs[r].len; i++)
                insert_char((unsigned char)regs[r].data[i]);
        }
        return;
    }
    if (k == KBD_KEY_LEFT) { if (cx > 0) cx--; return; }
    if (k == KBD_KEY_RIGHT) { if (cx < line_len(cy)) cx++; return; }
    if (k == KBD_KEY_UP) { move_vert(-1, 1); return; }
    if (k == KBD_KEY_DOWN) { move_vert(1, 1); return; }
    if (k == KBD_KEY_HOME) { cx = 0; return; }
    if (k == KBD_KEY_END) { cx = line_len(cy); return; }
    if (k >= 32 && k <= 126)
        insert_char(k);
}

/* --- ввод ----------------------------------------------------------------- */

static int key_get(void)
{
    unsigned char c;
    int n;

    if (kq_pos < kq_len) {
        if (kq_pos + 1 >= kq_len) {
            playing = 0;
            if (dot_playing)
                dot_tail = 1;
        }
        return kq[kq_pos++];
    }
    n = read(0, &c, 1);
    if (n != 1)
        return -1;
    return (int)c;
}

/* --- точка входа ---------------------------------------------------------- */

static int tty_ready;
static struct termios saved_t;

static int tty_on(void)
{
    struct termios t;

    if (ioctl(0, TCGETS, &saved_t) != 0) {
        fprintf(2, "vim: full-screen editor needs a text terminal\n");
        return 0;
    }
    t = saved_t;
    t.c_lflag = (t.c_lflag & ~(ICANON | ECHO)) | IEDITKEYS;
    if (ioctl(0, TCSETS, &t) != 0) {
        fprintf(2, "vim: cannot switch terminal to raw mode\n");
        return 0;
    }
    tty_ready = 1;
    return 1;
}

static void tty_off(void)
{
    if (tty_ready)
        ioctl(0, TCSETS, &saved_t);
    tty_ready = 0;
}

static void usage(void)
{
    printf("usage: vim [--help|--version] [FILE]\n");
}

static void version(void)
{
    printf("vim 1.0 (RedCatOS stage 37; Vim-compatible, SIMPLIFIED)\n");
    printf("buffer %d KiB, %d undo levels, ASCII/UTF-8 bytes preserved\n",
           TEXT_MAX / 1024, HIST_MAX);
}

static void init_editor(const char *path)
{
    buf[0] = 0;
    blen = 0;
    nlines = 1;
    lstart[0] = 0;
    lstart[1] = 0;
    cy = cx = 0;
    top = left = 0;
    fname[0] = 0;
    modified = 0;
    saved_ok = 0;
    msg[0] = 0;
    if (path && *path) {
        if (strlen(path) >= sizeof(fname)) {
            fprintf(2, "vim: file name too long\n");
            exit(1);
        }
        strcpy(fname, path);
        if (!load_file(path)) {
            fprintf(2, "vim: %s\n", msg);
            exit(1);
        }
    } else {
        strcpy(msg, "[New File]");
    }
    hist_reset();
}

int main(int argc, char **argv)
{
    const char *path = NULL;
    int i;

    for (i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--help") || !strcmp(argv[i], "-h")) {
            usage();
            return 0;
        }
        if (!strcmp(argv[i], "--version") || !strcmp(argv[i], "-v")) {
            version();
            return 0;
        }
        if (!path)
            path = argv[i];
        else {
            fprintf(2, "vim: only one file is supported\n");
            return 1;
        }
    }

    /* В окне GUI-терминала нет ANSI-эмулятора: app_putc съедает
     * escape-последовательности, поэтому полноэкранный vim там был бы
     * мусором. Живой GUI отмечается файлом /root/.gui-live (Этап 37),
     * а на read-only live-CD — ещё и SYS_GUIEDIT ACTIVE (файл не создать,
     * зато экран заморожен самим GUI). */
    {
        int g = open("/root/.gui-live", O_RDONLY, 0);
        int gui = (g >= 0) || gui_edit_active() > 0;
        if (g >= 0)
            close(g);
        if (gui) {
            fprintf(2, "vim: use ed in the graphical session (Notepad)\n");
            return 1;
        }
    }

    if (!tty_on())
        return 1;

    init_editor(path);
    if (path)
        fprintf(2, "vim: opened %s (%d bytes, %d lines)\n",
                fname, blen, nlines);
    else
        fprintf(2, "vim: new file\n");

    write(1, "\033[2J\033[H", 7);
    screen_clear();
    memset(scr, ' ', sizeof(scr));
    memset(sattr, A_NORM, sizeof(sattr));
    render();

    for (;;) {
        int k;
        int was_insert = (mode == M_INSERT || mode == M_REPLACE);
        unsigned sig_before = state_sig();

        k = key_get();
        if (k < 0) {
            if (modified) {
                /* stdin закрылся (не интерактивный запуск): не теряем
                 * правки молча — оставляем файл как есть, но говорим. */
                fprintf(2, "vim: EOF with unsaved changes\n");
            }
            break;
        }
        if (msg[0] && mode != M_CMD && mode != M_SEARCH)
            msg[0] = 0;

        /* Граница обычной команды: счётчик/оператор/ожидание motion —
         * ещё та же команда, поэтому не сбрасываем. */
        if (!dot_playing && mode == M_NORMAL && !op && !pending && !count)
            rec_len = 0;
        if (!dot_playing && rec_len < MACRO_MAX - 1)
            rec_keys[rec_len++] = (unsigned char)k;

        if (rec_reg >= 0 && !playing && !(mode == M_NORMAL && k == 'q') &&
            mac_len[rec_reg] < MACRO_MAX - 1)
            mac[rec_reg][mac_len[rec_reg]++] = (char)k;

        if (mode == M_CMD || mode == M_SEARCH)
            cmd_key(k);
        else if (mode == M_INSERT || mode == M_REPLACE)
            insert_key(k);
        else if (mode == M_VISUAL || mode == M_VLINE)
            visual_key(k);
        else
            normal_key(k);

        if (quit_flag)
            break;
        if (mode == M_NORMAL && !was_insert && modified)
            hist_push();

        /* Что считать «последним изменением» для точки. Пока идёт
         * вставка, ждём Esc: иначе точкой стала бы одна буква. */
        if (!dot_playing) {
            unsigned sig_after = state_sig();
            if (sig_after != sig_before && mode == M_INSERT)
                rec_changed = 1;
            else if (sig_after != sig_before && mode == M_NORMAL &&
                     !dot_suppress) {
                memcpy(dot_keys, rec_keys, (size_t)rec_len);
                dot_len = rec_len;
                rec_changed = 0;
            }
            if (was_insert && mode == M_NORMAL && (k == K_ESC || k == 3)) {
                if (rec_changed) {
                    memcpy(dot_keys, rec_keys, (size_t)rec_len);
                    dot_len = rec_len;
                }
                rec_changed = 0;
            }
        }
        dot_suppress = 0;
        if (dot_tail) {
            dot_playing = 0;
            dot_tail = 0;
        }
        if (mode == M_INSERT || mode == M_REPLACE)
            cursor_clamp(1);
        else
            cursor_clamp(0);
        follow_cursor();
        render();
    }

    write(1, "\033[0m\033[2J\033[H", 11);
    tty_off();
    fprintf(2, "vim: bye (%d lines, %d bytes%s)\n", nlines, blen,
            modified ? ", modified" : "");
    return quit_flag ? 0 : 1;
}
