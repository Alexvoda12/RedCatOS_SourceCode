/* cc.c — интерпретатор языка C для RedCatOS (Этап 15).
 *
 * Задача: «почти полный C» прямо в ОС — файл `cc prog.c` исполняется, а
 * `cc` без аргументов живёт в REPL. Это НЕ компилятор: исходник
 * разбирается в байткод (одним проходом, как в picoc) и сразу
 * исполняется стековой машиной. Никакого ассемблера, никакой загрузки —
 * зато ошибки разбора и «сегфолты» ловятся с понятным сообщением и
 * номером строки.
 *
 * Как устроено (три слоя, как в настоящих интерпретаторах):
 *
 *   1. Лексер   — исходник → токены (идентификаторы, числа, строки,
 *                 операторы, ключевые слова).
 *   2. Парсер   — рекурсивный спуск, СРАЗУ генерирует байткод
 *                 (без AST: дерево здесь не нужно, код и есть дерево,
 *                 вырожденное в ленту). Разбор выражений — классическая
 *                 лестница приоритетов; деклараторы — по грамматике C
 *                 (указатели/массивы/функции в обе стороны, typedef).
 *   3. VM       — стековая машина по unsigned char code[]. Выполняет
 *                 опкоды, держит кадры функций в ОБЩЕЙ арене памяти.
 *
 * Главное архитектурное решение — ОДНА арена вместо настоящих
 * указателей: int32 «указатель» = смещение в статическом массиве mem[].
 * Из этого следует всё остальное:
 *
 *   · адресация проверяется на границы: запись мимо арены — это
 *     «segfault» с сообщением, а не молчаливое убийство процесса
 *     (настоящий C так не умеет — нам в плюс, это учебная ОС);
 *   · глубина рекурсии ИНТЕРПРЕТИРУЕМОГО кода ограничена размером
 *     арены, а не 16-КиБ стеком ядра: кадры функций живут в mem[],
 *     VM-код вообще не рекурсирует;
 *   · malloc/free — обычный аллокатор поверх куска той же арены.
 *
 * ПАМЯТЬ (арена mem[256 КиБ]):
 *
 *   [0 .. 64K)        постоянный bump: глобальные переменные, строковые
 *                     литералы, argv. Растёт при разборе, откатывается
 *                     при ошибке в REPL.
 *   [64K .. 192K)     куча malloc/free (адресно-сортированный список
 *                     блоков, слияние соседей при free).
 *   [192K .. 256K)    стек кадров функций, растёт ВНИЗ от 256K.
 *                     CALL = «frame_top -= размер кадра», RET = обратно.
 *
 * ЧЕСТНЫЕ ОГРАНИЧЕНИЯ (SIMPLIFIED, все задокументированы в docs §15):
 *   · только целые типы: void/char/int/unsigned(=int)/указатели/массивы/
 *     структуры/union/enum/typedef. float/double — ошибка разбора;
 *   · структуры в аргументах и в возврате передаются СКРЫТЫМ
 *     указателем (как в настоящем i386 ABI, только без caller-saved
 *     регистров) — присваивание и передача работают как в C;
 *   · case-метка — только константное выражение (как и требует C);
 *   · пребинк/постбинк, тернарник, запятая, все присваивания (+=, <<=,
 *     ...) — работают; goto — нет (в документированном списке).
 *
 * ОШИБКИ: свои setjmp/longjmp (libc их не даёт, а в REPL опечатка не
 * должна убивать сессию): ошибка разбора откатывает компилятор к
 * началу строки (код, символы, арену) и возвращает в приглашение.
 */
#ifdef CC_HOST
/* Хостовая сборка (make cc-hosttest): тот же файл компилируется системным
 * gcc и гоняет те же интерпретируемые программы — баг парсера виден за
 * секунды, без QEMU. Заголовки — системные (-Ilibc/include НЕ передаём,
 * иначе наша stdio.h перекроет POSIX). flush() в libc нет — и не нужен:
 * хостовая печать идёт прямо в write(). */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <unistd.h>
#include <fcntl.h>
#include <setjmp.h>
#define cc_setjmp   _setjmp
#define cc_longjmp  _longjmp
#define cc_jmp_buf  jmp_buf
#define CC_OUT_FLUSH()  ((void)0)
#define flush()         fflush(stdout)
#else
/* Гостевая сборка: свои заголовки и свой setjmp на asm (см. конец файла). */
#include "stdint.h"
#include "stdio.h"
#include "string.h"
#include "stdlib.h"
#include "syscall.h"
#include "termios.h"                        /* TCGETS/TCSETS — режим REPL    */
typedef struct { uint32_t ebx, esi, edi, ebp, esp, eip; } cc_jmp_buf[1];
int  cc_setjmp(cc_jmp_buf env);
void cc_longjmp(cc_jmp_buf env, int val) __attribute__((noreturn));
/* libc-printf держит незавершённую строку в буфере, а нативки пишут
 * через write(1) напрямую — перед такой записью буфер надо слить, иначе
 * приглашение REPL вылезет ПОСЛЕ ответа программы. */
#define CC_OUT_FLUSH()  flush()
#endif
/* В гостевом stdio.h EOF не определён (там только getchar) — досылаем. */
#ifndef EOF
#define EOF (-1)
#endif

/* --- размеры мира --------------------------------------------------------- */
#define MEM_SIZE    (256 * 1024)  /* вся арена интерпретируемой памяти    */
#define PERM_LIMIT  (64 * 1024)   /* постоянный bump-регион               */
#define HEAP_LO     (64 * 1024)   /* куча malloc/free                     */
#define HEAP_HI     (192 * 1024)
#define FRAME_TOP   MEM_SIZE      /* кадры растут вниз отсюда             */
#define CODE_MAX    (64 * 1024)   /* байткод одной программы              */
#define SRC_MAX     (96 * 1024)   /* буфер исходника (лимит SFS — 268КиБ)*/
#define VM_STACK    4096          /* стек значений VM (слотов int32)      */
#define CALL_MAX    512           /* глубина вызовов интерпретируемого кода*/
#define SYM_MAX     1024          /* символов (глобальные + локальные)    */
#define TYPE_MAX    2048          /* объектов типа                        */
#define FIELD_MAX   2048          /* полей структур/union                 */
#define LINE_MAX    4096          /* записей «адрес кода → строка»        */
#define BRK_MAX     64            /* вложенных циклов/switch             */
#define CASE_MAX    128           /* case-веток в одном switch            */
#define MAX_PARAMS  8             /* параметров функции (как лимит ядра!) */

/* --- диагностика ---------------------------------------------------------- */
static const char *g_file    = "<repl>";   /* имя текущего файла          */
static int         g_line    = 1;          /* строка лексера              */

static void fatal(const char *fmt, ...);
static void rfatal(const char *fmt, ...);  /* runtime-ошибка (в VM)       */

/* --- память --------------------------------------------------------------- */
static unsigned char mem[MEM_SIZE];
static int32_t perm_top;                   /* bump-указатель [0..PERM_LIMIT)*/

static int32_t perm_alloc(int32_t n)
{
    n = (n + 3) & ~3;                      /* выравнивание по 4            */
    if (perm_top + n > PERM_LIMIT)
        rfatal("out of memory (постоянная память %d КиБ исчерпана)",
               PERM_LIMIT / 1024);
    int32_t a = perm_top;
    perm_top += n;
    return a;
}

/* Проверка границ — главный козырь арены: вместо молчаливого «падения»
 * процесса интерпретатор честно сообщает, куда лезут не туда. */
static void chk(int32_t addr, int32_t n, const char *what)
{
    if (addr < 0 || n < 0 || addr + n > MEM_SIZE || addr + n < addr)
        rfatal("segmentation fault: %s по адресу 0x%x (за пределами арены)",
               what, (unsigned)addr);
}

static int32_t ld32(int32_t a) { chk(a, 4, "чтение int");  int32_t v; memcpy(&v, mem + a, 4); return v; }
static int32_t ldb(int32_t a, int uns)  { chk(a, 1, "чтение char");  return uns ? (int32_t)mem[a] : (int32_t)(int8_t)mem[a]; }
static void    st32(int32_t a, int32_t v) { chk(a, 4, "запись int");  memcpy(mem + a, &v, 4); }
static void    stb(int32_t a, int32_t v)  { chk(a, 1, "запись char");  mem[a] = (unsigned char)v; }

/* --- куча malloc/free -----------------------------------------------------
 * Адресно-сортированный список блоков: заголовок {size, next} стоит ПЕРЕД
 * данными, блоки всегда в возрастающем порядке → слияние соседей при free
 * — проход по списку и сравнение адресов. Без «мусорного сборщика», без
 * карт битов: первое схождение (first-fit) и хватит. */
typedef struct Hdr { int32_t size; int32_t next; } Hdr;   /* 8 байт */
static int32_t heap_list;                                  /* 0 = пусто */

static void heap_init(void)
{
    Hdr h = { (HEAP_HI - HEAP_LO) - (int32_t)sizeof(Hdr), 0 };
    heap_list = HEAP_LO;
    memcpy(mem + heap_list, &h, sizeof(h));
}

static int32_t malloc_i(int32_t n)
{
    if (n <= 0) return 0;
    n = (n + 7) & ~7;                       /* выравнивание 8: и данные
                                               в арене, и заголовки       */
    int32_t prev = 0, cur = heap_list;
    while (cur) {
        Hdr h; memcpy(&h, mem + cur, sizeof(h));
        if (h.size >= n) {
            if (h.size >= n + (int32_t)sizeof(Hdr) + 8) {   /* отрезать хвост */
                Hdr tail = { h.size - n - (int32_t)sizeof(Hdr), h.next };
                int32_t tp = cur + n + (int32_t)sizeof(Hdr);
                memcpy(mem + tp, &tail, sizeof(tail));
                h.size = n; h.next = tp;
                memcpy(mem + cur, &h, sizeof(h));
            }
            /* вычленить из списка */
            Hdr hh; memcpy(&hh, mem + cur, sizeof(hh));
            if (prev) { Hdr p; memcpy(&p, mem + prev, sizeof(p)); p.next = hh.next; memcpy(mem + prev, &p, sizeof(p)); }
            else heap_list = hh.next;
            return cur + (int32_t)sizeof(Hdr);
        }
        prev = cur; cur = h.next;
    }
    return 0;                               /* не хватило места           */
}

static void free_i(int32_t addr)
{
    if (!addr) return;
    int32_t blk = addr - (int32_t)sizeof(Hdr);
    if (blk < HEAP_LO || blk >= HEAP_HI)
        rfatal("free(): адрес 0x%x вне кучи", (unsigned)addr);
    Hdr b; memcpy(&b, mem + blk, sizeof(b));
    /* вставить в адресном порядке */
    int32_t prev = 0, cur = heap_list;
    while (cur && cur < blk) { prev = cur; Hdr h; memcpy(&h, mem + cur, sizeof(h)); cur = h.next; }
    b.next = cur;
    memcpy(mem + blk, &b, sizeof(b));
    if (prev) { Hdr p; memcpy(&p, mem + prev, sizeof(p)); p.next = blk; memcpy(mem + prev, &p, sizeof(p)); }
    else heap_list = blk;
    /* слияние с соседом справа */
    Hdr c; memcpy(&c, mem + blk, sizeof(c));
    if (c.next && blk + (int32_t)sizeof(Hdr) + c.size == c.next) {
        Hdr nx; memcpy(&nx, mem + c.next, sizeof(nx));
        c.size += (int32_t)sizeof(Hdr) + nx.size;
        c.next = nx.next;
        memcpy(mem + blk, &c, sizeof(c));
    }
    /* слияние с соседом слева */
    if (prev) {
        Hdr p; memcpy(&p, mem + prev, sizeof(p));
        if (prev + (int32_t)sizeof(Hdr) + p.size == blk) {
            p.size += (int32_t)sizeof(Hdr) + c.size;
            p.next = c.next;
            memcpy(mem + prev, &p, sizeof(p));
        }
    }
}

/* --- лексер --------------------------------------------------------------- */
enum {
    T_EOF, T_ID, T_NUM, T_STR, T_PUNCT, T_KW
};

struct Token {
    int  kind;
    int  ival;                 /* T_NUM / T_KW: значение или индекс KW    */
    int  slen;                 /* T_STR: длина декодированного текста      */
    char text[256];            /* T_ID: имя; T_STR: декодированные байты  */
    int  line;
};

static const char *g_src;      /* весь исходник целиком                  */
static const char *g_sp;       /* курсор лексера                          */
static struct Token g_tok;     /* текущий токен                           */
static struct Token g_ptok;    /* предыдущий (для сообщений об ошибках)   */

static const char *KEYWORDS[] = {
    "void", "char", "int", "unsigned", "signed", "struct", "union", "enum",
    "typedef", "const", "volatile", "static", "extern", "if", "else",
    "while", "for", "do", "switch", "case", "default", "break", "continue",
    "return", "sizeof", "long", "short", "float", "double", "goto", NULL
};
enum {
    KW_VOID, KW_CHAR, KW_INT, KW_UNSIGNED, KW_SIGNED, KW_STRUCT, KW_UNION,
    KW_ENUM, KW_TYPEDEF, KW_CONST, KW_VOLATILE, KW_STATIC, KW_EXTERN,
    KW_IF, KW_ELSE, KW_WHILE, KW_FOR, KW_DO, KW_SWITCH, KW_CASE,
    KW_DEFAULT, KW_BREAK, KW_CONTINUE, KW_RETURN, KW_SIZEOF, KW_LONG,
    KW_SHORT, KW_FLOAT, KW_DOUBLE, KW_GOTO
};

static int is_id_start(int c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_'; }
static int is_id(int c) { return is_id_start(c) || (c >= '0' && c <= '9'); }
static int is_digit(int c) { return c >= '0' && c <= '9'; }

/* Двухсимвольные операторы — сверяем ПЕРЕД односимвольными, иначе "<<"
 * развалится на два '<'. Порядок в таблице важен: более длинные — выше. */
static const char *PUNCT2[] = {
    "<<=", ">>=", "...", "==", "!=", "<=", ">=", "&&", "||", "++", "--",
    "+=", "-=", "*=", "/=", "%=", "&=", "|=", "^=", "<<", ">>", "->", NULL
};
static const char PUNCT1_CHARS[] = "+-*/%=<>!&|^~?:;,.()[]{}#";

static void lex_next(void)
{
    const char *p = g_sp;
    g_ptok = g_tok;

    /* пропуск пробелов, комментариев, переводов строк */
    while (*p) {
        if (*p == '\n') { g_line++; p++; }
        else if (*p == ' ' || *p == '\t' || *p == '\r') p++;
        else if (p[0] == '/' && p[1] == '/') { while (*p && *p != '\n') p++; }
        /* Директивы препроцессора пропускаем целиком (SIMPLIFIED: своя
         * обработка #include/#define не нужна — встроенные функции
         * объявлены в таблице NATIVES, а типы пользователь пишет сам).
         * Важно: строка с \-продолжением не поддержан — см. §15. */
        else if (*p == '#') { while (*p && *p != '\n') p++; }
        else if (p[0] == '/' && p[1] == '*') {
            p += 2;
            while (*p && !(p[0] == '*' && p[1] == '/')) { if (*p == '\n') g_line++; p++; }
            if (*p) p += 2;
        }
        else break;
    }
    g_tok.line = g_line;
    g_tok.text[0] = 0;
    g_tok.slen = 0;

    if (!*p) { g_tok.kind = T_EOF; g_sp = p; return; }

    /* идентификатор или ключевое слово */
    if (is_id_start((unsigned char)*p)) {
        int n = 0;
        while (is_id((unsigned char)*p) && n < 255) g_tok.text[n++] = *p++;
        g_tok.text[n] = 0;
        for (int i = 0; KEYWORDS[i]; i++)
            if (!strcmp(KEYWORDS[i], g_tok.text)) {
                g_tok.kind = T_KW; g_tok.ival = i; g_sp = p; return;
            }
        g_tok.kind = T_ID; g_sp = p; return;
    }

    /* число: 0x.., 0.., 1..9..; суффиксы u/l/L/ul пропускаем */
    if (is_digit((unsigned char)*p)) {
        unsigned long v = 0;
        if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) {
            p += 2;
            while (1) {
                int d;
                int c = (unsigned char)*p;
                if (c >= '0' && c <= '9') d = c - '0';
                else if (c >= 'a' && c <= 'f') d = c - 'a' + 10;
                else if (c >= 'A' && c <= 'F') d = c - 'A' + 10;
                else break;
                v = v * 16 + (unsigned)d; p++;
            }
        } else if (p[0] == '0') {
            p++;
            while (*p >= '0' && *p <= '7') { v = v * 8 + (unsigned)(*p - '0'); p++; }
        } else {
            while (is_digit((unsigned char)*p)) { v = v * 10 + (unsigned)(*p - '0'); p++; }
        }
        while (*p == 'u' || *p == 'U' || *p == 'l' || *p == 'L') p++;
        g_tok.kind = T_NUM;
        g_tok.ival = (int)v;
        g_sp = p; return;
    }

    /* строковый литерал: декодируем escape'ы сразу (\\n \\t \\0 \\x41 \\101
     * \\\\ \\" — как в C), сохраняя НУЛЬ в конце: strlen подсказывает длину,
     * а внутренние \0 не теряются — slen помнит настоящую длину. */
    if (*p == '"') {
        p++;
        int n = 0;
        while (*p && *p != '"') {
            int c = (unsigned char)*p++;
            if (c == '\\') {
                int e = (unsigned char)*p++;
                switch (e) {
                case 'n': c = '\n'; break;
                case 't': c = '\t'; break;
                case 'r': c = '\r'; break;
                case '0': c = '\0'; break;
                case 'a': c = '\a'; break;
                case 'b': c = '\b'; break;
                case 'f': c = '\f'; break;
                case 'v': c = '\v'; break;
                case '\\': c = '\\'; break;
                case '"': c = '"'; break;
                case 'x': {
                    int v = 0, k = 0;
                    while (k++ < 2) {
                        int d, cc = (unsigned char)*p;
                        if (cc >= '0' && cc <= '9') d = cc - '0';
                        else if (cc >= 'a' && cc <= 'f') d = cc - 'a' + 10;
                        else if (cc >= 'A' && cc <= 'F') d = cc - 'A' + 10;
                        else break;
                        v = v * 16 + d; p++;
                    }
                    c = v; break;
                }
                default:
                    if (e >= '0' && e <= '7') {      /* \NNN, до трёх цифр */
                        int v = e - '0', k = 1;
                        while (k++ < 3 && *p >= '0' && *p <= '7')
                            v = v * 8 + (*p++ - '0');
                        c = v;
                    } else c = e;                    /* \x — литерал x     */
                }
            }
            if (n < 255) g_tok.text[n++] = (char)c;
        }
        if (*p == '"') p++;
        else { g_sp = p; fatal("незакрытая строка"); return; }
        g_tok.text[n] = 0;
        g_tok.kind = T_STR; g_tok.slen = n;
        g_sp = p; return;
    }

    /* char-литерал: 'a' '\\n' '\\x41' '\\0' */
    if (*p == '\'') {
        p++;
        int c = (unsigned char)*p++;
        if (c == '\\') {
            int e = (unsigned char)*p++;
            switch (e) {
            case 'n': c = '\n'; break;  case 't': c = '\t'; break;
            case 'r': c = '\r'; break;  case '0': c = '\0'; break;
            case 'a': c = '\a'; break;  case 'b': c = '\b'; break;
            case 'f': c = '\f'; break;  case 'v': c = '\v'; break;
            case '\\': c = '\\'; break; case '\'': c = '\''; break;
            case 'x': {
                int v = 0, k = 0;
                while (k++ < 2) {
                    int d, cc = (unsigned char)*p;
                    if (cc >= '0' && cc <= '9') d = cc - '0';
                    else if (cc >= 'a' && cc <= 'f') d = cc - 'a' + 10;
                    else if (cc >= 'A' && cc <= 'F') d = cc - 'A' + 10;
                    else break;
                    v = v * 16 + d; p++;
                }
                c = v; break;
            }
            default:
                if (e >= '0' && e <= '7') {
                    int v = e - '0', k = 1;
                    while (k++ < 3 && *p >= '0' && *p <= '7')
                        v = v * 8 + (*p++ - '0');
                    c = v;
                } else c = e;
            }
        }
        if (*p == '\'') p++;
        else { g_sp = p; fatal("незакрытый char-литерал"); return; }
        g_tok.kind = T_NUM; g_tok.ival = c;
        g_sp = p; return;
    }

    /* операторы */
    for (int i = 0; PUNCT2[i]; i++) {
        int n = (int)strlen(PUNCT2[i]);
        if (!strncmp(p, PUNCT2[i], (size_t)n)) {
            memcpy(g_tok.text, p, (size_t)n); g_tok.text[n] = 0;
            g_tok.kind = T_PUNCT; g_sp = p + n; return;
        }
    }
    if (strchr(PUNCT1_CHARS, *p)) {
        g_tok.text[0] = *p; g_tok.text[1] = 0;
        g_tok.kind = T_PUNCT; g_sp = p + 1; return;
    }

    g_tok.kind = T_PUNCT; g_tok.text[0] = *p; g_tok.text[1] = 0;
    g_sp = p + 1;
    fatal("недопустимый символ '%c'", g_tok.text[0]);
}

/* --- откат лексера (для разбора switch в два прохода) --------------------- */
struct LexState { const char *sp; struct Token tok; int line; };
static struct LexState lex_save(void)   { struct LexState s = { g_sp, g_tok, g_line }; return s; }
static void lex_load(struct LexState s) { g_sp = s.sp; g_tok = s.tok; g_line = s.line; }

/* --- типы -----------------------------------------------------------------
 * Тип — НЕ строка, а объект: kind + производные (указатель/массив/функция
 * держат базовый тип). Структуры — список полей со смещениями (как в
 * настоящем i386 ABI: char → 1, int/указатель → 4, выравнивание поля по
 * размеру, размер структуры кратен максимальному выравниванию). */
enum {
    TY_VOID, TY_CHAR, TY_INT, TY_STRUCT, TY_UNION, TY_PTR, TY_ARRAY, TY_FUNC
};

struct Type;
struct Field {
    const char  *name;
    struct Type *ty;
    int          off;
};

struct Type {
    int           kind;
    int           size;        /* sizeof                                */
    int           uns;         /* unsigned (для char/int)               */
    const char   *tag;         /* имя struct/union/enum                 */
    struct Type  *base;        /* PTR/ARRAY: элемент; FUNC: возврат      */
    int           nelems;      /* ARRAY: число элементов                */
    int           nparams;     /* FUNC: число параметров                */
    int           proto;       /* FUNC: 1 = прототип есть (проверяем    *
                                *   число аргументов), 0 = старый стиль */
    struct Type  *params[MAX_PARAMS];
    const char   *pnames[MAX_PARAMS];   /* имена параметров (для пролога)*/
    struct Field *fields;      /* STRUCT/UNION                          */
    int           nfields;
};

static struct Type *ty_void, *ty_char, *ty_int, *ty_uchar, *ty_uint;

/* Пул типов на уровне файла: снимок для отката REPL обязан видеть курсор,
 * а вложенными static внутри type_new он бы не «дотянулся». */
static struct Type g_typepool[TYPE_MAX];
static int         g_ntypes;

static struct Type *type_new(int kind, int size);

/* Примитивные типы заводим один раз при старте — это «база» для всех
 * деклараций (указатели, массивы, функции достраиваются поверх). */
static void types_init(void)
{
    if (g_ntypes) return;
    ty_void = type_new(TY_VOID, 0);
    ty_char = type_new(TY_CHAR, 1);
    ty_uchar = type_new(TY_CHAR, 1); ty_uchar->uns = 1;
    ty_int = type_new(TY_INT, 4);
    ty_uint = type_new(TY_INT, 4);   ty_uint->uns = 1;
}

static struct Type *type_new(int kind, int size)
{
    if (g_ntypes >= TYPE_MAX) rfatal("переполнение пула типов (%d)", TYPE_MAX);
    struct Type *t = &g_typepool[g_ntypes++];
    memset(t, 0, sizeof(*t));
    t->kind = kind; t->size = size;
    return t;
}

static struct Type *mk_ptr(struct Type *base)
{
    struct Type *t = type_new(TY_PTR, 4);
    t->base = base;
    return t;
}

static struct Type *mk_array(struct Type *base, int n)
{
    struct Type *t = type_new(TY_ARRAY, base->size * n);
    t->base = base; t->nelems = n;
    return t;
}

static struct Type *mk_func(struct Type *ret)
{
    struct Type *t = type_new(TY_FUNC, 0);
    t->base = ret;
    return t;
}

/* Целое/указательное ли значение (то, что влезает в слот VM-стека) */
static int is_scalar(struct Type *t)
{
    return t->kind == TY_CHAR || t->kind == TY_INT || t->kind == TY_PTR;
}

/* --- символы -------------------------------------------------------------- */
enum { SYM_VAR, SYM_FUNC, SYM_CONST, SYM_TYPEDEF, SYM_ENUMCONST, SYM_TAG };

struct Sym {
    const char   *name;
    int           kind;
    struct Type  *ty;
    int32_t       addr;        /* VAR: смещение в арене                  */
    int           code;        /* FUNC: адрес первого опкода             */
    int           defined;     /* FUNC: тело разобрано                   */
    int           cval;        /* CONST/ENUMCONST: значение              */
    int           scope;       /* уровень вложенности (0 — глобальный)   */
};

static struct Sym  g_syms[SYM_MAX];
static int         g_nsyms;
static int         g_scope;

static struct Sym *sym_find(const char *name)
{
    for (int i = g_nsyms - 1; i >= 0; i--)          /* от конца: локальные
                                                       перекрывают глобальные */
        if (!strcmp(g_syms[i].name, name))
            return &g_syms[i];
    return NULL;
}

static struct Sym *sym_add(const char *name, int kind, struct Type *ty)
{
    if (g_nsyms >= SYM_MAX) rfatal("переполнение таблицы символов (%d)", SYM_MAX);
    struct Sym *s = &g_syms[g_nsyms++];
    s->name = name; s->kind = kind; s->ty = ty;
    s->addr = 0; s->code = 0; s->defined = 0; s->cval = 0;
    s->scope = g_scope;
    return s;
}

static void scope_pop(void)
{
    /* локальные символы просто забываем; память в арене откатится сама */
    while (g_nsyms > 0 && g_syms[g_nsyms - 1].scope > g_scope)
        g_nsyms--;
}

/* --- байткод ---------------------------------------------------------------
 * Стековая машина со слотами int32. Указатель = смещение в mem[]. Несколько
 * «режимов доступа» вместо отдельных опкодов на каждый размер: LD/ST читают
 * 4 байта, LDB/STB — один (char), блочное COPY — для struct-присваивания. */
enum {
    OP_HALT, OP_PUSH, OP_POP, OP_DUP,
    OP_ADD, OP_SUB, OP_MUL, OP_DIV, OP_MOD, OP_NEG,
    OP_AND, OP_OR, OP_XOR, OP_NOT, OP_SHL, OP_SHR,
    OP_EQ, OP_NE, OP_LT, OP_LE, OP_GT, OP_GE,
    OP_LNOT, OP_LOGAND, OP_LOGOR,
    OP_JMP, OP_JZ, OP_JNZ,
    OP_LD, OP_LDB, OP_LDBU, OP_ST, OP_STB, OP_COPY,
    OP_STL,        /* pop → store в локальную ячейку fp+n                  */
    OP_COPYL,      /* pop addr → скопировать n байт в fp+n (struct-параметр)*/
    OP_LOCAL,        /* PUSH fp + n                                        */
    OP_ENTER,        /* fp = frame_top; frame_top -= n                     */
    OP_RET,          /* RET из интерпретируемой функции                    */
    OP_CALL,         /* CALL addr (интерпретируемая функция)               */
    OP_CALLI,        /* CALL间接: pop адрес-цель (указатель на функцию)    */
    OP_CALLN,        /* CALL native n (встроенная)                         */
    OP_ADDR_OF,      /* PUSH адрес переменной по смещению (глобал)         */
    OP_PRINT,        /* отладочный: печать значения (REPL-результат)      */
};

static unsigned char g_code[CODE_MAX];
static int           g_clen;

static void emit(int b)
{
    if (g_clen >= CODE_MAX) rfatal("переполнение байткода (%d КиБ)", CODE_MAX / 1024);
    g_code[g_clen++] = (unsigned char)b;
}

static void emit32(int32_t v)
{
    emit(v & 0xFF); emit((v >> 8) & 0xFF);
    emit((v >> 16) & 0xFF); emit((v >> 24) & 0xFF);
}

static int emit_op(int op)             { emit(op); return g_clen; }
static void emit_op32(int op, int32_t v) { emit(op); emit32(v); }

/* Позиции «дырок» для условных переходов: JMP/JZ/JNZ с временным адресом
 * 0, который патчится, когда цель известна. Простой список, а не
 * полноценный линкер — но именно так делают маленькие компиляторы. */
static int g_fixups[1024][2];          /* [позиция операнда][адрес цели]  */
static int g_nfix;

static int emit_jmp(int op)
{
    emit(op);
    int at = g_clen;
    emit32(0);
    return at;
}

static void fixup(int at, int target)
{
    if (g_nfix >= 1024) rfatal("переполнение таблицы переходов");
    g_fixups[g_nfix][0] = at;
    g_fixups[g_nfix][1] = target;
    g_nfix++;
}

static void fixups_apply(void)
{
    for (int i = 0; i < g_nfix; i++) {
        int at = g_fixups[i][0], t = g_fixups[i][1];
        g_code[at]     = t & 0xFF;
        g_code[at + 1] = (t >> 8) & 0xFF;
        g_code[at + 2] = (t >> 16) & 0xFF;
        g_code[at + 3] = (t >> 24) & 0xFF;
    }
    g_nfix = 0;
}

/* Таблица «адрес кода → номер строки»: runtime-ошибки указывают строку. */
static struct { int addr; int line; } g_lines[LINE_MAX];
static int g_nlines;

static void note_line(void)
{
    if (g_nlines > 0 && g_lines[g_nlines - 1].addr == g_clen)
        { g_lines[g_nlines - 1].line = g_tok.line; return; }
    if (g_nlines >= LINE_MAX) return;               /* молча: это не грех  */
    g_lines[g_nlines].addr = g_clen;
    g_lines[g_nlines].line = g_tok.line;
    g_nlines++;
}

static int line_of(int addr)
{
    int ln = 0;
    for (int i = 0; i < g_nlines; i++)
        if (g_lines[i].addr <= addr) ln = g_lines[i].line;
        else break;
    return ln;
}

/* --- встроенные функции ---------------------------------------------------
 * Нативки получают АРГУМЕНТЫ как массив значений (строки — смещения в
 * арене). Таблица — единственная точка правды о том, что умеет cc. */
struct Native;
typedef int (*native_fn)(struct Native *self, int32_t *args, int nargs);
struct Native {
    const char *name;
    native_fn   fn;
    int         minargs, maxargs;   /* -1 = сколько угодно                 */
    int         id;
};

/* --- мини-форматтер --------------------------------------------------------
 * В libc нет vsnprintf, а printf нативки должен форматировать аргументы,
 * вынутые из VM-стека, — значит, пишем свой. Поддерживаем ровно то, что
 * встречается в учебных программах: %d %i %u %x %X %p %c %s %% с флагами
 * '-', '0', шириной и точностью (%.3s, %5d, %-8s, %04x). Формат пишется
 * в буфер, дальше — либо write(1), либо в арену (sprintf). */
static char g_fmtbuf[512];

struct FmtOut { char *buf; int cap; int n; int fd; };

static void fmt_ch(struct FmtOut *o, int c)
{
    if (o->buf) { if (o->n < o->cap - 1) o->buf[o->n] = (char)c; }
    else write(o->fd, (const char[]){(char)c}, 1);
    o->n++;
}

static void fmt_str(struct FmtOut *o, const char *s, int len, int left, int width, int prec)
{
    if (prec >= 0 && len > prec) len = prec;
    int pad = width > len ? width - len : 0;
    if (!left) for (int i = 0; i < pad; i++) fmt_ch(o, ' ');
    for (int i = 0; i < len; i++) fmt_ch(o, (unsigned char)s[i]);
    if (left) for (int i = 0; i < pad; i++) fmt_ch(o, ' ');
}

static void fmt_num(struct FmtOut *o, unsigned v, int base, int sign,
                    int neg, int left, int zero, int width, int upper)
{
    char tmp[16];
    const char *dig = upper ? "0123456789ABCDEF" : "0123456789abcdef";
    int n = 0;
    do { tmp[n++] = dig[v % (unsigned)base]; v /= (unsigned)base; } while (v);
    if (neg) tmp[n++] = '-';
    (void)sign;
    int pad = width > n ? width - n : 0;
    if (!left && !zero) for (int i = 0; i < pad; i++) fmt_ch(o, ' ');
    if (!left && zero)  for (int i = 0; i < pad; i++) fmt_ch(o, '0');
    while (n) fmt_ch(o, tmp[--n]);
    if (left) for (int i = 0; i < pad; i++) fmt_ch(o, ' ');
}

/* args — значения VM; *ai — индекс следующего аргумента (у printf он
 * растёт). Возвращает длину. dst != NULL → в буфер, иначе на fd. */
static int fmt_run(struct FmtOut *o, const char *fmt, int32_t *args, int nargs, int *ai)
{
    for (const char *p = fmt; *p; p++) {
        if (*p != '%') { fmt_ch(o, (unsigned char)*p); continue; }
        p++;
        if (!*p) break;
        if (*p == '%') { fmt_ch(o, '%'); continue; }
        int left = 0, zero = 0, width = 0, prec = -1;
        while (*p == '-' || *p == '0') { if (*p == '-') left = 1; else zero = 1; p++; }
        while (*p >= '0' && *p <= '9') { width = width * 10 + (*p - '0'); p++; }
        if (*p == '.') { p++; prec = 0; while (*p >= '0' && *p <= '9') { prec = prec * 10 + (*p - '0'); p++; } }
        while (*p == 'l' || *p == 'h') p++;      /* long/short = инт        */
        int32_t a = (*ai < nargs) ? args[(*ai)++] : 0;
        switch (*p) {
        case 'd': case 'i':
            fmt_num(o, (unsigned)(a < 0 ? -(unsigned)a : (unsigned)a), 10, 1, a < 0, left, zero, width, 0);
            break;
        case 'u':
            fmt_num(o, (unsigned)a, 10, 0, 0, left, zero, width, 0);
            break;
        case 'x': case 'X':
            fmt_num(o, (unsigned)a, 16, 0, 0, left, zero, width, *p == 'X');
            break;
        case 'p':
            fmt_str(o, "0x", 2, 0, 0, -1);
            fmt_num(o, (unsigned)a, 16, 0, 0, 0, 1, 8, 0);
            break;
        case 'c': {
            char c = (char)a;
            fmt_str(o, &c, 1, left, width, -1);
            break;
        }
        case 's': {
            const char *s = a ? (const char *)mem + a : "(null)";
            int len = 0;
            while (s[len] && len < 256) len++;
            fmt_str(o, s, len, left, width, prec);
            break;
        }
        case 0: return o->n;
        default:
            fmt_ch(o, '%'); fmt_ch(o, (unsigned char)*p);
        }
    }
    return o->n;
}

/* --- терминал REPL (гостевая сборка) ---------------------------------------
 * Шелл держит терминал в raw-режиме (эхо и монтаж строки — его собственные),
 * а REPL — обычная построчная консоль. На время сеанса включаем ICANON|ECHO,
 * а прежнее состояние возвращаем при ЛЮБОМ выходе (в том числе из exit()
 * внутри REPL) — иначе шелл после cc остался бы в чужом режиме и «слеп» бы. */
#ifndef CC_HOST
static int            g_tty_saved;
static struct termios g_tty_old;
static void repl_tty_restore(void)
{
    if (g_tty_saved) { ioctl(0, TCSETS, &g_tty_old); g_tty_saved = 0; }
}
#else
static void repl_tty_restore(void) { }
#endif
static int g_repl;                          /* 1 = сеанс REPL (а не файла)   */

/* --- нативки --------------------------------------------------------------- */

static int nat_printf(struct Native *s, int32_t *args, int nargs)
{
    (void)s;
    if (nargs < 1) return 0;
    const char *fmt = (const char *)mem + args[0];
    struct FmtOut o = { g_fmtbuf, (int)sizeof(g_fmtbuf), 0, 1 };
    int ai = 0;                              /* args уже сдвинут на формат */
    fmt_run(&o, fmt, args + 1, nargs - 1, &ai);
    g_fmtbuf[o.n < (int)sizeof(g_fmtbuf) ? o.n : (int)sizeof(g_fmtbuf) - 1] = 0;
    write(1, g_fmtbuf, (size_t)o.n);
    return o.n;
}

static int nat_sprintf(struct Native *s, int32_t *args, int nargs)
{
    (void)s;
    if (nargs < 2) return 0;
    int32_t dst = args[0];
    const char *fmt = (const char *)mem + args[1];
    chk(dst, 1, "sprintf: буфер");
    int cap = MEM_SIZE - dst;
    struct FmtOut o = { (char *)mem + dst, cap, 0, -1 };
    int ai = 0;                              /* args уже сдвинут на dst+fmt */
    fmt_run(&o, fmt, args + 2, nargs - 2, &ai);
    if (o.n < cap) mem[dst + o.n] = 0; else mem[dst + cap - 1] = 0;
    return o.n;
}

static int nat_puts(struct Native *s, int32_t *args, int nargs)
{
    (void)s;
    if (nargs < 1) return 0;
    const char *p = (const char *)mem + args[0];
    int n = 0;
    while (p[n] && n < 4096) n++;
    write(1, p, (size_t)n);
    write(1, "\n", 1);
    return n + 1;
}

static int nat_putchar(struct Native *s, int32_t *args, int nargs)
{
    (void)s;
    char c = nargs >= 1 ? (char)args[0] : 0;
    write(1, &c, 1);
    return (unsigned char)c;
}

static int nat_getchar(struct Native *s, int32_t *args, int nargs)
{
    (void)s; (void)args; (void)nargs;
    /* Читаем БУФЕРОМ, как libc-getchar: на построчном терминале (ICANON,
     * режим REPL) read(0, &c, 1) вернул бы 0 — строка в буфер длины 1 не
     * влезает, и «EOF» был бы ложным. Компенсируем съеденный дисциплиной
     * строки '\n' — та же договорённость, что в libc. */
    static char buf[128];
    static int  pos = 0, fill = 0;
    if (pos >= fill) {
        int n = read(0, buf, sizeof(buf) - 1);
        if (n <= 0) return -1;
        buf[n] = '\n';
        fill = n + 1;
        pos = 0;
    }
    return (unsigned char)buf[pos++];
}

static int nat_exit(struct Native *s, int32_t *args, int nargs)
{
    (void)s;
    repl_tty_restore();              /* exit() из REPL — терминал вернуть! */
    exit(nargs >= 1 ? args[0] : 0);
}

static int nat_malloc(struct Native *s, int32_t *args, int nargs)
{
    (void)s;
    return nargs >= 1 ? malloc_i(args[0]) : 0;
}

static int nat_calloc(struct Native *s, int32_t *args, int nargs)
{
    (void)s;
    if (nargs < 2) return 0;
    int32_t n = args[0] * args[1];
    int32_t p = malloc_i(n);
    if (p) memset(mem + p, 0, (size_t)n);
    return p;
}

static int nat_free(struct Native *s, int32_t *args, int nargs)
{
    (void)s;
    if (nargs >= 1) free_i(args[0]);
    return 0;
}

/* Строковые нативки работают с аренными смещениями — для них «указатель»
 * это ровно тот int32, что лежит в VM-стеке. */

static int nat_strlen(struct Native *s, int32_t *args, int nargs)
{
    (void)s;
    if (nargs < 1) return 0;
    int32_t a = args[0];
    chk(a, 1, "strlen");
    int n = 0;
    while (mem[a + n] && a + n < MEM_SIZE) n++;
    return n;
}

static int nat_strcmp(struct Native *s, int32_t *args, int nargs)
{
    (void)s;
    if (nargs < 2) return 0;
    const char *p = (const char *)mem + args[0], *q = (const char *)mem + args[1];
    chk(args[0], 1, "strcmp"); chk(args[1], 1, "strcmp");
    while (*p && *p == *q) { p++; q++; }
    return (unsigned char)*p - (unsigned char)*q;
}

static int nat_strncmp(struct Native *s, int32_t *args, int nargs)
{
    (void)s;
    if (nargs < 3) return 0;
    const char *p = (const char *)mem + args[0], *q = (const char *)mem + args[1];
    chk(args[0], 1, "strncmp"); chk(args[1], 1, "strncmp");
    for (int32_t i = 0; i < args[2] && i < 4096; i++) {
        int d = (unsigned char)p[i] - (unsigned char)q[i];
        if (d || !p[i]) return d;
    }
    return 0;
}

static int nat_strcpy(struct Native *s, int32_t *args, int nargs)
{
    (void)s;
    if (nargs < 2) return 0;
    int32_t d = args[0], p = args[1];
    chk(d, 1, "strcpy: dst"); chk(p, 1, "strcpy: src");
    int i = 0;
    do { mem[d + i] = mem[p + i]; } while (mem[p + i++] && d + i < MEM_SIZE);
    return d;
}

static int nat_strcat(struct Native *s, int32_t *args, int nargs)
{
    (void)s;
    if (nargs < 2) return 0;
    int32_t d = args[0], p = args[1];
    chk(d, 1, "strcat: dst"); chk(p, 1, "strcat: src");
    int i = 0;
    while (mem[d + i] && d + i < MEM_SIZE) i++;
    int j = 0;
    do { mem[d + i + j] = mem[p + j]; } while (mem[p + j++] && d + i + j < MEM_SIZE);
    return d;
}

static int nat_strchr(struct Native *s, int32_t *args, int nargs)
{
    (void)s;
    if (nargs < 2) return 0;
    int32_t a = args[0];
    chk(a, 1, "strchr");
    for (int i = 0; a + i < MEM_SIZE; i++) {
        if (mem[a + i] == (unsigned char)args[1]) return a + i;
        if (!mem[a + i]) break;
    }
    return 0;
}

static int nat_strstr(struct Native *s, int32_t *args, int nargs)
{
    (void)s;
    if (nargs < 2) return 0;
    int32_t h = args[0], n = args[1];
    chk(h, 1, "strstr: haystack"); chk(n, 1, "strstr: needle");
    int nl = 0;
    while (mem[n + nl] && n + nl < MEM_SIZE) nl++;
    for (int i = 0; h + i < MEM_SIZE; i++) {
        if (!mem[h + i]) break;
        int k = 0;
        while (k < nl && mem[h + i + k] == mem[n + k]) k++;
        if (k == nl) return h + i;
    }
    return 0;
}

static int nat_memcpy(struct Native *s, int32_t *args, int nargs)
{
    (void)s;
    if (nargs < 3) return 0;
    chk(args[0], args[2], "memcpy: dst"); chk(args[1], args[2], "memcpy: src");
    memmove(mem + args[0], mem + args[1], (size_t)args[2]);
    return args[0];
}

static int nat_memset(struct Native *s, int32_t *args, int nargs)
{
    (void)s;
    if (nargs < 3) return 0;
    chk(args[0], args[2], "memset");
    memset(mem + args[0], args[1], (size_t)args[2]);
    return args[0];
}

static int nat_memcmp(struct Native *s, int32_t *args, int nargs)
{
    (void)s;
    if (nargs < 3) return 0;
    chk(args[0], args[2], "memcmp: a"); chk(args[1], args[2], "memcmp: b");
    return memcmp(mem + args[0], mem + args[1], (size_t)args[2]);
}

static int nat_atoi(struct Native *s, int32_t *args, int nargs)
{
    (void)s;
    if (nargs < 1) return 0;
    const char *p = (const char *)mem + args[0];
    chk(args[0], 1, "atoi");
    int v = 0, neg = 0;
    while (*p == ' ' || *p == '\t') p++;
    if (*p == '-') { neg = 1; p++; } else if (*p == '+') p++;
    while (*p >= '0' && *p <= '9') { v = v * 10 + (*p - '0'); p++; }
    return neg ? -v : v;
}

/* Один сид на rand/srand: классический LCG (как в glibcовом rand до
 * 1024-го вызова — учебный, детерминированный). */
static unsigned g_randseed = 12345;

static int nat_rand(struct Native *s, int32_t *args, int nargs)
{
    (void)s; (void)args; (void)nargs;
    g_randseed = g_randseed * 1103515245u + 12345u;
    return (int32_t)((g_randseed >> 16) & 0x7FFF);
}

static int nat_srand(struct Native *s, int32_t *args, int nargs)
{
    (void)s;
    if (nargs >= 1) g_randseed = (unsigned)args[0];
    return 0;
}

static struct Native NATIVES[] = {
    { "printf",  nat_printf,   1, -1, 0 },
    { "sprintf", nat_sprintf,  2, -1, 0 },
    { "puts",    nat_puts,     1,  1, 0 },
    { "putchar", nat_putchar,  1,  1, 0 },
    { "getchar", nat_getchar,  0,  0, 0 },
    { "exit",    nat_exit,     0,  1, 0 },
    { "malloc",  nat_malloc,   1,  1, 0 },
    { "calloc",  nat_calloc,   2,  2, 0 },
    { "free",    nat_free,     1,  1, 0 },
    { "strlen",  nat_strlen,   1,  1, 0 },
    { "strcmp",  nat_strcmp,   2,  2, 0 },
    { "strncmp", nat_strncmp,  3,  3, 0 },
    { "strcpy",  nat_strcpy,   2,  2, 0 },
    { "strcat",  nat_strcat,   2,  2, 0 },
    { "strchr",  nat_strchr,   2,  2, 0 },
    { "strstr",  nat_strstr,   2,  2, 0 },
    { "memcpy",  nat_memcpy,   3,  3, 0 },
    { "memset",  nat_memset,   3,  3, 0 },
    { "memcmp",  nat_memcmp,   3,  3, 0 },
    { "atoi",    nat_atoi,     1,  1, 0 },
    { "rand",    nat_rand,     0,  0, 0 },
    { "srand",   nat_srand,    1,  1, 0 },
    { NULL, NULL, 0, 0, 0 }
};

static struct Native *native_find(const char *name)
{
    for (int i = 0; NATIVES[i].name; i++)
        if (!strcmp(NATIVES[i].name, name)) return &NATIVES[i];
    return NULL;
}

/* --- ошибки ----------------------------------------------------------------
 * fatal — ошибка РАЗБОРА (глобальные компилятора/REPL), rfatal — ошибка
 * ИСПОЛНЕНЯ (уже внутри VM). Обе идут через longjmp: в REPL опечатка не
 * должна убивать сессию, а в файловом режиме обработчик печатает и
 * выходит с кодом 2. Сообщение печатается сразу (stderr), дальше — откат. */
#ifdef CC_HOST
#include <stdarg.h>
#else
#include "stdarg.h"
#endif
static cc_jmp_buf g_parse_jmp;   /* откат ошибки РАЗБОРА (REPL продолжает) */
static cc_jmp_buf g_vm_jmp;      /* откат ошибки ИСПОЛНЕЯ (VM возвращает -1)*/
static int g_in_vm;              /* 1 = сейчас крутится VM                  */

/* Свой мини-форматтер для диагностики: в libc НЕТ vsnprintf, а вызывать
 * libc-printf из fatal нельзя (в гостевой сборке он буферизуется — сообщение
 * об ошибке могло бы вылезти после чужого вывода). Понимаем ровно то, что
 * мы сами и подставляем: %s %d %i %u %x %c %% с '-' и цифрой-шириной. */
static void vput(char *buf, int cap, int *np, const char *s)
{
    int n = *np;
    for (; *s && n < cap - 1; s++) buf[n++] = *s;
    *np = n;
}

static void verr(const char *fmt, va_list ap, char *buf, int cap, int *np)
{
    for (const char *p = fmt; *p && *np < cap - 1; p++) {
        if (*p != '%') { buf[(*np)++] = *p; continue; }
        p++;
        if (!*p) break;
        if (*p == '%') { buf[(*np)++] = '%'; continue; }
        int left = 0, width = 0;
        while (*p == '-') { left = 1; p++; }
        while (*p >= '0' && *p <= '9') { width = width * 10 + (*p - '0'); p++; }
        while (*p == 'l' || *p == 'h') p++;
        char tmp[16]; int tn = 0;
        switch (*p) {
        case 's': {
            const char *s = va_arg(ap, const char *);
            if (!s) s = "(null)";
            vput(buf, cap, np, s);
            continue;
        }
        case 'c': tmp[tn++] = (char)va_arg(ap, int); break;
        case 'd': case 'i': {
            int v = va_arg(ap, int);
            unsigned u = v < 0 ? (unsigned)-(v + 1) + 1u : (unsigned)v;
            if (v < 0) tmp[tn++] = '-';
            do { tmp[tn++] = (char)('0' + u % 10); u /= 10; } while (u);
            break;
        }
        case 'u': {
            unsigned u = (unsigned)va_arg(ap, int);
            do { tmp[tn++] = (char)('0' + u % 10); u /= 10; } while (u);
            break;
        }
        case 'x': case 'X': {
            unsigned u = (unsigned)va_arg(ap, int);
            const char *dg = *p == 'X' ? "0123456789ABCDEF" : "0123456789abcdef";
            do { tmp[tn++] = dg[u % 16]; u /= 16; } while (u);
            break;
        }
        default:
            buf[(*np)++] = '%';
            if (*np < cap - 1) buf[(*np)++] = *p;
            continue;
        }
        /* число/символ: выравнивание по ширине, как в printf */
        int pad = width > tn ? width - tn : 0;
        if (!left) while (pad-- > 0 && *np < cap - 1) buf[(*np)++] = ' ';
        while (tn && *np < cap - 1) buf[(*np)++] = tmp[--tn];
        if (left) while (pad-- > 0 && *np < cap - 1) buf[(*np)++] = ' ';
    }
}

static void err_msg(const char *kind, int line, const char *fmt, va_list ap)
{
    char buf[300];
    int n = 0;
    vput(buf, sizeof(buf), &n, "cc: ");
    vput(buf, sizeof(buf), &n, g_file);
    buf[n++] = ':';
    char ln[12]; int li = 0; int v = line;
    if (v <= 0) ln[li++] = '0';
    else { char t[12]; int ti = 0; while (v) { t[ti++] = (char)('0' + v % 10); v /= 10; } while (ti) ln[li++] = t[--ti]; }
    for (int i = 0; i < li; i++) buf[n++] = ln[i];
    buf[n++] = ':'; buf[n++] = ' ';
    vput(buf, sizeof(buf), &n, kind);
    verr(fmt, ap, buf, sizeof(buf), &n);
    if (n > (int)sizeof(buf) - 2) n = (int)sizeof(buf) - 2;
    buf[n++] = '\n';
    write(2, buf, (size_t)n);
}

static void fatal(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    err_msg("", g_line, fmt, ap);
    va_end(ap);
    if (g_in_vm) cc_longjmp(g_vm_jmp, 3);
    cc_longjmp(g_parse_jmp, 2);
}

static void rfatal(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    err_msg("runtime error: ", line_of(g_clen > 0 ? g_clen - 1 : 0), fmt, ap);
    va_end(ap);
    if (g_in_vm) cc_longjmp(g_vm_jmp, 3);
    cc_longjmp(g_parse_jmp, 2);
}

/* --- вперёд --- */
static struct Type *parse_assign(void);
static struct Type *parse_stmt(void);
static struct Type *parse_typename(void);

/* --- интернирование имён ---------------------------------------------------
 * Имена живут в собственном пуле и не двигаются: в Sym/Field/таблице
 * переходов на них лежат УКАЗАТЕЛИ, а буфер токена перезаписывается
 * следующим же токеном. Дубликаты схлопываются — так «одно имя — один
 * указатель» держится и при повторном intern. */
#define NAME_POOL  (48 * 1024)
static char  g_namepool[NAME_POOL];
static int   g_nameused;

static const char *intern(const char *s)
{
    int len = (int)strlen(s) + 1;
    for (int i = 0; i < g_nameused; ) {
        if (!strcmp(g_namepool + i, s)) return g_namepool + i;
        i += (int)strlen(g_namepool + i) + 1;
    }
    if (g_nameused + len > NAME_POOL)
        rfatal("пул имён исчерпан (%d КиБ) — слишком большая программа",
               NAME_POOL / 1024);
    const char *r = g_namepool + g_nameused;
    memcpy(g_namepool + g_nameused, s, (size_t)len);
    g_nameused += len;
    return r;
}

/* --- вспомогательные: работа с токенами ----------------------------------- */
static int  is_punct(const char *s) { return g_tok.kind == T_PUNCT && !strcmp(g_tok.text, s); }
static int  is_kw(int kw)           { return g_tok.kind == T_KW && g_tok.ival == kw; }
static void advance(void)           { lex_next(); }
static void expect(const char *s)
{
    if (!is_punct(s)) fatal("ожидалось '%s', а встретилось '%s'", s,
                            g_tok.kind == T_EOF ? "конец файла" : g_tok.text);
    advance();
}
static const char *take_ident(void)
{
    if (g_tok.kind != T_ID) fatal("ожидалось имя, а встретилось '%s'",
                                  g_tok.kind == T_EOF ? "конец файла" : g_tok.text);
    const char *r = intern(g_tok.text);   /* копия в пуле: буфер токена живёт
                                             ровно до следующего advance() */
    advance();
    return r;
}

/* --- константные выражения ------------------------------------------------
 * Нужны для: меток case, размеров массивов, (будем считать и enum-значения).
 * Отдельный мини-парсер поверх токенов — чтобы НЕ генерировать байткод
 * (sizeof и case не должны иметь побочных эффектов). */
static struct Type *ce_cond(void);

/* Значение константного выражения возвращается через глобальное g_ce —
 * компактно: ce_* пишут результат туда. */
static int g_ce;                        /* последнее вычисленное значение  */
static struct Type *ce_unary(void);

/* «Начинается ли тип?» — общая подсказка для sizeof/cast: '(' + тип
 * означает sizeof(int)/приведение, '(' + выражение — обычные скобки. */
static int tok_starts_type(void)
{
    if (g_tok.kind == T_KW)
        switch (g_tok.ival) {
        case KW_VOID: case KW_CHAR: case KW_INT: case KW_UNSIGNED:
        case KW_SIGNED: case KW_LONG: case KW_SHORT: case KW_STRUCT:
        case KW_UNION: case KW_ENUM:
            return 1;
        }
    if (g_tok.kind == T_ID) {
        struct Sym *sy = sym_find(g_tok.text);
        if (sy && sy->kind == SYM_TYPEDEF) return 1;
    }
    return 0;
}

static struct Type *ce_primary_val(void)
{
    if (is_punct("(")) { advance(); struct Type *t = ce_cond(); expect(")"); return t; }
    if (is_kw(KW_SIZEOF)) {
        advance();
        if (is_punct("(")) {
            /* Сохраняемся на самой '(' : если дальше идёт ТИП — это
             * sizeof(type), иначе откат и sizeof(expr) со скобками. */
            struct LexState s = lex_save();
            advance();
            if (tok_starts_type()) {
                struct Type *ty = parse_typename();
                expect(")");
                g_ce = ty->size;
                return ty_int;
            }
            lex_load(s);
        }
        struct Type *et = ce_cond();
        expect(")");
        g_ce = et->size;
        return ty_int;
    }
    if (g_tok.kind == T_NUM) { g_ce = g_tok.ival; advance(); return ty_int; }
    if (g_tok.kind == T_ID) {
        struct Sym *sy = sym_find(g_tok.text);
        if (sy && (sy->kind == SYM_CONST || sy->kind == SYM_ENUMCONST)) {
            g_ce = sy->cval; advance(); return ty_int;
        }
        fatal("в константном выражении ожидалась константа, а встретился '%s'", g_tok.text);
    }
    fatal("ожидалась константная величина");
    return ty_int;
}

static struct Type *ce_unary(void)
{
    if (is_punct("-")) { advance(); ce_unary(); g_ce = -g_ce; return ty_int; }
    if (is_punct("+")) { advance(); return ce_unary(); }
    if (is_punct("!")) { advance(); ce_unary(); g_ce = !g_ce; return ty_int; }
    if (is_punct("~")) { advance(); ce_unary(); g_ce = ~g_ce; return ty_int; }
    return ce_primary_val();
}

/* Уровни приоритетов читаются вручную (не макросом): левый операнд берём
 * ДО вызова правого — он уже в g_ce. */
static struct Type *ce_mul(void)
{
    struct Type *t = ce_unary();
    (void)t;
    while (is_punct("*") || is_punct("/") || is_punct("%")) {
        char op = g_tok.text[0];
        int l = g_ce;
        advance();
        ce_unary();
        int r = g_ce;
        if ((op == '/' || op == '%') && r == 0) fatal("деление на ноль в константном выражении");
        g_ce = op == '*' ? l * r : op == '/' ? l / r : l % r;
    }
    return ty_int;
}
static struct Type *ce_add(void)
{
    ce_mul();
    while (is_punct("+") || is_punct("-")) {
        char op = g_tok.text[0];
        int l = g_ce;
        advance();
        ce_mul();
        int r = g_ce;
        g_ce = op == '+' ? l + r : l - r;
    }
    return ty_int;
}
static struct Type *ce_shift(void)
{
    ce_add();
    while (is_punct("<<") || is_punct(">>")) {
        int right = g_tok.text[1] == '>';
        int l = g_ce;
        advance();
        ce_add();
        int r = g_ce;
        g_ce = right ? l >> r : l << r;
    }
    return ty_int;
}
static struct Type *ce_rel(void)
{
    ce_shift();
    while (is_punct("<") || is_punct(">") || is_punct("<=") || is_punct(">=")) {
        char op[3]; strcpy(op, g_tok.text);
        int l = g_ce;
        advance();
        ce_shift();
        int r = g_ce;
        g_ce = op[1] == '=' ? (op[0] == '<' ? l <= r : l >= r)
                            : (op[0] == '<' ? l < r : l > r);
    }
    return ty_int;
}
static struct Type *ce_eq(void)
{
    ce_rel();
    while (is_punct("==") || is_punct("!=")) {
        int eq = g_tok.text[1] == '=';
        int l = g_ce;
        advance();
        ce_rel();
        int r = g_ce;
        g_ce = eq ? l == r : l != r;
    }
    return ty_int;
}
static struct Type *ce_and(void)
{
    ce_eq();
    while (is_punct("&")) { int l = g_ce; advance(); ce_eq(); g_ce = l & g_ce; }
    return ty_int;
}
static struct Type *ce_xor(void)
{
    ce_and();
    while (is_punct("^")) { int l = g_ce; advance(); ce_and(); g_ce = l ^ g_ce; }
    return ty_int;
}
static struct Type *ce_or(void)
{
    ce_xor();
    while (is_punct("|")) { int l = g_ce; advance(); ce_xor(); g_ce = l | g_ce; }
    return ty_int;
}
static struct Type *ce_land(void)
{
    ce_or();
    while (is_punct("&&")) { int l = g_ce; advance(); ce_or(); g_ce = (l && g_ce); }
    return ty_int;
}
static struct Type *ce_lor(void)
{
    ce_land();
    while (is_punct("||")) { int l = g_ce; advance(); ce_land(); g_ce = (l || g_ce); }
    return ty_int;
}
static struct Type *ce_cond(void)
{
    ce_lor();
    if (is_punct("?")) {
        int c = g_ce;
        advance();
        ce_cond();                 /* ветка then — значение пока не важно */
        expect(":");
        int saved = g_ce;
        ce_cond();
        g_ce = c ? saved : g_ce;
    }
    return ty_int;
}

/* ========================================================================
 * ЧАСТЬ 5. ТИПЫ, ДЕКЛАРАТОРЫ, ОБЪЯВЛЕНИЯ
 * ======================================================================== */
/* --- спецификации типа ---------------------------------------------------- */
struct Spec {
    struct Type *base;
    int seen_type;      /* был ли сам тип (а не только const/static)         */
    int is_typedef, is_static, is_extern;
};

static void parse_decl_spec(struct Spec *sp);
static struct Type *parse_declarator(struct Type *base, const char **name);
static void rvalue(struct Type *t);
static void store_op(struct Type *t);
static void emit_char_conv(int uns);


/* Пул полей структур/union: поля разных типов лежат вперемешку, но поля
 * ОДНОЙ структуры добавляются подряд — t->fields указывает на своё окно. */
static struct Field g_fieldpool[FIELD_MAX];
static int          g_nfieldpool;

static void field_add(struct Type *t, const char *name, struct Type *ft, int off)
{
    if (g_nfieldpool >= FIELD_MAX) rfatal("переполнение пула полей (%d)", FIELD_MAX);
    if (!t->fields) t->fields = &g_fieldpool[g_nfieldpool];
    struct Field *f = &g_fieldpool[g_nfieldpool++];
    f->name = intern(name); f->ty = ft; f->off = off;
    t->nfields++;
}

static struct Field *field_find(struct Type *t, const char *name)
{
    for (int i = 0; i < t->nfields; i++)
        if (!strcmp(t->fields[i].name, name)) return &t->fields[i];
    fatal("в %s '%s' нет поля '%s'",
          t->kind == TY_UNION ? "union" : "struct", t->tag ? t->tag : "?", name);
    return NULL;
}

/* Теги struct/union/enum живут в ОБЩЕЙ таблице символов с родом SYM_TAG:
 * своя «именная область», свои уровни вложенности (scope_pop чистит
 * вместе с переменными), но выражения теги не видят. */
static struct Sym *tag_find(const char *name)
{
    for (int i = g_nsyms - 1; i >= 0; i--)
        if (g_syms[i].kind == SYM_TAG && !strcmp(g_syms[i].name, name))
            return &g_syms[i];
    return NULL;
}

static struct Sym *tag_add(const char *name, struct Type *ty)
{
    struct Sym *s = sym_add(name, SYM_TAG, ty);
    s->ty = ty;
    return s;
}

/* --- struct/union --------------------------------------------------------- */
static struct Type *parse_struct_body(int kind, const char *tag)
{
    struct Type *t = NULL;
    struct Sym *ex = tag ? tag_find(tag) : NULL;
    if (ex && ex->ty->kind == kind && ex->ty->nfields == 0 && !ex->ty->size)
        t = ex->ty;                          /* достраиваем ранее объявленный */
    else {
        t = type_new(kind, 0);
        t->tag = tag;
        if (tag) tag_add(tag, t);
    }
    int off = 0, align = 1;
    while (!is_punct("}")) {
        if (g_tok.kind == T_EOF) fatal("незакрытое тело %s '%s'",
                                       kind == TY_UNION ? "union" : "struct",
                                       tag ? tag : "(без имени)");
        struct Spec sp;
        parse_decl_spec(&sp);
        if (!sp.seen_type) fatal("ожидалось имя типа поля");
        if (sp.is_typedef || sp.is_static || sp.is_extern)
            fatal("квалификаторы полей структуры не поддерживаются");
        do {
            const char *fname = NULL;
            struct Type *ft = parse_declarator(sp.base, &fname);
            if (!fname) fatal("поле структуры без имени");
            if (ft->kind == TY_FUNC) fatal("поле-функция в структуре");
            if (ft->kind == TY_VOID) fatal("поле типа void");
            if (ft->kind == TY_ARRAY && ft->nelems <= 0)
                fatal("поле-массив '%s' без размера", fname);
            int fal = ft->size >= 4 ? 4 : 1;
            if (kind == TY_UNION) {
                field_add(t, fname, ft, 0);
                if (ft->size > t->size) { t->size = ft->size; if (fal > align) align = fal; }
            } else {
                off = (off + fal - 1) & ~(fal - 1);
                field_add(t, fname, ft, off);
                off += ft->size;
                t->size = off;                  /* размер struct = конец
                                                 * последнего поля          */
                if (fal > align) align = fal;
            }
        } while (is_punct(",") && (advance(), 1));
        expect(";");
    }
    expect("}");
    t->size = (t->size + align - 1) & ~(align - 1);
    return t;
}

static struct Type *parse_struct(int kind)
{
    const char *tag = NULL;
    if (g_tok.kind == T_ID) tag = take_ident();
    if (!is_punct("{")) {
        if (!tag) fatal("ожидалось имя или '{' после struct/union");
        struct Sym *sy = tag_find(tag);
        if (!sy) {                            /* неявное объявление (forward) */
            struct Type *t = type_new(kind, 0);
            t->tag = tag;
            tag_add(tag, t);
            return t;
        }
        if (sy->ty->kind != kind)
            fatal("'%s' объявлено как %s, а здесь — %s", tag,
                  sy->ty->kind == TY_UNION ? "union" : "struct",
                  kind == TY_UNION ? "union" : "struct");
        return sy->ty;
    }
    advance();
    return parse_struct_body(kind, tag);
}

/* --- enum -----------------------------------------------------------------
 * Enum-тип сводится к int (SIMPLIFIED: перечисления не «свои», но имена
 * констант работают в выражениях и в case). */
static struct Type *parse_enum(void)
{
    const char *tag = NULL;
    if (g_tok.kind == T_ID) tag = take_ident();
    if (!is_punct("{")) {
        if (!tag) fatal("ожидалось имя или '{' после enum");
        struct Sym *sy = tag_find(tag);
        if (!sy) {
            struct Type *t = type_new(TY_INT, 4);
            t->tag = tag;
            tag_add(tag, t);
            return t;
        }
        return sy->ty;
    }
    advance();
    struct Type *t = type_new(TY_INT, 4);
    t->tag = tag;
    if (tag) tag_add(tag, t);
    int v = 0;
    while (!is_punct("}")) {
        if (g_tok.kind == T_EOF) fatal("незакрытое тело enum");
        const char *name = take_ident();
        if (is_punct("=")) {
            advance();
            ce_cond();
            v = g_ce;
        }
        sym_add(name, SYM_ENUMCONST, ty_int)->cval = v;
        v++;
        if (is_punct(",")) advance(); else break;
    }
    expect("}");
    return t;
}

/* --- спецификации типа (объявление — выше, у прототипов) ------------------ */

static void parse_decl_spec(struct Spec *sp)
{
    sp->base = NULL; sp->seen_type = 0;
    sp->is_typedef = sp->is_static = sp->is_extern = 0;
    int uns = 0, signmod = 0;
    for (;;) {
        if (is_kw(KW_TYPEDEF))      { sp->is_typedef = 1; advance(); continue; }
        if (is_kw(KW_STATIC))       { sp->is_static  = 1; advance(); continue; }
        if (is_kw(KW_EXTERN))       { sp->is_extern  = 1; advance(); continue; }
        if (is_kw(KW_CONST) || is_kw(KW_VOLATILE)) { advance(); continue; }
        if (is_kw(KW_UNSIGNED) || is_kw(KW_SIGNED)) {
            if (signmod) fatal("два знаковых модификатора подряд");
            if (sp->seen_type) fatal("'%s' не с другим типом", g_tok.text);
            uns = is_kw(KW_UNSIGNED);
            signmod = 1;
            sp->base = ty_int; sp->seen_type = 1;
            advance(); continue;
        }
        if (is_kw(KW_SHORT) || is_kw(KW_LONG)) {
            /* short/long = int: у нас один размер слова (SIMPLIFIED) */
            if (sp->seen_type && sp->base != ty_int)
                fatal("'%s' не с этим типом", g_tok.text);
            sp->base = ty_int; sp->seen_type = 1;
            advance(); continue;
        }
        if (is_kw(KW_INT)) {
            if (!sp->seen_type) { sp->base = ty_int; sp->seen_type = 1; }
            advance(); continue;
        }
        if (is_kw(KW_CHAR)) {
            /* `unsigned char` — знаковость уже учтена, это НЕ два типа */
            if (sp->seen_type && !signmod) fatal("два типа в одной декларации");
            sp->base = ty_char; sp->seen_type = 1; signmod = 0;
            advance(); continue;
        }
        if (is_kw(KW_VOID)) {
            if (sp->seen_type) fatal("два типа в одной декларации");
            sp->base = ty_void; sp->seen_type = 1;
            advance(); continue;
        }
        if (is_kw(KW_FLOAT) || is_kw(KW_DOUBLE))
            fatal("float/double не поддерживаются (только целые, указатели, структуры)");
        if (is_kw(KW_STRUCT) || is_kw(KW_UNION)) {
            if (sp->seen_type) fatal("два типа в одной декларации");
            int kind = is_kw(KW_UNION) ? TY_UNION : TY_STRUCT;
            advance();
            sp->base = parse_struct(kind);
            sp->seen_type = 1;
            continue;
        }
        if (is_kw(KW_ENUM)) {
            if (sp->seen_type) fatal("два типа в одной декларации");
            advance();
            sp->base = parse_enum();
            sp->seen_type = 1;
            continue;
        }
        if (g_tok.kind == T_ID) {
            struct Sym *sy = sym_find(g_tok.text);
            if (sy && sy->kind == SYM_TYPEDEF) {
                if (sp->seen_type) fatal("два типа в одной декларации");
                sp->base = sy->ty; sp->seen_type = 1;
                advance(); continue;
            }
        }
        break;
    }
    /* знаковость доводим до базового типа: unsigned char → 0..255 */
    if (uns && sp->base == ty_char) sp->base = ty_uchar;
    else if (uns && sp->base == ty_int) sp->base = ty_uint;
}

static struct Type *parse_typename(void)
{
    struct Spec sp;
    parse_decl_spec(&sp);
    if (!sp.seen_type) fatal("ожидалось имя типа");
    const char *dummy = NULL;
    return parse_declarator(sp.base, &dummy);
}

/* --- параметры функции ----------------------------------------------------- */
static struct Type *parse_func_params(struct Type *ret)
{
    struct Type *f = mk_func(ret);
    f->nparams = 0; f->proto = 1;
    if (is_punct(")")) { advance(); f->proto = 0; return f; }   /* () — старый стиль */
    if (is_kw(KW_VOID)) {                        /* (void) — ровно ноль        */
        struct LexState s = lex_save();
        advance();
        if (is_punct(")")) { advance(); return f; }
        lex_load(s);
    }
    do {
        if (is_punct("...")) fatal("variadic-функции не пишутся (variadic есть только у встроенных)");
        struct Spec sp;
        parse_decl_spec(&sp);
        if (!sp.seen_type) fatal("ожидалось имя типа параметра");
        const char *pname = NULL;
        struct Type *pt = parse_declarator(sp.base, &pname);
        if (pt->kind == TY_ARRAY) pt = mk_ptr(pt->base);        /* прототипный decay */
        if (pt->kind == TY_FUNC)  pt = mk_ptr(pt);
        if (pt->kind == TY_VOID)  fatal("параметр типа void");
        if (f->nparams >= MAX_PARAMS)
            fatal("параметров больше %d — предел, как у системных вызовов ядра", MAX_PARAMS);
        f->params[f->nparams] = pt;
        f->pnames[f->nparams] = pname;
        f->nparams++;
    } while (is_punct(",") && (advance(), 1));
    expect(")");
    return f;
}

/* Взгляд на токен ПОСЛЕ '(': декларатор в скобках — `(*a)[3]`, `(*f)(int)` —
 * начинается со звёздочки или имени; `(int)` в этой позиции — параметры. */
static int la_nested_declarator(void)
{
    struct LexState s = lex_save();
    advance();
    int r = (g_tok.kind == T_ID) ||
            (g_tok.kind == T_PUNCT && (!strcmp(g_tok.text, "*") || !strcmp(g_tok.text, "(")));
    lex_load(s);
    return r;
}

/* Суффиксы декларатора: имя (если есть) и хвост [N] / (параметры).
 * Тип достраивается СНАРУЖИ ВНУТРЬ: int a[3] → сначала массив, потом
 * имя; int f(int) → функция, возвращающая int. */
static struct Type *parse_suffixes(struct Type *base, const char **name)
{
    if (g_tok.kind == T_ID) {
        if (!name) fatal("имя в абстрактном деклараторе");
        *name = take_ident();
    }
    /* Размерности собираем и схлопываем СПРАВА НАЛЕВО: int a[2][3] —
     * это «массив из 2 массивов по 3», т.е. последний индекс — внутренний. */
    int dims[16], nd = 0;
    for (;;) {
        if (is_punct("[")) {
            advance();
            int n = 0;
            if (!is_punct("]")) {
                ce_cond();
                n = g_ce;
                if (n < 0) fatal("отрицательный размер массива (%d)", n);
            }
            expect("]");
            if (nd >= 16) fatal("измерений массива больше 16");
            dims[nd++] = n;               /* n=0 только в abstract/параметрах */
        } else if (is_punct("(")) {
            if (nd > 0) fatal("функция не может возвращать массив (SIMPLIFIED)");
            advance();
            base = parse_func_params(base);
        } else break;
    }
    for (int i = nd - 1; i >= 0; i--)
        base = mk_array(base, dims[i]);
    return base;
}

static struct Type *parse_declarator(struct Type *base, const char **name)
{
    /* звёздочки слева: индекс/вызов связываются крепче, поэтому
     * int *a[3] — массив УКАЗАТЕЛЕЙ, а int (*a)[3] — указатель на массив */
    while (is_punct("*")) {
        advance();
        base = mk_ptr(base);
        while (is_kw(KW_CONST) || is_kw(KW_VOLATILE)) advance();
    }
    if (is_punct("(") && la_nested_declarator()) {
        advance();                            /* '('                              */
        /* Заглушка: её адрес вшивается в тип внутреннего декларатора, а
         * после разбора суффиксов мы мутируем её в настоящий тип — так
         * решается знаменитая «спираль декларатора» C без AST. */
        struct Type *ph = type_new(TY_INT, 4);
        struct Type *inner = parse_declarator(ph, name);
        expect(")");
        struct Type *outer = parse_suffixes(base, name);
        *ph = *outer;                        /* вставляем суффиксы внутрь      */
        return inner;
    }
    return parse_suffixes(base, name);
}

/* Досчитать размер массива по инициализатору: int a[] = {1,2,3} / char s[]="ab".
 * Считаем запятые ВЕРХНЕГО уровня между скобками — вложенные {…} считаются
 * одним элементом. */
static int count_init_elems(void)
{
    struct LexState s = lex_save();
    advance();                               /* '{' */
    int n = 1, depth = 0, any = 0;
    if (is_punct("}")) { lex_load(s); return 0; }
    while (g_tok.kind != T_EOF) {
        if (is_punct("{") || is_punct("(") || is_punct("[")) depth++;
        else if (is_punct("}") || is_punct(")") || is_punct("]")) {
            if (depth == 0) break;
            depth--;
        } else if (depth == 0 && is_punct(",")) n++;
        if (depth == 0 || !is_punct("{")) any = 1;
        advance();
    }
    (void)any;
    lex_load(s);
    return n;
}

/* --- инициализаторы --------------------------------------------------------
 * af/base описывают, КАКДЫЙ раз вычислить адрес элемента: для глобала это
 * PUSH константы, для локальной — OP_LOCAL со смещением в кадре. Разбор
 * рекурсивный: {…} для массивов и структур, скобки можно опустить. */
typedef void (*addr_fn)(int32_t base, int off);
static void addr_global(int32_t base, int off) { emit_op32(OP_PUSH, base + off); }
static void addr_local(int32_t base, int off) { emit_op32(OP_LOCAL, base + off); }

static void parse_init_str(addr_fn af, int32_t base, int n)
{
    /* строковый литерал в char-массив: копируем n байт (включая '\0') */
    int32_t src = perm_alloc(n);
    memcpy(mem + src, g_tok.text, (size_t)(n - 1));
    mem[src + n - 1] = 0;
    advance();
    af(base, 0);
    emit_op32(OP_PUSH, src);
    emit_op32(OP_COPY, n);
    emit(OP_POP);                              /* значение никому не нужно  */
}

static void parse_init(addr_fn af, int32_t base, struct Type *t)
{
    if (t->kind == TY_ARRAY && t->base->kind == TY_CHAR && g_tok.kind == T_STR) {
        int n = g_tok.slen + 1;
        if (n > t->size) fatal("строковый литерал (%d байт) не влезает в массив (%d)", n, t->size);
        parse_init_str(af, base, n);
        return;
    }
    if (is_punct("{")) {
        advance();
        if (t->kind == TY_ARRAY) {
            int idx = 0;
            while (!is_punct("}")) {
                if (g_tok.kind == T_EOF) fatal("незакрытый список инициализации");
                if (idx >= t->nelems)
                    fatal("элементов больше, чем мест в массиве (%d)", t->nelems);
                parse_init(af, base + (int32_t)idx * t->base->size, t->base);
                idx++;
                if (is_punct(",")) advance(); else break;
            }
            expect("}");
        } else if (t->kind == TY_STRUCT) {
            int fi = 0;
            while (!is_punct("}")) {
                if (g_tok.kind == T_EOF) fatal("незакрытый список инициализации");
                if (fi >= t->nfields) fatal("полей больше, чем в структуре (%d)", t->nfields);
                parse_init(af, base + t->fields[fi].off, t->fields[fi].ty);
                fi++;
                if (is_punct(",")) advance(); else break;
            }
            expect("}");
        } else if (t->kind == TY_UNION) {
            parse_init(af, base, t->fields[0].ty);
            while (!is_punct("}")) {
                if (is_punct(",")) advance(); else fatal("в union инициализируется одно поле");
            }
            expect("}");
        } else {
            af(base, 0);
            struct Type *et = parse_assign();
            rvalue(et);
            store_op(t);
            emit(OP_POP);
            while (!is_punct("}")) {
                if (is_punct(",")) advance(); else fatal("скаляру — одно значение");
            }
            expect("}");
        }
        /* лишние элементы молча отбрасываем: память уже обнулена */
        return;
    }
    if (t->kind == TY_ARRAY)
        fatal("массив инициализируется списком {...} или строкой");
    if (t->kind == TY_STRUCT || t->kind == TY_UNION) {
        /* C разрешает `struct P q = p;` — копия чужого значения */
        af(base, 0);
        struct Type *et = parse_assign();
        if (et->kind != t->kind)
            fatal("инициализация агрегата выражением другого типа");
        rvalue(et);
        emit_op32(OP_COPY, t->size);
        emit(OP_POP);
        return;
    }
    af(base, 0);
    struct Type *et = parse_assign();
    rvalue(et);
    store_op(t);
    emit(OP_POP);
}

/* --- объявления ------------------------------------------------------------ */
static struct Sym *g_curfunc;      /* текущая функция (для return)          */
static int g_frame_used;           /* байт кадра текущей функции/линии      */
static int g_enter_at;             /* позиция операнда OP_ENTER             */
static int g_ret_slot;             /* слот скрытого указателя возврата      */

/* Прототипы/определения: отложенные вызовы ждут адреса тела. */
struct FnFix { int at; const char *name; int nargs; };   /* nargs<0 = «адрес» */
static struct FnFix g_fnfix[512];
static int g_nfnfix;

static void patch32(int at, int v)
{
    g_code[at]     = (unsigned char)(v & 0xFF);
    g_code[at + 1] = (unsigned char)((v >> 8) & 0xFF);
    g_code[at + 2] = (unsigned char)((v >> 16) & 0xFF);
    g_code[at + 3] = (unsigned char)((v >> 24) & 0xFF);
}

static void add_fnfix(int at, const char *name, int nargs)
{
    if (g_nfnfix >= 512) rfatal("переполнение таблицы отложенных вызовов");
    g_fnfix[g_nfnfix].at = at;
    g_fnfix[g_nfnfix].name = name;
    g_fnfix[g_nfnfix].nargs = nargs;
    g_nfnfix++;
}

static void patch_fnfixes(struct Sym *sym)
{
    for (int i = 0; i < g_nfnfix; i++) {
        if (g_fnfix[i].at < 0 || strcmp(g_fnfix[i].name, sym->name)) continue;
        patch32(g_fnfix[i].at, sym->code);
        if (g_fnfix[i].nargs >= 0 && sym->ty->proto &&
            g_fnfix[i].nargs != sym->ty->nparams)
            fatal("вызов '%s': передано %d аргументов, объявлено %d",
                  sym->name, g_fnfix[i].nargs, sym->ty->nparams);
        g_fnfix[i].at = -1;
    }
}

static void fnfix_check_remaining(void)
{
    for (int i = 0; i < g_nfnfix; i++)
        if (g_fnfix[i].at >= 0)
            fatal("вызвана функция '%s', которая нигде не определена", g_fnfix[i].name);
    g_nfnfix = 0;
}

/* Тело функции: кадр, пролог (раздача аргументов), тело, неявный return. */
static void parse_func_body(struct Sym *sym)
{
    if (sym->defined) fatal("функция '%s' определена дважды", sym->name);
    int skip = emit_jmp(OP_JMP);            /* исполнение перепрыгивает тело */
    int start = g_clen;
    struct Type *ret = sym->ty->base;

    g_frame_used = 0;
    g_enter_at = emit_op(OP_ENTER);
    emit32(0);                              /* размер кадра — патчем в конце  */
    if (ret->kind == TY_STRUCT || ret->kind == TY_UNION) {
        g_ret_slot = 0;
        g_frame_used = 4;                   /* скрытый указатель возврата     */
    } else g_ret_slot = -1;

    int poff[MAX_PARAMS];
    for (int i = 0; i < sym->ty->nparams; i++) {
        struct Type *pt = sym->ty->params[i];
        int sz = (pt->kind == TY_STRUCT || pt->kind == TY_UNION) ? ((pt->size + 3) & ~3) : 4;
        poff[i] = g_frame_used;
        g_frame_used += sz;
    }

    g_scope++;
    for (int i = 0; i < sym->ty->nparams; i++) {
        if (!sym->ty->pnames[i])
            fatal("параметр №%d функции '%s' без имени (в определении имена обязательны)",
                  i + 1, sym->name);
        struct Sym *ps = sym_add(sym->ty->pnames[i], SYM_VAR, sym->ty->params[i]);
        ps->addr = poff[i];
    }
    /* Пролог: на стеке лежат аргументы в порядке вызова, т.е. последний —
     * на вершине; под НИМИ (если функция возвращает структуру) лежит
     * скрытый указатель возврата. Значит аргументы снимаем первыми
     * (в обратном порядке), а скрытый указатель — последним. */
    for (int i = sym->ty->nparams - 1; i >= 0; i--) {
        struct Type *pt = sym->ty->params[i];
        if (pt->kind == TY_STRUCT || pt->kind == TY_UNION)
            emit_op32(OP_COPYL, poff[i] | (pt->size << 16));
        else emit_op32(OP_STL, poff[i]);
    }
    if (g_ret_slot >= 0) emit_op32(OP_STL, g_ret_slot);

    struct Sym *savedfunc = g_curfunc;
    g_curfunc = sym;
    expect("{");
    while (!is_punct("}")) {
        if (g_tok.kind == T_EOF) fatal("незакрытое тело функции '%s'", sym->name);
        parse_stmt();
    }
    expect("}");
    emit_op32(OP_PUSH, 0);                  /* неявный return 0                */
    emit(OP_RET);

    patch32(g_enter_at, g_frame_used);
    g_scope--;
    scope_pop();
    g_curfunc = savedfunc;

    sym->code = start;
    sym->defined = 1;
    patch_fnfixes(sym);
    fixup(skip, g_clen);                    /* тело пропускается при падении   */
    note_line();
}

/* --- объявления ------------------------------------------------------------ */
static void parse_decl(void)
{
    struct Spec sp;
    parse_decl_spec(&sp);
    if (!sp.seen_type) fatal("ожидалось имя типа");
    if (is_punct(";")) { advance(); return; }        /* struct P { ... }; */
    do {
        const char *name = NULL;
        struct Type *t = parse_declarator(sp.base, &name);
        if (!name) fatal("абстрактный декларатор вне приведения типа");
        if (t->kind == TY_FUNC) {
            if (g_scope > 0) fatal("вложенная функция '%s' не поддерживается", name);
            struct Sym *sy = sym_find(name);
            if (sy && sy->kind != SYM_FUNC) fatal("'%s' уже объявлена не как функция", name);
            if (!sy) sy = sym_add(name, SYM_FUNC, t);
            else sy->ty = t;                          /* уточняем прототип */
            if (is_punct(";")) { advance(); return; } /* прототип */
            parse_func_body(sy);
            return;
        }
        if (sp.is_typedef) {
            sym_add(name, SYM_TYPEDEF, t);
            continue;                                 /* ';' проверит цикл */
        }
        if (t->kind == TY_VOID) fatal("переменная '%s' типа void", name);
        if (t->kind == TY_ARRAY && t->nelems == 0) {
            /* int a[] = {1,2,3} / char s[] = "ab": размер досчитываем */
            if (!is_punct("=")) fatal("массив '%s' без размера и без инициализатора", name);
            struct LexState s = lex_save();
            advance();
            if (is_punct("{")) {
                int n = count_init_elems();
                if (n <= 0) fatal("пустой список инициализации у '%s'", name);
                t->nelems = n;
                t->size = n * t->base->size;
            } else if (g_tok.kind == T_STR && t->base->kind == TY_CHAR) {
                t->nelems = g_tok.slen + 1;
                t->size = t->nelems;
            } else fatal("ожидался список {...} или строка для '%s'", name);
            lex_load(s);
        }
        if (g_scope == 0) {
            /* Глобальная переменная живёт в постоянном регионе арены и
             * ОБНУЛЯЕТСЯ (как в настоящем C); инициализатор — обычный код,
             * который выполнится до main. */
            int32_t size = t->size > 0 ? t->size : 4;
            int32_t addr = perm_alloc(size);
            memset(mem + addr, 0, (size_t)size);
            struct Sym *sy = sym_add(name, SYM_VAR, t);
            sy->addr = addr;
            if (is_punct("=")) { advance(); parse_init(addr_global, addr, t); }
        } else {
            int sz = (t->size + 3) & ~3;
            if (sz < 4) sz = 4;
            int off = g_frame_used;
            g_frame_used += sz;
            struct Sym *sy = sym_add(name, SYM_VAR, t);
            sy->addr = off;                           /* смещение в кадре */
            if (is_punct("=")) { advance(); parse_init(addr_local, off, t); }
        }
    } while (is_punct(",") && (advance(), 1));
    expect(";");
}

/* ========================================================================
 * ЧАСТЬ 6. ВЫРАЖЕНИЯ
 * ======================================================================== */

/* Правило жизни одного «операнда»: разбор кладёт на стек либо ЗНАЧЕНИЕ,
 * либо АДРЕС (lvalue). g_lval говорит, что на вершине лежит адрес, а не
 * значение; rvalue() превращает адрес в значение ровно один раз (и сразу
 * гасит флаг), поэтому двойной «дозагрузки» не бывает. */
static int g_lval;

/* Состояние «последнего имени-функции»: имя ещё НЕ положено на стек
 * (адрес нужен либо для вызова, либо как значение). */
enum { CALL_NONE, CALL_INTERP, CALL_NATIVE };
static int          g_callkind;
static struct Sym  *g_callsym;
static struct Native *g_callnat;
static int          g_fnpending;

static void store_op(struct Type *t)
{
    emit(t->kind == TY_CHAR ? OP_STB : OP_ST);
}

static void load_op(struct Type *t)
{
    if (t->kind == TY_CHAR) emit(t->uns ? OP_LDBU : OP_LDB);
    else emit(OP_LD);
}

static void emit_char_conv(int uns)
{
    /* Приведение к char: значение обрезается и растягивается — как делает
     * gcc (знаковый char знаково, unsigned — нулевым расширением). */
    if (uns) { emit_op32(OP_PUSH, 0xFF); emit(OP_AND); }
    else { emit_op32(OP_PUSH, 24); emit(OP_SHL); emit_op32(OP_PUSH, 24); emit(OP_SHR); }
}

static void emit_fn_addr(struct Sym *sy, struct Native *nat)
{
    if (nat) fatal("нельзя взять адрес встроенной функции '%s' (SIMPLIFIED)", nat->name);
    if (sy->defined) { emit_op32(OP_PUSH, sy->code); return; }
    emit(OP_PUSH);
    add_fnfix(g_clen, sy->name, -1);
    emit32(0);
}

static void rvalue(struct Type *t)
{
    if (t->kind == TY_FUNC) {
        if (g_fnpending) { g_fnpending = 0; emit_fn_addr(g_callsym, g_callnat); }
        return;
    }
    if (!g_lval) return;
    g_lval = 0;
    /* массив/структура: их «значение» — это и есть адрес, тут грузить нечего */
    if (t->kind == TY_ARRAY || t->kind == TY_STRUCT || t->kind == TY_UNION) return;
    load_op(t);
}

static struct Type *parse_expr(void);
static struct Type *parse_logor(void);
static struct Type *parse_unary(void);

/* --- primary --------------------------------------------------------------- */
static struct Type *parse_primary(void)
{
    g_callkind = CALL_NONE; g_callsym = NULL; g_callnat = NULL; g_fnpending = 0;
    if (is_punct("(")) { advance(); struct Type *t = parse_expr(); expect(")"); return t; }
    if (g_tok.kind == T_NUM) {
        emit_op32(OP_PUSH, g_tok.ival);
        advance();
        g_lval = 0;
        return ty_int;
    }
    if (g_tok.kind == T_STR) {
        /* литерал кладём в постоянный регион: он живёт всю программу */
        int32_t a = perm_alloc(g_tok.slen + 1);
        memcpy(mem + a, g_tok.text, (size_t)g_tok.slen);
        mem[a + g_tok.slen] = 0;
        emit_op32(OP_PUSH, a);
        advance();
        g_lval = 0;
        return mk_array(ty_char, g_tok.slen + 1);
    }
    if (g_tok.kind != T_ID) fatal("ожидалось выражение, а встретилось '%s'",
                                  g_tok.kind == T_EOF ? "конец файла" : g_tok.text);
    const char *name = intern(g_tok.text);   /* копия: advance() затрёт буфер */
    struct Sym *sy = sym_find(name);
    if (!sy) {
        struct Native *nat = native_find(name);
        if (nat) {
            advance();
            g_callkind = CALL_NATIVE;
            g_callnat = nat;
            g_fnpending = 1;
            return mk_func(ty_int);
        }
        fatal("необъявленный идентификатор '%s' (в C99 неявного объявления нет)", name);
    }
    advance();
    switch (sy->kind) {
    case SYM_VAR:
        if (sy->scope > 0) emit_op32(OP_LOCAL, sy->addr);
        else emit_op32(OP_PUSH, sy->addr);
        g_lval = 1;
        return sy->ty;
    case SYM_FUNC:
        g_callkind = CALL_INTERP;
        g_callsym = sy;
        g_fnpending = 1;
        g_lval = 0;
        return sy->ty;
    case SYM_CONST:
    case SYM_ENUMCONST:
        emit_op32(OP_PUSH, sy->cval);
        g_lval = 0;
        return ty_int;
    case SYM_TYPEDEF:
        fatal("'%s' — имя типа, а не значение", name);
        break;
    case SYM_TAG:
        fatal("'%s' — имя типа структуры, а не значение", name);
        break;
    }
    return ty_int;
}

static struct Field *field_find(struct Type *t, const char *name);

/* --- postfix: вызовы, индекс, поля, ++/-- ---------------------------------- */
static void emit_incrdec(struct Type *t, int inc, int prefix);
static struct Type *usual_int(struct Type *t);

static struct Type *parse_postfix(void)
{
    struct Type *t = parse_primary();
    for (;;) {
        if (is_punct("(")) {
            advance();
            /* --- вызов --- */
            struct Sym *csym = NULL;
            struct Native *cnat = NULL;
            struct Type *fty = t;
            if (g_fnpending && t->kind == TY_FUNC) {
                if (g_callkind == CALL_NATIVE) cnat = g_callnat;
                else csym = g_callsym;
                g_fnpending = 0;
            } else if (t->kind == TY_PTR && t->base->kind == TY_FUNC) {
                rvalue(t);                       /* адрес цели на стеке */
                fty = t->base;
            } else fatal("вызывается не функция (тип не function)");

            struct Type *ret = fty->base;
            int hret = 0;                      /* скрытый указатель возврата? */
            if (ret->kind == TY_STRUCT || ret->kind == TY_UNION) {
                /* Скрытый указатель возврата (i386 ABI): место под структуру
                 * резервируется В КАДРЕ ВЫЗЫВАЮЩЕГО и передаётся первым. */
                int need = (ret->size + 3) & ~3;
                int slot = g_frame_used;
                g_frame_used += need;
                emit_op32(OP_LOCAL, slot);
                hret = 1;
            }
            int nargs = 0;
            int proto = fty->proto;
            while (!is_punct(")")) {
                if (g_tok.kind == T_EOF) fatal("незакрытый список аргументов");
                if (nargs >= 16) fatal("аргументов вызова больше 16");
                struct Type *at = parse_assign();
                if (proto && nargs < fty->nparams) {
                    struct Type *p = fty->params[nargs];
                    if (p->kind == TY_STRUCT || p->kind == TY_UNION) {
                        if (at->kind != p->kind || !g_lval)
                            fatal("аргумент №%d: ожидалась структура '%s'",
                                  nargs + 1, p->tag ? p->tag : "?");
                        /* адрес источника уже на стеке — callee скопирует */
                    } else {
                        rvalue(at);
                        if (!is_scalar(at) && at->kind != TY_ARRAY)
                            fatal("аргумент №%d: ожидалось скалярное значение", nargs + 1);
                        if (p->kind == TY_CHAR) emit_char_conv(p->uns);
                    }
                } else {
                    rvalue(at);
                    if (at->kind == TY_STRUCT || at->kind == TY_UNION)
                        fatal("структура в непрототипированный вызов — нужен прототип (SIMPLIFIED)");
                }
                nargs++;
                if (is_punct(",")) advance(); else break;
            }
            expect(")");
            if (proto && nargs != fty->nparams)
                fatal("функция ждёт %d аргументов, передано %d", fty->nparams, nargs);
            if (cnat) {
                if (nargs < cnat->minargs)
                    fatal("встроенная '%s' получила %d аргументов, а требует не меньше %d",
                          cnat->name, nargs, cnat->minargs);
                if (cnat->maxargs >= 0 && nargs > cnat->maxargs)
                    fatal("встроенная '%s' получила %d аргументов, а берёт не больше %d",
                          cnat->name, nargs, cnat->maxargs);
                emit(OP_CALLN);
                emit32((nargs << 8) | (int)(cnat - NATIVES));
            } else if (csym) {
                if (csym->defined) emit_op32(OP_CALL, csym->code);
                else { emit(OP_CALL); add_fnfix(g_clen, csym->name, nargs); emit32(0); }
            } else {
                emit(OP_CALLI);
                emit32(nargs | (hret ? 0x10000 : 0));  /* бит 16 = скрытый
                                                 * указатель возврата       */
            }
            g_lval = 0;
            t = ret;
            continue;
        }
        if (is_punct("[")) {
            advance();
            if (t->kind == TY_ARRAY) rvalue(t);
            else if (t->kind == TY_PTR) rvalue(t);
            else fatal("индексирование не массива и не указателя");
            struct Type *elem = t->base;
            struct Type *it = parse_expr();
            rvalue(it);
            expect("]");
            emit_op32(OP_PUSH, elem->size);
            emit(OP_MUL);
            emit(OP_ADD);
            t = elem;
            g_lval = 1;
            continue;
        }
        if (is_punct(".")) {
            advance();
            if (t->kind != TY_STRUCT && t->kind != TY_UNION)
                fatal("'.' — только у структуры/union (тип не aggregate)");
            rvalue(t);                 /* у агрегата значение = адрес */
            const char *fname = take_ident();
            struct Field *f = field_find(t, fname);
            emit_op32(OP_PUSH, f->off);
            emit(OP_ADD);
            t = f->ty;
            g_lval = 1;
            continue;
        }
        if (is_punct("->")) {
            advance();
            if (t->kind != TY_PTR || (t->base->kind != TY_STRUCT && t->base->kind != TY_UNION))
                fatal("'->' — только от указателя на структуру/union");
            rvalue(t);                 /* загружаем сам указатель */
            const char *fname = take_ident();
            struct Field *f = field_find(t->base, fname);
            emit_op32(OP_PUSH, f->off);
            emit(OP_ADD);
            t = f->ty;
            g_lval = 1;
            continue;
        }
        if (is_punct("++") || is_punct("--")) {
            int inc = g_tok.text[1] == '+';
            advance();
            emit_incrdec(t, inc, 0);
            t = usual_int(t);
            continue;
        }
        break;
    }
    return t;
}

/* ++/-- (и префиксный, и постфиксный). Штрих-алгебра вместо временных
 * слотов: new = old ± d, значит old = new ∓ d — точное равенство, а не
 * трюк с запятыми. */
static void emit_incrdec(struct Type *t, int inc, int prefix)
{
    if (!g_lval) fatal("++/-- только от переменной");
    if (t->kind == TY_ARRAY || t->kind == TY_STRUCT || t->kind == TY_UNION)
        fatal("++/-- от агрегата");
    int d = (t->kind == TY_PTR) ? t->base->size : 1;
    /* [a] → [a,a] → [a,v] → [a,v,d] → [a,new] → [new] (→ [old]) */
    emit(OP_DUP);
    load_op(t);
    emit_op32(OP_PUSH, d);                  /* прибавляемый шаг            */
    emit(inc ? OP_ADD : OP_SUB);            /* new = old ± d               */
    store_op(t);                            /* ST снимает адрес и кладёт
                                             * значение — баланс ровный    */
    if (!prefix) { emit_op32(OP_PUSH, d); emit(inc ? OP_SUB : OP_ADD); }
    g_lval = 0;
}

static struct Type *usual_int(struct Type *t) { (void)t; return ty_int; }

/* --- unary ----------------------------------------------------------------- */
static int la_type_after_paren(void)
{
    struct LexState s = lex_save();
    advance();
    int r = tok_starts_type();
    lex_load(s);
    return r;
}

static struct Type *parse_unary(void)
{
    if (is_punct("(") && la_type_after_paren()) {
        advance();
        struct Type *ct = parse_typename();
        expect(")");
        if (ct->kind == TY_STRUCT || ct->kind == TY_UNION || ct->kind == TY_ARRAY ||
            ct->kind == TY_FUNC)
            fatal("приведение к агрегату/массиву/функции невозможно");
        struct Type *t = parse_unary();
        rvalue(t);
        if (ct->kind == TY_CHAR) emit_char_conv(ct->uns);
        g_lval = 0;
        return ct;
    }
    if (is_punct("+")) { advance(); struct Type *t = parse_unary(); rvalue(t); g_lval = 0; return t; }
    if (is_punct("-")) { advance(); struct Type *t = parse_unary(); rvalue(t); emit(OP_NEG); g_lval = 0; return t; }
    if (is_punct("~")) { advance(); struct Type *t = parse_unary(); rvalue(t); emit(OP_NOT); g_lval = 0; return t; }
    if (is_punct("!")) { advance(); struct Type *t = parse_unary(); rvalue(t); emit(OP_LNOT); g_lval = 0; return ty_int; }
    if (is_punct("*")) {
        advance();
        struct Type *t = parse_unary();
        rvalue(t);
        if (t->kind != TY_PTR) fatal("разыменование не-указателя (тип не pointer)");
        g_lval = 1;
        return t->base;
    }
    if (is_punct("&")) {
        advance();
        struct Type *t = parse_unary();
        if (t->kind == TY_FUNC) rvalue(t);        /* адрес функции */
        else if (!g_lval) fatal("адрес можно брать только от переменной");
        g_lval = 0;
        return mk_ptr(t);
    }
    if (is_kw(KW_SIZEOF)) {
        advance();
        int size = 0, done = 0;
        if (is_punct("(")) {
            /* '(' + тип → sizeof(type); иначе откат и sizeof(expr) */
            struct LexState s = lex_save();
            advance();
            if (tok_starts_type()) {
                struct Type *ty = parse_typename();
                expect(")");
                size = ty->size;
                done = 1;
            } else lex_load(s);
        }
        if (!done) {
            /* sizeof(expr): разбираем, НЕ генерируя код — ни побочных
             * эффектов, ни роста кадра. Откатываем всё, что успели. */
            int cl = g_clen, nf = g_nfix, nl = g_nlines, lv = g_lval, fr = g_frame_used;
            struct Type *t = parse_unary();
            size = t->size;
            g_clen = cl; g_nfix = nf; g_nlines = nl; g_lval = lv; g_frame_used = fr;
        }
        emit_op32(OP_PUSH, size);
        g_lval = 0;
        return ty_int;
    }
    if (is_punct("++") || is_punct("--")) {
        int inc = g_tok.text[1] == '+';
        advance();
        struct Type *t = parse_unary();
        emit_incrdec(t, inc, 1);
        return usual_int(t);
    }
    return parse_postfix();
}

/* --- лестница приоритетов --------------------------------------------------- */
static struct Type *parse_mul(void)
{
    struct Type *t = parse_unary();
    while (is_punct("*") || is_punct("/") || is_punct("%")) {
        int op = g_tok.text[0];
        rvalue(t);
        advance();
        struct Type *rt = parse_unary();
        if (op != '*' && (rt->kind == TY_PTR || rt->kind == TY_ARRAY || t->kind == TY_PTR))
            fatal("деление/остаток от указателя");
        rvalue(rt);
        emit(op == '*' ? OP_MUL : op == '/' ? OP_DIV : OP_MOD);
        t = ty_int;
        g_lval = 0;
    }
    return t;
}

static struct Type *parse_add(void)
{
    struct Type *t = parse_mul();
    while (is_punct("+") || is_punct("-")) {
        int sub = g_tok.text[0] == '-';
        struct Type *lt = t;
        rvalue(lt);
        advance();
        struct Type *rt = parse_mul();
        int lptr = lt->kind == TY_PTR || lt->kind == TY_ARRAY;
        int rptr = rt->kind == TY_PTR || rt->kind == TY_ARRAY;
        if (lptr || rptr) {
            if (lptr && rptr) {
                if (!sub) fatal("сумма двух указателей бессмысленна");
                rvalue(rt);
                emit(OP_SUB);                    /* разность адресов / размер */
                emit_op32(OP_PUSH, lt->base->size);
                emit(OP_DIV);
                t = ty_int;
                g_lval = 0;
                continue;
            }
            struct Type *ptr = lptr ? lt : rt;
            struct Type *num = lptr ? rt : lt;
            if (!is_scalar(num)) fatal("к указателю прибавляется только целое");
            if (sub && rptr) fatal("вычитание указателя ИЗ указателя только как разность");
            rvalue(ptr);                      /* значение самого указателя   */
            rvalue(num);                      /* и смещение                  */
            emit_op32(OP_PUSH, ptr->base->size);
            emit(OP_MUL);
            emit(sub ? OP_SUB : OP_ADD);
            t = mk_ptr(ptr->base);
            g_lval = 0;
            continue;
        }
        rvalue(rt);
        emit(sub ? OP_SUB : OP_ADD);
        t = ty_int;
        g_lval = 0;
    }
    return t;
}

static struct Type *parse_shift(void)
{
    struct Type *t = parse_add();
    while (is_punct("<<") || is_punct(">>")) {
        int right = g_tok.text[1] == '>';
        rvalue(t);
        advance();
        struct Type *rt = parse_add();
        rvalue(rt);
        emit(right ? OP_SHR : OP_SHL);
        t = ty_int;
        g_lval = 0;
    }
    return t;
}

static struct Type *parse_rel(void)
{
    struct Type *t = parse_shift();
    for (;;) {
        int op = 0;
        if (is_punct("<")) op = OP_LT;
        else if (is_punct("<=")) op = OP_LE;
        else if (is_punct(">")) op = OP_GT;
        else if (is_punct(">=")) op = OP_GE;
        else break;
        rvalue(t);
        advance();
        struct Type *rt = parse_shift();
        rvalue(rt);
        emit(op);
        t = ty_int;
        g_lval = 0;
    }
    return t;
}

static struct Type *parse_eq(void)
{
    struct Type *t = parse_rel();
    for (;;) {
        int op = 0;
        if (is_punct("==")) op = OP_EQ;
        else if (is_punct("!=")) op = OP_NE;
        else break;
        rvalue(t);
        advance();
        struct Type *rt = parse_rel();
        rvalue(rt);
        emit(op);
        t = ty_int;
        g_lval = 0;
    }
    return t;
}

/* Оставшиеся уровни — про биты и логику; все они складывают результат в
 * int, а && || вдобавок коротко замыкают (обязательное требование C). */
static struct Type *parse_bitand(void)
{
    struct Type *t = parse_eq();
    while (is_punct("&")) {
        rvalue(t);
        advance();
        struct Type *rt = parse_eq();
        rvalue(rt);
        emit(OP_AND);
        t = ty_int; g_lval = 0;
    }
    return t;
}

static struct Type *parse_bitxor(void)
{
    struct Type *t = parse_bitand();
    while (is_punct("^")) {
        rvalue(t);
        advance();
        struct Type *rt = parse_bitand();
        rvalue(rt);
        emit(OP_XOR);
        t = ty_int; g_lval = 0;
    }
    return t;
}

static struct Type *parse_bitor(void)
{
    struct Type *t = parse_bitxor();
    while (is_punct("|")) {
        rvalue(t);
        advance();
        struct Type *rt = parse_bitxor();
        rvalue(rt);
        emit(OP_OR);
        t = ty_int; g_lval = 0;
    }
    return t;
}

static struct Type *parse_logand(void)
{
    struct Type *t = parse_bitor();
    while (is_punct("&&")) {
        rvalue(t);
        advance();
        int jfalse = emit_jmp(OP_JZ);
        struct Type *rt = parse_bitor();
        rvalue(rt);
        int j2 = emit_jmp(OP_JZ);
        emit_op32(OP_PUSH, 1);
        int jend = emit_jmp(OP_JMP);
        fixup(jfalse, g_clen);
        fixup(j2, g_clen);
        emit_op32(OP_PUSH, 0);
        fixup(jend, g_clen);
        t = ty_int; g_lval = 0;
    }
    return t;
}

static struct Type *parse_logor(void)
{
    struct Type *t = parse_logand();
    while (is_punct("||")) {
        rvalue(t);
        advance();
        int jtrue = emit_jmp(OP_JNZ);
        struct Type *rt = parse_logand();
        rvalue(rt);
        int j2 = emit_jmp(OP_JNZ);
        emit_op32(OP_PUSH, 0);
        int jend = emit_jmp(OP_JMP);
        fixup(jtrue, g_clen);
        fixup(j2, g_clen);
        emit_op32(OP_PUSH, 1);
        fixup(jend, g_clen);
        t = ty_int; g_lval = 0;
    }
    return t;
}

static struct Type *parse_cond(void)
{
    struct Type *ct = parse_logor();
    if (!is_punct("?")) return ct;
    rvalue(ct);
    advance();
    int jelse = emit_jmp(OP_JZ);
    struct Type *at = parse_assign();
    rvalue(at);
    int jend = emit_jmp(OP_JMP);
    fixup(jelse, g_clen);
    expect(":");
    struct Type *et = parse_assign();
    rvalue(et);
    fixup(jend, g_clen);
    g_lval = 0;
    return at->kind == TY_VOID ? et : at;
}

static int assign_op(void)
{
    if (g_tok.kind != T_PUNCT) return 0;
    const char *t = g_tok.text;
    if (!strcmp(t, "="))  return 1;
    if (!strcmp(t, "+=")) return 2;
    if (!strcmp(t, "-=")) return 3;
    if (!strcmp(t, "*=")) return 4;
    if (!strcmp(t, "/=")) return 5;
    if (!strcmp(t, "%=")) return 6;
    if (!strcmp(t, "&=")) return 7;
    if (!strcmp(t, "|=")) return 8;
    if (!strcmp(t, "^=")) return 9;
    if (!strcmp(t, "<<=")) return 10;
    if (!strcmp(t, ">>=")) return 11;
    return 0;
}

static int binop_for_assign(int kind)
{
    static const int ops[] = { OP_ADD, OP_SUB, OP_MUL, OP_DIV, OP_MOD,
                               OP_AND, OP_OR, OP_XOR, OP_SHL, OP_SHR };
    return ops[kind];
}

static struct Type *parse_assign(void)
{
    struct Type *lt = parse_cond();
    int op = assign_op();
    if (!op) return lt;
    if (!g_lval) fatal("левый операнд присваивания — не переменная");
    if (lt->kind == TY_ARRAY) fatal("нельзя присвоить массив (можно *ptr)");
    if (lt->kind == TY_FUNC || lt->kind == TY_VOID)
        fatal("нельзя присвоить функцию/void");
    advance();
    if (op == 1) {
        struct Type *rt = parse_assign();
        if (lt->kind == TY_STRUCT || lt->kind == TY_UNION) {
            if (rt->kind != lt->kind) fatal("присваивание структуры от не-структуры");
            rvalue(rt);                          /* адрес источника на стеке */
            emit_op32(OP_COPY, lt->size);        /* [dst, src] → [dst]        */
        } else {
            rvalue(rt);
            store_op(lt);
        }
    } else {
        int kind = op - 2;                       /* 0:'+' … 9:'>>'            */
        if (lt->kind == TY_STRUCT || lt->kind == TY_UNION)
            fatal("составное присваивание структуры");
        emit(OP_DUP);
        load_op(lt);
        struct Type *rt = parse_assign();
        rvalue(rt);
        if (lt->kind == TY_PTR) {
            if (kind != 0 && kind != 1) fatal("указатель можно только прибавлять/вычитать");
            if (!is_scalar(rt)) fatal("к указателю прибавляется целое");
            emit_op32(OP_PUSH, lt->base->size);
            emit(OP_MUL);
        } else if (kind == 8 || kind == 9) {
            /* |=, ^= с указателем — бессмысленны, но и не вредят */
        }
        emit(binop_for_assign(kind));
        store_op(lt);
    }
    g_lval = 0;
    return lt;
}

static struct Type *parse_expr(void)
{
    struct Type *t = parse_assign();
    while (is_punct(",")) {
        rvalue(t);
        emit(OP_POP);
        advance();
        t = parse_assign();
    }
    return t;
}

/* ========================================================================
 * ЧАСТЬ 7. ОПЕРАТОРЫ
 * ======================================================================== */

/* Контекст цикла/switch: адреса дырок для break (все ведут на выход) и
 * continue (на проверку условия/шаг). Массивы фиксапов, а не список —
 * дешевле и нагляднее; 32 метки на уровень более чем достаточно. */
struct Loop {
    int brk[32];  int nbrk;
    int conts[32]; int ncont;
    int cont_target;                 /* -1 = continue запрещён (switch)     */
    int is_switch;
    /* switch: значения меток из первого прохода и адреса их тел */
    int sw_nc, sw_j, sw_def;
    int sw_cval[CASE_MAX];
    int sw_isdef[CASE_MAX];
    int sw_jnz[CASE_MAX];
};
static struct Loop g_loops[BRK_MAX];
static int g_nloops;

static struct Loop *push_loop(int is_switch)
{
    if (g_nloops >= BRK_MAX) fatal("вложенность циклов/switch больше %d", BRK_MAX);
    struct Loop *L = &g_loops[g_nloops++];
    L->nbrk = L->ncont = 0;
    L->cont_target = -1;
    L->is_switch = is_switch;
    /* Счётчики switch — С НУЛЯ: по ним индексируют массивы sw_*.
     * sw_def = -1 — «default ещё не встречали» (это адрес, не индекс). */
    L->sw_nc = L->sw_j = 0;
    L->sw_def = -1;
    return L;
}

static void pop_loop(struct Loop *L)
{
    for (int i = 0; i < L->nbrk; i++) fixup(L->brk[i], g_clen);
    for (int i = 0; i < L->ncont; i++) {
        if (L->cont_target < 0) fatal("continue внутри switch");
        fixup(L->conts[i], L->cont_target);
    }
    g_nloops--;
}

static void add_break(void)
{
    if (!g_nloops) fatal("break вне цикла/switch");
    struct Loop *L = &g_loops[g_nloops - 1];
    if (L->nbrk >= 32) fatal("break в одном блоке больше 32 раз");
    L->brk[L->nbrk++] = emit_jmp(OP_JMP);
}

static void add_continue(void)
{
    /* continue ищет БЛИЖАЙШИЙ ЦИКЛ: switch в середине цикла его не глушит */
    for (int i = g_nloops - 1; i >= 0; i--)
        if (!g_loops[i].is_switch) {
            if (g_loops[i].ncont >= 32) fatal("continue в одном блоке больше 32 раз");
            g_loops[i].conts[g_loops[i].ncont++] = emit_jmp(OP_JMP);
            return;
        }
    fatal("continue вне цикла");
}

static int starts_decl(void)
{
    return tok_starts_type() || is_kw(KW_TYPEDEF) || is_kw(KW_STATIC) ||
           is_kw(KW_EXTERN) || is_kw(KW_CONST) || is_kw(KW_VOLATILE);
}

static void parse_block(void)
{
    expect("{");
    g_scope++;
    while (!is_punct("}")) {
        if (g_tok.kind == T_EOF) fatal("незакрытый блок {…}");
        parse_stmt();
    }
    expect("}");
    g_scope--;
    scope_pop();
}

/* switch в ДВА прохода. Первый (по токенам, с откатом лексера) собирает
 * значения case — они обязаны быть константными, как требует C; второй
 * разбирает тело, подставляя адреса тел в накопленные переходы. Так
 * метки можно объявлять после их использования — в любой последовательности. */
static void parse_switch(void)
{
    advance();
    expect("(");
    struct Type *ct = parse_expr();
    rvalue(ct);
    expect(")");
    if (!is_punct("{"))
        fatal("после switch обязателен блок {...} (SIMPLIFIED: без скобок-опасно)");

    struct Loop *L = push_loop(1);

    /* --- проход 1: собрать значения меток ------------------------------- */
    {
        struct LexState s = lex_save();
        advance();                              /* '{' */
        int depth = 1;
        while (depth > 0) {
            if (g_tok.kind == T_EOF) { lex_load(s); fatal("незакрытый switch"); }
            if (is_punct("{")) depth++;
            else if (is_punct("}")) depth--;
            else if (depth == 1 && is_kw(KW_CASE)) {
                advance();
                ce_cond();
                if (L->sw_nc >= CASE_MAX) { lex_load(s); fatal("case-меток больше %d", CASE_MAX); }
                L->sw_cval[L->sw_nc] = g_ce;
                L->sw_isdef[L->sw_nc] = 0;
                L->sw_nc++;
                while (!is_punct(":") && g_tok.kind != T_EOF && !is_punct("}")) advance();
                if (is_punct(":")) advance();
            } else if (depth == 1 && is_kw(KW_DEFAULT)) {
                advance();
                if (is_punct(":")) advance();
                if (L->sw_nc >= CASE_MAX) { lex_load(s); fatal("меток больше %d", CASE_MAX); }
                L->sw_isdef[L->sw_nc] = 1;
                L->sw_nc++;
            } else advance();
        }
        lex_load(s);
    }

    /* --- эмиссия сравнений: значение switch лежит на стеке всё тело ----- */
    for (int i = 0; i < L->sw_nc; i++) {
        if (L->sw_isdef[i]) { L->sw_jnz[i] = -1; continue; }
        emit(OP_DUP);
        emit_op32(OP_PUSH, L->sw_cval[i]);
        emit(OP_EQ);
        L->sw_jnz[i] = emit_jmp(OP_JNZ);
    }
    int jmpdef = emit_jmp(OP_JMP);               /* ни одна метка не совпала */

    /* --- проход 2: тело -------------------------------------------------- */
    expect("{");
    while (!is_punct("}")) {
        if (g_tok.kind == T_EOF) fatal("незакрытый switch");
        if (is_kw(KW_CASE)) {
            if (L->sw_j >= L->sw_nc)
                fatal("case-метка во вложенном блоке не поддерживается (SIMPLIFIED: метки — на верхнем уровне switch)");
            if (!L->sw_isdef[L->sw_j]) fixup(L->sw_jnz[L->sw_j], g_clen);
            else L->sw_def = g_clen;
            L->sw_j++;
            advance();
            ce_cond();                          /* значение уже посчитано в
                                                 * первом проходе — здесь оно
                                                 * нужно только для сдвига   */
            expect(":");
        } else if (is_kw(KW_DEFAULT)) {
            if (L->sw_j >= L->sw_nc || !L->sw_isdef[L->sw_j])
                fatal("default не там, где был в первом проходе");
            L->sw_def = g_clen;
            L->sw_j++;
            advance();
            expect(":");
        } else parse_stmt();
    }
    expect("}");
    fixup(jmpdef, L->sw_def >= 0 ? L->sw_def : g_clen);
    pop_loop(L);                                /* break → сюда (до POP)      */
    emit(OP_POP);                               /* снять значение switch      */
}

static struct Type *parse_stmt(void)
{
    note_line();
    if (is_punct("{")) { parse_block(); return ty_void; }
    if (is_punct(";")) { advance(); return ty_void; }

    if (is_kw(KW_IF)) {
        advance();
        expect("(");
        struct Type *ct = parse_expr();
        rvalue(ct);
        expect(")");
        int jz = emit_jmp(OP_JZ);
        parse_stmt();
        if (is_kw(KW_ELSE)) {
            int jend = emit_jmp(OP_JMP);
            fixup(jz, g_clen);
            advance();
            parse_stmt();
            fixup(jend, g_clen);
        } else fixup(jz, g_clen);
        return ty_void;
    }

    if (is_kw(KW_WHILE)) {
        advance();
        struct Loop *L = push_loop(0);
        int cond = g_clen;
        L->cont_target = cond;
        expect("(");
        struct Type *ct = parse_expr();
        rvalue(ct);
        expect(")");
        int jz = emit_jmp(OP_JZ);
        parse_stmt();
        int jback = emit_jmp(OP_JMP);
        fixup(jback, cond);
        fixup(jz, g_clen);
        pop_loop(L);
        return ty_void;
    }

    if (is_kw(KW_DO)) {
        advance();
        struct Loop *L = push_loop(0);
        int body = g_clen;
        parse_stmt();
        if (!is_kw(KW_WHILE)) fatal("после do-tела ожидалось while");
        advance();
        L->cont_target = g_clen;
        expect("(");
        struct Type *ct = parse_expr();
        rvalue(ct);
        expect(")");
        expect(";");
        int jnz = emit_jmp(OP_JNZ);
        fixup(jnz, body);
        pop_loop(L);
        return ty_void;
    }

    if (is_kw(KW_FOR)) {
        advance();
        expect("(");
        struct Loop *L = push_loop(0);
        g_scope++;                              /* область for-init */
        if (!is_punct(";")) {
            if (starts_decl()) parse_decl();    /* поглотит и ';' */
            else { struct Type *t = parse_expr(); rvalue(t); emit(OP_POP); expect(";"); }
        } else advance();
        int cond = g_clen;
        int jz = -1;
        if (!is_punct(";")) {
            struct Type *ct = parse_expr();
            rvalue(ct);
            jz = emit_jmp(OP_JZ);
        }
        expect(";");
        /* Грамматика: for ( init ; cond ; step ) тело. Шаг лежит ВНУТРИ
         * скобок, тело — ПОСЛЕ них. Сохраняем позицию шага, пропускаем
         * шаг до самой ')', съедаем её, разбираем тело (код выдаётся
         * сразу), а потом возвращаемся к шагу и разбираем его. */
        struct LexState step = lex_save();      /* первый токен шага         */
        int depth = 0;
        for (;;) {                              /* пропуск шага до ')'       */
            if (g_tok.kind == T_EOF) fatal("незакрытый for: не хватает ')'");
            if (is_punct("(") || is_punct("[") || is_punct("{")) depth++;
            else if (is_punct(")")) { if (depth == 0) break; depth--; }
            else if (is_punct("]") || is_punct("}")) {
                if (depth == 0) fatal("незакрытый for: лишняя скобка");
                depth--;
            }
            advance();
        }
        advance();                              /* съести ')' — дальше тело  */
        parse_stmt();                           /* тело                      */
        /* Лексер после тела стоит за ним — запоминаем это место: после
         * разбора шага (с откатом к нему) продолжим именно ОТТУДА,
         * иначе тело разобралось бы второй раз (старый баг «for +4»). */
        struct LexState after = lex_save();
        int stepat = g_clen;
        L->cont_target = stepat;
        lex_load(step);                         /* вернулись к началу шага   */
        if (!is_punct(")")) {
            struct Type *t = parse_expr();
            rvalue(t);
            emit(OP_POP);
        }
        expect(")");
        lex_load(after);                        /* идём дальше по исходнику  */
        int jback = emit_jmp(OP_JMP);
        fixup(jback, cond);
        if (jz >= 0) fixup(jz, g_clen);
        pop_loop(L);
        g_scope--;
        scope_pop();
        return ty_void;
    }

    if (is_kw(KW_SWITCH)) { parse_switch(); return ty_void; }

    if (is_kw(KW_CASE) || is_kw(KW_DEFAULT)) {
        if (!g_nloops || !g_loops[g_nloops - 1].is_switch)
            fatal("%s вне switch", is_kw(KW_CASE) ? "case" : "default");
        struct Loop *L = &g_loops[g_nloops - 1];
        int is_def = is_kw(KW_DEFAULT);
        if (L->sw_j >= L->sw_nc ||
            L->sw_isdef[L->sw_j] != is_def)
            fatal("%s не там, где ожидалось (или во вложенном блоке — SIMPLIFIED)",
                  is_def ? "default" : "case");
        if (!is_def) fixup(L->sw_jnz[L->sw_j], g_clen);
        else L->sw_def = g_clen;
        L->sw_j++;
        advance();
        ce_cond();                              /* см. комментарий в switch  */
        expect(":");
        return ty_void;
    }

    if (is_kw(KW_BREAK))   { advance(); expect(";"); add_break();    return ty_void; }
    if (is_kw(KW_CONTINUE)){ advance(); expect(";"); add_continue(); return ty_void; }
    if (is_kw(KW_GOTO))    { fatal("goto не поддерживается (SIMPLIFIED: без него всё управление выражается циклами)"); }

    if (is_kw(KW_RETURN)) {
        advance();
        struct Type *ret = g_curfunc ? g_curfunc->ty->base : ty_void;
        if (is_punct(";")) {
            emit_op32(OP_PUSH, 0);
            emit(OP_RET);
            advance();
            return ty_void;
        }
        if (ret->kind == TY_STRUCT || ret->kind == TY_UNION) {
            /* Сначала адрес буфера возврата (он должен лежать ПОД источником),
             * потом само выражение — и блочное копирование. */
            emit_op32(OP_LOCAL, g_ret_slot);
            emit(OP_LD);
            struct Type *t = parse_expr();
            rvalue(t);
            emit_op32(OP_COPY, ret->size);
            emit(OP_RET);
            expect(";");
            return ty_void;
        }
        struct Type *t = parse_expr();
        rvalue(t);
        if (ret->kind == TY_CHAR) emit_char_conv(ret->uns);
        emit(OP_RET);
        expect(";");
        return ty_void;
    }

    if (starts_decl()) { parse_decl(); return ty_void; }

    struct Type *t = parse_expr();
    rvalue(t);
    emit(OP_POP);
    expect(";");
    return ty_void;
}

/* --- верхний уровень -------------------------------------------------------- */
/* g_repl объявлен вверху (терминал REPL): 1 = печатаем значение выражения */

/* Одна «единица» разбора файла или строки REPL. Возвращает 1, если это
 * было выражение (REPL печатает его значение). */
static int parse_top(void)
{
    if (starts_decl()) { parse_decl(); return 0; }
    if (g_tok.kind == T_EOF) return 0;
    /* оператор целиком (цикл, условие, блок) — в файле это расширение
     * «скриптового» верхнего уровня, в REPL оно и есть главное применение */
    if (is_punct("{") || is_kw(KW_IF) || is_kw(KW_WHILE) || is_kw(KW_DO) ||
        is_kw(KW_FOR) || is_kw(KW_SWITCH) || is_kw(KW_RETURN) || is_kw(KW_BREAK) ||
        is_kw(KW_CONTINUE) || is_kw(KW_CASE) || is_kw(KW_DEFAULT)) {
        parse_stmt();
        return 0;
    }
    struct Type *t = parse_expr();
    rvalue(t);
    if (g_repl && t->kind != TY_VOID) {
        int kind = (t->kind == TY_PTR && t->base->kind == TY_CHAR) ? 1 :
                   (t->kind == TY_CHAR) ? 2 : 0;
        emit_op32(OP_PRINT, kind);
        if (is_punct(";")) advance();        /* точка с запятой не мешает */
        else if (g_tok.kind != T_EOF)
            fatal("лишнее после выражения: '%s'", g_tok.text);
        return 1;
    }
    emit(OP_POP);
    expect(";");
    return 0;
}

/* ========================================================================
 * ЧАСТЬ 8. VM — СТЕКОВАЯ МАШИНА
 * ======================================================================== */

/* Кадры вызовов держатся ЗДЕСЬ (в статике интерпретатора), а не в стеке
 * процесса: глубина рекурсии ИНТЕПРЕТИРУЕМОГО кода ограничена только
 * ареной mem[], а не 16-КиБ стеком ядра. VM-цикл вообще не рекурсирует —
 * это и было главным архитектурным обоснованием однопроходного парсера. */
static int run(volatile int start)
{
    static int32_t vs[VM_STACK];
    static struct { int ret; int32_t fp; int32_t ftop; } cs[CALL_MAX + 2];
    int sp = 0, csp = 0;
    /* volatile: longjmp из rfatal вернётся сюда, и gcc иначе пугается
     * «испорченных» переменных (флаг -Wclobbered из -Wextra). */
    int32_t volatile fp = 0, ftop = FRAME_TOP;
    int ip = start;

    g_in_vm = 1;
    int j = cc_setjmp(g_vm_jmp);
    if (j) { g_in_vm = 0; return j; }         /* rfatal: сообщение напечатано */

    cs[0].ret = -1; cs[0].fp = 0; cs[0].ftop = FRAME_TOP;   /* «главный» кадр */
    csp = 1;

#define RD32() (ip += 4, (int32_t)((uint32_t)g_code[ip-4] | ((uint32_t)g_code[ip-3] << 8) | \
                                   ((uint32_t)g_code[ip-2] << 16) | ((uint32_t)g_code[ip-1] << 24)))
#define PUSH(v) do { int32_t _pv = (int32_t)(v); if (sp >= VM_STACK) rfatal("переполнение стека значений VM (%d слотов)", VM_STACK); vs[sp++] = _pv; } while (0)
#define POP()   (sp <= 0 ? (rfatal("стек значений пуст — нарушен баланс VM"), (int32_t)0) \
                         : vs[--sp])
#define CALL_TO(t) do { \
        if (csp >= CALL_MAX) rfatal("глубина вызовов больше %d", CALL_MAX); \
        cs[csp].ret = ip; cs[csp].fp = fp; cs[csp].ftop = ftop; csp++; \
        ip = (int)(t); } while (0)

    for (;;) {
        int op = g_code[ip++];
        switch (op) {
        case OP_HALT:
            g_in_vm = 0;
            return sp > 0 ? (int)vs[sp - 1] : 0;

        case OP_PUSH:  PUSH(RD32()); break;
        case OP_POP:   (void)POP(); break;
        case OP_DUP:
            if (sp <= 0) rfatal("DUP на пустом стеке");
            PUSH(vs[sp - 1]);
            break;

        case OP_ADD: { int32_t b = POP(), a = POP(); PUSH(a + b); break; }
        case OP_SUB: { int32_t b = POP(), a = POP(); PUSH(a - b); break; }
        case OP_MUL: { int32_t b = POP(), a = POP(); PUSH(a * b); break; }
        case OP_DIV: {
            int32_t b = POP(), a = POP();
            if (b == 0) rfatal("деление на ноль");
            PUSH(a / b);
            break;
        }
        case OP_MOD: {
            int32_t b = POP(), a = POP();
            if (b == 0) rfatal("остаток от деления на ноль");
            PUSH(a % b);
            break;
        }
        case OP_NEG:  { int32_t a = POP(); PUSH(-a); break; }
        case OP_AND:  { int32_t b = POP(), a = POP(); PUSH(a & b); break; }
        case OP_OR:   { int32_t b = POP(), a = POP(); PUSH(a | b); break; }
        case OP_XOR:  { int32_t b = POP(), a = POP(); PUSH(a ^ b); break; }
        case OP_NOT:  { int32_t a = POP(); PUSH(~a); break; }
        case OP_SHL:  { int32_t b = POP(), a = POP(); PUSH(b >= 32 ? 0 : a << b); break; }
        case OP_SHR:  { int32_t b = POP(), a = POP(); PUSH(b >= 32 ? (a < 0 ? -1 : 0) : a >> b); break; }
        case OP_EQ:   { int32_t b = POP(), a = POP(); PUSH(a == b); break; }
        case OP_NE:   { int32_t b = POP(), a = POP(); PUSH(a != b); break; }
        case OP_LT:   { int32_t b = POP(), a = POP(); PUSH(a < b); break; }
        case OP_LE:   { int32_t b = POP(), a = POP(); PUSH(a <= b); break; }
        case OP_GT:   { int32_t b = POP(), a = POP(); PUSH(a > b); break; }
        case OP_GE:   { int32_t b = POP(), a = POP(); PUSH(a >= b); break; }
        case OP_LNOT: { int32_t a = POP(); PUSH(!a); break; }

        case OP_JMP:  ip = RD32(); break;
        case OP_JZ:   { int32_t t = RD32(), v = POP(); if (!v) ip = t; break; }
        case OP_JNZ:  { int32_t t = RD32(), v = POP(); if (v) ip = t; break; }

        case OP_LD:   { int32_t a = POP(); PUSH(ld32(a)); break; }
        case OP_LDB:  { int32_t a = POP(); PUSH(ldb(a, 0)); break; }
        case OP_LDBU: { int32_t a = POP(); PUSH(ldb(a, 1)); break; }
        case OP_ST:   { int32_t v = POP(), a = POP(); st32(a, v); PUSH(v); break; }
        case OP_STB:  { int32_t v = POP(), a = POP(); stb(a, v); PUSH(v); break; }
        case OP_COPY: {                       /* присваивание структуры      */
            int32_t n = RD32(), src = POP(), dst = POP();
            chk(src, n, "копирование структуры: источник");
            chk(dst, n, "копирование структуры: назначение");
            memmove(mem + dst, mem + src, (size_t)n);
            PUSH(dst);
            break;
        }

        case OP_STL:  { int32_t off = RD32(), v = POP(); st32(fp + off, v); break; }
        case OP_COPYL: {                      /* структурный параметр       */
            int32_t w = RD32();
            int32_t off = w & 0xFFFF, n = (w >> 16) & 0xFFFF;
            int32_t src = POP();
            chk(src, n, "структурный параметр: источник");
            chk(fp + off, n, "структурный параметр: кадр");
            memmove(mem + fp + off, mem + src, (size_t)n);
            break;
        }
        case OP_LOCAL: { int32_t off = RD32(); PUSH(fp + off); break; }
        case OP_ENTER: {
            int32_t sz = RD32();
            fp = ftop - sz;
            ftop = fp;
            if (fp < HEAP_HI)
                rfatal("переполнение стека функций: рекурсия глубже %d кадров",
                       (FRAME_TOP - HEAP_HI) / 64);
            break;
        }
        case OP_RET: {
            int32_t v = POP();
            csp--;
            if (csp <= 0 || cs[csp].ret < 0) { g_in_vm = 0; return (int)v; }
            ip = cs[csp].ret; fp = cs[csp].fp; ftop = cs[csp].ftop;
            PUSH(v);                           /* возвращаемое значение      */
            break;
        }
        case OP_CALL:  { int32_t t = RD32(); CALL_TO(t); break; }
        case OP_CALLI: {                       /* через указатель на функцию */
            int32_t w = RD32();
            int32_t n = w & 0xFFFF;            /* аргументов                */
            int32_t h = (w >> 16) & 1;         /* + скрытый указатель возврата */
            if (sp < n + h + 1) rfatal("стек пуст при непрямом вызове");
            /* цель лежит ПОД аргументами: сначала запоминаем её, потом
             * сдвигаем всё остальное вниз (пролог callee само снимет) */
            int32_t t = vs[sp - n - h - 1];
            for (int32_t i = 0; i < n + h; i++)
                vs[sp - n - h - 1 + i] = vs[sp - n - h + i];
            sp--;                              /* цель израсходована        */
            CALL_TO(t);
            break;
        }
        case OP_CALLN: {                       /* встроенная функция         */
            int32_t w = RD32();
            int nidx = w & 0xFF, nargs = (int)((w >> 8) & 0xFFFF);
            int32_t a[16];
            if (nargs > 16) rfatal("слишком много аргументов встроенной функции");
            for (int i = nargs - 1; i >= 0; i--) a[i] = POP();
            CC_OUT_FLUSH();                    /* вывод libc не должен обогнать */
            PUSH(NATIVES[nidx].fn(&NATIVES[nidx], a, nargs));
            break;
        }

        case OP_PRINT: {                       /* результат строки REPL      */
            int32_t kind = RD32();
            int32_t v = POP();
            if (kind == 1) {                   /* char* — печать строки      */
                chk(v, 1, "печать строки");
                int len = 0;
                while (v + len < MEM_SIZE && mem[v + len] && len < 4096) len++;
                write(1, (const char *)mem + v, (size_t)len);
                write(1, "\n", 1);
            } else if (kind == 2) {            /* char — один символ         */
                char c = (char)v;
                write(1, &c, 1);
                write(1, "\n", 1);
            } else {
                char out[16], digits[12];
                int n = 0, m = 0;
                unsigned u;
                if (v < 0) { out[n++] = '-'; u = (unsigned)-(v + 1) + 1u; }
                else u = (unsigned)v;
                do { digits[m++] = (char)('0' + u % 10); u /= 10; } while (u);
                while (m) out[n++] = digits[--m];
                write(1, out, (size_t)n);
                write(1, "\n", 1);
            }
            break;
        }

        default:
            rfatal("неизвестный опкод %d (адрес %d)", op, ip - 1);
        }
    }
#undef RD32
#undef PUSH
#undef POP
#undef CALL_TO
}

/* ========================================================================
 * ЧАСТЬ 9. ЗАПУСК: ФАЙЛ И REPL
 * ======================================================================== */

/* Снимок состояния компилятора: в REPL опечатка в строке не должна
 * оставлять за собой ни байткода, ни символов, ни занятой арены. */
struct Snap {
    int    clen, nfix, nlines, nsyms, frame, scope;
    int    nameused, fnfix, nfieldpool, ntypes, nloops;
    int32_t perm;
};

static struct Snap snap_take(void)
{
    struct Snap s;
    s.clen = g_clen; s.nfix = g_nfix; s.nlines = g_nlines; s.nsyms = g_nsyms;
    s.frame = g_frame_used; s.scope = g_scope; s.nameused = g_nameused;
    s.fnfix = g_nfnfix; s.perm = perm_top; s.nfieldpool = g_nfieldpool;
    s.ntypes = g_ntypes; s.nloops = g_nloops;
    return s;
}

static void snap_restore(struct Snap s)
{
    g_clen = s.clen; g_nfix = s.nfix; g_nlines = s.nlines; g_nsyms = s.nsyms;
    g_frame_used = s.frame; g_scope = s.scope; g_nameused = s.nameused;
    g_nfnfix = s.fnfix; perm_top = s.perm; g_nfieldpool = s.nfieldpool;
    g_ntypes = s.ntypes; g_nloops = s.nloops;
}

static void lex_source(const char *src)
{
    g_src = src;
    g_sp = src;
    g_line = 1;
    lex_next();
}

static void err_text(const char *s)
{
    write(2, s, strlen(s));
}

/* Чтение строки REPL: скобки считаются вне строк и однострочных
 * комментариев — открытая фигурка продолжает ввод на следующей строке. */
static int read_line(char *buf, int cap)
{
    int n = 0, c, got = 0;
    /* Читаем ровно одну строку. Разбор кавычек/комментариев/скобок —
     * забота лексера и цикла продолжений в repl(): здесь нельзя «проверять
     * следующий символ», иначе x/3 превращался в «x/» (съеденная тройка). */
    while ((c = getchar()) != EOF && c >= 0) {
        got = 1;
        if (c == '\n') break;
        if (n < cap - 1) buf[n++] = (char)c;
    }
    if (!got) return 0;
    buf[n] = 0;
    return 1;
}

static int repl(void)
{
    static char line[1024];
    static char big[8192];
    g_repl = 1;
    g_file = "<repl>";
    lex_source("");
#ifndef CC_HOST
    /* Шелл держит терминал в raw-режиме (эхо и монтаж строки — его
     * собственные, §13), а REPL — обычная построчная консоль. Переключаем
     * ICANON|ECHO на время сеанса; прежнее состояние вернёт repl_tty_restore
     * перед каждым выходом — иначе шелл после cc остался бы в чужом режиме. */
    if (ioctl(0, TCGETS, &g_tty_old) == 0) {
        struct termios t = g_tty_old;
        t.c_lflag |= ICANON | ECHO;
        if (ioctl(0, TCSETS, &t) == 0) g_tty_saved = 1;
    }
#endif
    printf("RedCatCC — интерпретатор C для RedCatOS (SIMPLIFIED, см. docs §15).\n"
           "Встроенные: printf/puts/putchar/getchar/exit/malloc/free/strlen/…\n"
           "Выход: exit(), пустая строка или Ctrl-C.\n");
    flush();
    for (;;) {
        printf("cc> ");
        flush();
        if (!read_line(line, (int)sizeof(line))) { write(1, "\n", 1); break; }
        int len = (int)strlen(line);
        while (len > 0 && (line[len-1] == ' ' || line[len-1] == '\t' || line[len-1] == '\r')) line[--len] = 0;
        if (len == 0) break;                   /* пустая строка = выход      */
        /* продолжение многострочного ввода ({…} на несколько строк) */
        int total = 0;
        for (;;) {
            if (total + len + 2 >= (int)sizeof(big)) { err_text("cc: строка длиннее 8 КиБ\n"); break; }
            memcpy(big + total, line, (size_t)len);
            total += len;
            big[total++] = '\n';
            big[total] = 0;
            /* хвост: если скобки не закрыты — читаем ещё */
            int depth = 0, in_str = 0, in_chr = 0, esc = 0;
            for (int i = 0; i < total; i++) {
                char ch = big[i];
                if (esc) { esc = 0; continue; }
                if (in_str) { if (ch == '\\') esc = 1; else if (ch == '"') in_str = 0; continue; }
                if (in_chr) { if (ch == '\\') esc = 1; else if (ch == '\'') in_chr = 0; continue; }
                if (ch == '"') in_str = 1;
                else if (ch == '\'') in_chr = 1;
                else if (ch == '{' || ch == '(' || ch == '[') depth++;
                else if (ch == '}' || ch == ')' || ch == ']') { if (depth > 0) depth--; }
                else if (ch == '/' && i + 1 < total && big[i+1] == '/')
                    while (i < total && big[i] != '\n') i++;
            }
            if (depth <= 0) break;
            printf(".... ");
            flush();
            if (!read_line(line, (int)sizeof(line))) break;
            len = (int)strlen(line);
        }

        struct Snap s = snap_take();
        int start = g_clen;
        int enter_at = emit_op(OP_ENTER);
        emit32(0);
        g_frame_used = 0;                      /* кадр этой строки            */
        g_in_vm = 0;
        int j = cc_setjmp(g_parse_jmp);
        if (j) { snap_restore(s); continue; }   /* сообщение уже напечатано   */
        lex_source(big);
        /* Одна строка REPL — сколько угодно операторов/выражений: так
         * «a=1; b=2;» работает как в настоящей консоли. */
        while (g_tok.kind != T_EOF) parse_top();
        patch32(enter_at, g_frame_used);
        fixups_apply();
        fnfix_check_remaining();
        emit(OP_HALT);
        run(start);
    }
    repl_tty_restore();                 /* вернуть терминал шеллу          */
    printf("пока!\n");
    flush();
    return 0;
}

static int run_file(const char *path, volatile int argc, char **argv)
{
    static char src[SRC_MAX];
    int fd = open(path, O_RDONLY, 0);
    if (fd < 0) {
        err_text("cc: не удалось открыть ");
        err_text(path);
        err_text("\n");
        return 1;
    }
    int n = 0, r;
    while (n < SRC_MAX - 1 && (r = read(fd, src + n, (size_t)(SRC_MAX - 1 - n))) > 0)
        n += r;
    close(fd);
    if (n >= SRC_MAX - 1) {
        err_text("cc: файл больше 96 КиБ — это предел интерпретатора\n");
        return 1;
    }
    src[n] = 0;

    g_file = path;
    g_repl = 0;
    lex_source(src);

    int enter_at = emit_op(OP_ENTER);          /* общий кадр верхнего уровня */
    emit32(0);
    g_frame_used = 0;

    g_in_vm = 0;
    if (cc_setjmp(g_parse_jmp)) return 2;      /* сообщение уже напечатано   */
    while (g_tok.kind != T_EOF) parse_top();
    patch32(enter_at, g_frame_used);
    fixups_apply();
    fnfix_check_remaining();

    /* argv в постоянный регион: [ptr…, NULL] — как ждали бы от libc */
    int32_t argv_addr = 0;
    if (argc > 0) {
        if (argc > 32) argc = 32;
        int32_t *arr;
        int32_t base = perm_alloc((int32_t)(4 * (argc + 1)));
        arr = (int32_t *)(void *)(mem + base);
        for (int i = 0; i < argc; i++) {
            int len = (int)strlen(argv[i]) + 1;
            int32_t a = perm_alloc(len);
            memcpy(mem + a, argv[i], (size_t)len);
            arr[i] = a;
        }
        arr[argc] = 0;
        argv_addr = base;
    }

    struct Sym *m = sym_find("main");
    if (m && m->kind == SYM_FUNC && m->defined) {
        if (m->ty->nparams > 2) {
            err_text("cc: main принимает не больше двух аргументов (argc, argv)\n");
            return 2;
        }
        if (m->ty->nparams >= 1) emit_op32(OP_PUSH, argc);
        if (m->ty->nparams >= 2) emit_op32(OP_PUSH, argv_addr);
        emit_op32(OP_CALL, m->code);
    }
    emit(OP_HALT);
    return run(0);
}

int main(int argc, char **argv)
{
    types_init();                           /* примитивные типы            */
    heap_init();                             /* куча malloc/free — с нуля   */
    if (argc < 2) return repl();
    /* Интерпретируемая программа получает argv по-общесистемному:
     * argv[0] — имя файла (как «имя программы»), дальше — её аргументы. */
    return run_file(argv[1], argc - 1, argv + 1);
}

#ifndef CC_HOST
/* --- гостевой setjmp/longjmp ----------------------------------------------
 * libc их не даёт, а без них REPL не переживёт опечатку: longjmp обязан
 * восстановить callee-saved регистры и стек ТОЙ функции, что звала setjmp.
 * jmp_buf хранит ровно это: ebx/esi/edi/ebp, esp «с учётом return address»
 * и сам return address (см. cc_jmp_buf в шапке файла). Обе функции —
 * чистый asm: любая C-обёртка сломала бы раскладку стека, от которой
 * зависит сохранённый esp. Возврат — обычный jmp *ecx, без сигналов. */
__asm__(
".global cc_setjmp\n"
"cc_setjmp:\n"
"    movl 4(%esp), %eax\n"       /* eax = env                              */
"    movl %ebx, 0(%eax)\n"
"    movl %esi, 4(%eax)\n"
"    movl %edi, 8(%eax)\n"
"    movl %ebp, 12(%eax)\n"
"    leal 4(%esp), %ecx\n"       /* esp вызывающего ДО call                  */
"    movl %ecx, 16(%eax)\n"
"    movl (%esp), %edx\n"        /* возвратный адрес                        */
"    movl %edx, 20(%eax)\n"
"    xorl %eax, %eax\n"
"    ret\n"
".global cc_longjmp\n"
"cc_longjmp:\n"
"    movl 4(%esp), %edx\n"       /* edx = env                               */
"    movl 8(%esp), %eax\n"       /* eax = val                               */
"    testl %eax, %eax\n"         /* longjmp(buf, 0) обязан вернуть 1        */
"    jnz 1f\n"
"    movl $1, %eax\n"
"1:\n"
"    movl 0(%edx), %ebx\n"
"    movl 4(%edx), %esi\n"
"    movl 8(%edx), %edi\n"
"    movl 12(%edx), %ebp\n"
"    movl 16(%edx), %esp\n"
"    movl 20(%edx), %ecx\n"
"    jmp *%ecx\n"
);
#endif
