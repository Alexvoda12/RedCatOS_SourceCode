/* sysupdate.c — автообновление RedCatOS из репозитория (Этап 16).
 *
 * ЗАЧЕМ. У системы появился первый по-настоящему дистрибутивный сценарий:
 * «образ устал — дайте системе обновиться самой». Канал к этому моменту
 * уже был собран целиком: curl с TLS и проверкой сертификата (Этап 13),
 * sha256 в libc (Этап 13.14), запись в SFS с диска (Этап 10). Не хватало
 * только склейки — и вот она: три вида файлов в репозитории и одна
 * команда здесь.
 *
 * ПРОТОКОЛ ОБНОВЛЕНИЯ (docs §16) — репозиторий кладёт в свой корень:
 *
 *   VERSION     строка версии дистрибутива, например "16";
 *   MANIFEST    по строке на файл: "<sha256> <размер> <путь>";
 *   files/...   сами файлы, пути повторяют корень ФС гостя
 *               (files/bin/sh -> в госте это /bin/sh);
 *   REMOVE      (Этап 26, опционален) по строке на путь, который пакет
 *               просит УДАЛИТЬ — так из установленных ОС уходят команды,
 *               выведенные из дистрибутива.
 *
 * АЛГОРИТМ:
 *   1. читаем /etc/version (своя версия) и VERSION из репозитория;
 *   2. качаем MANIFEST ВСЕГДА, даже когда версии совпали: без сверки
 *      хэшей «актуальна» — всего лишь предположение (§18.5); тут же —
 *      REMOVE (Этап 26, опционален): у репозиториев постарше файла нет,
 *      и это норма — список просто пуст;
 *   3. сравниваем хэши ВСЕХ файлов и отбираем только те, что отличаются
 *      (или отсутствуют локально); REMOVE даёт второй список — пути,
 *      которые существуют локально, а удаляться должны;
 *   4. вердикт со своим списком и планом удаления; в --check всё
 *      заканчивается здесь — ни одного письма на диск;
 *   5. отобранные скачиваем во ВРЕМЕННЫЙ каталог /update.tmp и у каждого
 *      сверяем sha256 и размер: битый кусок обрывает обновление ДО
 *      того, как записан хоть один целевой файл;
 *   6. только после успешной проверки ВСЕХ скачанных — копируем по местам;
 *   7. (Этап 25) если в пакете был boot/kernel.bin — зовём kupdate():
 *      ядро само пишет образ в загрузочную область и сверяет записанное
 *      чтением обратно (kernel/proc/syscall.c: sys_kupdate);
 *   8. (Этап 26) удаляем пути из REMOVE — ПОСЛЕ файлов И ядра: прерывание
 *      оставляет лишний файл на диске, и следующий запуск доделает
 *      (тот же принцип самопочинки, что у /etc/version). После ядра —
 *      потому что сбой unlink'а не должен лишать систему применения
 *      ядра: файлы стоят, ядро применено, а nremove>0 на повторе сам
 *      заведёт вердикт и удаление доделается.
 *
 * Почему копированием, а не rename'ом: rename в SFS действует в пределах
 * одного раздела, и привязка стейджинга к нему только мешала бы. Копия
 * в СУЩЕСТВУЮЩИЙ файл открывает inode заново с O_TRUNC: блоки
 * освобождаются, но inode и его mode остаются прежними (§12.19) —
 * setuid у /bin/su и /bin/rudo переживает обновление.
 *
 * ЧЕСТНЫЕ УПРОЩЕНИЯ:
 *   · ЯДРО ОБНОВЛЯЕТСЯ, ЗАГРУЗЧИК — НЕТ (Этап 25): boot.bin/stage2.bin
 *     по-прежнему живут только в образе — их перезапись без резервной
 *     копии ещё опаснее ядра, и канал за них не отвечает. Ядро же
 *     обновляется «самописью»: после установки файлов kupdate() пишет
 *     образ на LBA 17+18 (порядок: тело → сверка → заголовок последним).
 *     Компромисс честный: обрыв питания посреди ПЕРЕЗАПИСИ ядра оставит
 *     на диске битый образ (полноценный откат — A/B-слоты, отдельный
 *     Этап); лекарство — пересборка ISO, как раньше;
 *   · «конфликтов» нет: файлы не сливаются, а заменяются целиком —
 *     в духе дистрибутива, где изменяемые пользователям конфиги
 *     защищены отдельно (см. ниже), а не слиянием;
 *   · транзакционность честная, но хрупкая по своей природе: если
 *     электричество выключится посреди последовательной копии, часть
 *     файлов станет новой, часть останется старой. Лекарство — то же,
 *     что у всех: повторить `sysupdate`, манифест доведёт остатки.
 *
 * ЧТО ОБНОВЛЯТЬСЯ НИКОГДА НЕ БУДЕТ. Защита стоит в двух местах — и в
 * mkupdate.py (сборщик пакета), и здесь, — потому что репозиторий чужой
 * и доверять ему нельзя:
 *   · etc/update.conf — иначе система потеряла бы адрес СВОЕГО
 *     репозитория: конфиг, который обновляет сам себя, приковывает
 *     систему к тому, кто его прислал;
 *   · etc/passwd, etc/shadow, etc/rudoers — учётки создаёт не пакет,
 *     а пользователь (§12.19), и обновление не имеет права их трогать.
 *
 * РЕЖИМЫ:
 *   sysupdate            проверка + установка (так вызван из /etc/rc);
 *   sysupdate --check    только проверка: VERSION + MANIFEST + сравнение
 *                        хэшей и список «что бы обновилось»; ни одной
 *                        записи на диск (работает даже на read-only CD);
 *   sysupdate --boot     как без флагов, но с воротами: при "auto no" в
 *                        /etc/update.conf печатает одну строку и выходит.
 *
 * КОДЫ ВЫХОДА: 0 — актуально или обновлено; 1 — нет конфига/неправильный
 *   вызов; 2 — нет связи (curl упал); 3 — VERSION/MANIFEST битые;
 *   4 — хэш скачанного не сошёлся; 5 — не смог записать (нет прав/места);
 *   6 — файлы обновлены, но ядро не применилось (kupdate: диск/размер —
 *       повторите sysupdate, повтор безопасен);
 *   7 — файлы обновлены и ядро применено, но удалить путь из REMOVE не
 *       удалось (unlink: прав/места — повторите sysupdate, повтор
 *       безопасен: файл из REMOVE сверяется при каждом запуске).
 *
 * Читать сверху вниз: конфиг → скачивание → манифест → сравнение →
 * установка. Каждый блок отвечает на свой вопрос «почему так?».
 *
 * Этап 26 добавил REMOVE — опциональный список путей, которые пакет
 * просит УДАЛИТЬ (например, команды, вышедшие из дистрибутива). Раньше
 * канал умел только добавлять и заменять: MANIFEST перечисляет, что
 * должно быть, а про «лишние» локальные файлы молчит — и установленная
 * ОС таскала бы их за собой вечно. REMOVE закрывает эту дыру тем же
 * приёмом, что и сверка хэшей: файл из REMOVE, который СУЩЕСТВУЕТ
 * локально, — это расхождение, его чинит (удаляет) любой запуск,
 * даже при равных версиях. Подробности и лимиты — docs §16.10.
 */
#include "stdio.h"
#include "stdlib.h"
#include "string.h"
#include "syscall.h"
#include "sha256.h"      /* сверка скачанного: тот же хэш, что в манифесте */
#include "stat.h"        /* REMOVE (Этап 26): stat + S_ISREG — удалять только
                         * обычные файлы, каталоги и устройства пропускаем  */

/* --- пути и лимиты ------------------------------------------------------- */
#define CFG_PATH      "/etc/update.conf"
#define VER_PATH      "/etc/version"
#define STAGE_DIR     "/update.tmp"    /* стейджинг установки (в корне SFS) */
#define CURL          "/bin/curl"      /* весь транспорт — через него       */
#define KUP_MANIFEST  "boot/kernel.bin" /* образ ядра в манифесте (Этап 25) */
#define KUP_DIR       "/boot"          /* его каталог; на старых установках
                                        * может отсутствовать — создадим    */

#define VER_MAX         64             /* строка версии целиком            */
#define CFG_MAX       2048             /* /etc/update.conf целиком         */
#define REPO_MAX      200              /* базовый адрес репозитория        */
#define URL_MAX       420              /* repo + "/files/" + путь          */
#define MANIFEST_MAX  96               /* файлов в MANIFEST                */
#define REMOVE_MAX    32               /* путей в REMOVE (Этап 26): удаление
                                        * — единичные выпадения из
                                        * дистрибутива, а не поток; за
                                        * пределом — честный отказ        */
#define PATH_LEN      128              /* путь файла в манифесте           */
#define MANIFEST_BUF  32768            /* MANIFEST целиком (через пайп)    */
#define REMOVE_BUF    4096             /* REMOVE целиком (пути короткие)   */
#define IO_BUF        4096             /* копирование и хэширование        */

/* Таймауты в секундах — передаются в curl как -m: дедлайн считает сам
 * curl по /proc/uptime (опция Этапа 16), здесь мы только назначаем
 * разумные значения: метаданные крошечные, файлы — до 100 КиБ. */
#define T_META        15             /* HTTPS-рукопожатие к GitHub через
                                      * VirtualBox NAT мерялось в ~6 с —
                                      * старые 8 с уходили в ложные
                                      * таймауты на тесных связках     */
#define T_FILE        60

/* --- состояние ------------------------------------------------------------ */
static char g_repo[REPO_MAX + 1];      /* базовый адрес из конфига         */
static int  g_auto;                    /* "auto yes" — проверка при загрузке */
static int  g_boot;                    /* запущены из rc (--boot)          */
static int  g_check;                   /* --check: ничего не ставить       */

/* Манифест: одна строка файла — один статический слот. Строки, начинающиеся
 * с '#', и пустые пропускаются — формат тот же, что у /etc/resolv.conf. */
static struct {
    char sha[65];                      /* 64 hex-символа + NUL            */
    long size;                         /* ожидаемый размер в байтах        */
    char path[PATH_LEN];               /* путь БЕЗ ведущего слэша          */
} g_man[MANIFEST_MAX];
static int g_nman;

/* REMOVE (Этап 26): пути, которые пакет просит удалить. Формат — по строке
 * на пути, как в MANIFEST, но без хэшей: удалять нечего сверять, файл
 * просто исчезает. Пустой список — норма (репозиторий без REMOVE или
 * удалять нечего), поэтому пустой буфер — не ошибка. */
static char g_rem[REMOVE_MAX][PATH_LEN];
static int g_nrem;

/* Пути, которые не обновляются никогда (см. шапку). Один массив — одна
 * правда: и для решения «скачивать ли», и для сообщений. */
static const char *g_forbidden[] = {
    "etc/update.conf", "etc/passwd", "etc/shadow", "etc/rudoers"
};

/* --- мелкие помощники ----------------------------------------------------- */

/* Обрезать пробельные концы строки на месте (лишнее пишем NUL). */
static char *trim(char *s)
{
    char *e;

    while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n')
        s++;
    e = s + strlen(s);
    while (e > s && (e[-1] == ' ' || e[-1] == '\t' ||
                     e[-1] == '\r' || e[-1] == '\n'))
        *--e = 0;
    return s;
}

/* В libc НЕТ sprintf/snprintf (шапка stdio.h) — а сборки строк здесь
 * нужны тривиальные: имя файла по индексу, путь с префиксом. Вместо
 * второго форматтера в системе (cc.c уже держит свой) — два цикла на
 * четыре строки: ap_str дописывает строку и возвращает «новый конец»,
 * ap_num — то же для десятичного числа. */
static char *ap_str(char *w, const char *s)
{
    while (*s)
        *w++ = *s++;
    *w = 0;
    return w;
}

static char *ap_num(char *w, int v)
{
    char tmp[12];
    int n = 0;

    do {                               /* отрицательных у нас не бывает */
        tmp[n++] = (char)('0' + v % 10);
        v /= 10;
    } while (v > 0 && n < (int)sizeof(tmp));
    while (n > 0)
        *w++ = tmp[--n];
    *w = 0;
    return w;
}

/* Путь запрещён к обновлению? (защита второго эшелона, см. шапку) */
static int is_forbidden(const char *path)
{
    int n = (int)(sizeof(g_forbidden) / sizeof(*g_forbidden));

    for (int i = 0; i < n; i++)
        if (strcmp(path, g_forbidden[i]) == 0)
            return 1;
    return 0;
}

/* Общий здравый смысл пути — для строк MANIFEST и REMOVE: относительный,
 * не длиннее PATH_LEN и БЕЗ компонентов "..". Последнее закрывает обход
 * g_forbidden через путь вида "etc/../etc/passwd": строка со списком
 * запрещённых не совпала бы (сравнение буквальное), а path_resolve() в
 * ядре нормализовал бы путь в /etc/passwd и открыл. mkupdate.py таких
 * путей не генерирует — строже стало только для ЧУЖОГО репозитория. */
static int path_sane(const char *s)
{
    if (!*s || strlen(s) >= PATH_LEN || *s == '/')
        return 0;
    while (*s) {
        const char *slash = strchr(s, '/');
        size_t n = slash ? (size_t)(slash - s) : strlen(s);

        if (n == 2 && s[0] == '.' && s[1] == '.')
            return 0;
        if (!slash)
            break;
        s = slash + 1;
    }
    return 1;
}

/* 16-ричное значение символа или -1. */
static int hexval(int c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* Сравнить два 64-символьных hex-дигеста без учёта регистра: MANIFEST
 * пишет sha256sum (строчные), а сверять символы попарно надёжнее, чем
 * гадить о регистре источника. */
static int hex_eq(const char *a, const char *b)
{
    for (int i = 0; i < 64; i++) {
        int x = hexval((unsigned char)a[i]);
        int y = hexval((unsigned char)b[i]);

        if (x < 0 || y < 0 || x != y)
            return 0;
    }
    return 1;
}

/* Дайджест в 64-символьную строку. */
static void to_hex(const uint8_t d[32], char *out)
{
    static const char digits[] = "0123456789abcdef";

    for (int i = 0; i < 32; i++) {
        out[i * 2]     = digits[d[i] >> 4];
        out[i * 2 + 1] = digits[d[i] & 15];
    }
    out[64] = 0;
}

/* Прочитать небольшой файл целиком в буфер. Длина или -1 (нет файла).
 * Ограничение по размеру — наша защита: файл данных, а не поток. */
static int read_small(const char *path, char *buf, int max)
{
    int fd = open(path, O_RDONLY, 0);
    int n, got = 0;

    if (fd < 0)
        return -1;
    while (got < max - 1) {
        n = read(fd, buf + got, (size_t)(max - 1 - got));
        if (n <= 0)
            break;
        got += n;
    }
    close(fd);
    buf[got] = 0;
    return got;
}

/* sha256 файла целиком + его размер. Возвращает 0 или -1 (нет файла). */
static int sha256_file(const char *path, uint8_t out[32], long *size)
{
    static uint8_t buf[IO_BUF];
    struct sha256_ctx ctx;
    int fd = open(path, O_RDONLY, 0);
    int n;
    long total = 0;

    if (fd < 0)
        return -1;
    sha256_init(&ctx);
    while ((n = read(fd, buf, sizeof(buf))) > 0) {
        sha256_update(&ctx, buf, n);
        total += n;
    }
    close(fd);
    sha256_final(&ctx, out);
    if (size)
        *size = total;
    return 0;
}

/* --- скачивание через /bin/curl --------------------------------------------
 * Весь транспорт — поручен curl: он уже умеет DNS, TCP, TLS с проверкой
 * сертификата и коды выхода настоящего curl (§13). Здесь мы только
 * запускаем его дочерним процессом и ждём.
 *
 * Метаданные (VERSION, MANIFEST) идут в stdout через пайп: файлов на
 * диск не трогаем — поэтому --check работает даже там, где корень
 * read-only. Пайп кольцевой, 4 КиБ (kernel/include/pipe.h), но это не
 * лимит объёма: родитель ЖЁТ данные, пока пишет ребёнок, — в свой
 * буфер поместится сколько угодно, а лишнее (страница ошибки вместо
 * VERSION) сливается в никуда, лишь бы ребёнок не завис с полным пайпом.
 *
 * АРГУМЕНТЫ: ядро кладёт на user-стек не больше 8 аргументов (argv[0..7],
 * kernel/proc/elf.c), поэтому наборы ниже сознательно компактны.
 */

/* Скачать URL в память (тело — stdout curl). Возвращает прочитанное,
 * -1 при ошибке; *rc_out — код выхода curl (для сообщений). */
static int curl_fetch(const char *url, char *out, int max, int timeout,
                      int *rc_out)
{
    static char discard[512];          /* «всё сверх буфера» — в никуда    */
    char tbuf[8];
    char *argv[6];
    int pfd[2], got = 0, st = 0, pid;

    ap_num(tbuf, timeout);
    argv[0] = (char *)CURL;
    argv[1] = "-s";
    argv[2] = "-m";
    argv[3] = tbuf;
    argv[4] = (char *)url;
    argv[5] = NULL;

    if (pipe(pfd) < 0)
        return -1;
    pid = fork();
    if (pid < 0) {
        close(pfd[0]);
        close(pfd[1]);
        return -1;
    }
    if (pid == 0) {
        /* ребёнок: тело ответа — наш stdout */
        close(pfd[0]);
        dup2(pfd[1], 1);
        close(pfd[1]);
        execve(CURL, argv);
        exit(127);                     /* curl не найден — код bash'а     */
    }
    /* родитель: жуём, пока ребёнок пишет, и только потом ждём его —
     * иначе кольцевой пайп переполнился бы на манифесте длиннее 4 КиБ.
     * Читаем ДО конца, даже когда свой буфер уже полон: замерший с
     * полным пайпом ребёнок — вечное ожидание в waitpid. */
    close(pfd[1]);
    for (;;) {
        int space = max - 1 - got;
        int n = read(pfd[0], space > 0 ? out + got : discard,
                     (size_t)(space > 0 ? space : (int)sizeof(discard)));

        if (n <= 0)
            break;
        if (space > 0)
            got += n;
    }
    close(pfd[0]);
    waitpid(pid, &st, 0);
    out[got] = 0;
    if (rc_out)
        *rc_out = st;
    return (st == 0) ? got : -1;
}

/* Скачать URL в файл (-o). Возвращает код выхода curl. */
static int curl_getfile(const char *url, const char *dst, int timeout)
{
    char tbuf[8];
    char *argv[8];
    int st = 0, pid;

    ap_num(tbuf, timeout);
    argv[0] = (char *)CURL;
    argv[1] = "-s";
    argv[2] = "-m";
    argv[3] = tbuf;
    argv[4] = "-o";
    argv[5] = (char *)dst;
    argv[6] = (char *)url;
    argv[7] = NULL;

    pid = fork();
    if (pid < 0)
        return -1;
    if (pid == 0) {
        execve(CURL, argv);
        exit(127);
    }
    waitpid(pid, &st, 0);
    return st;
}

/* --- конфиг /etc/update.conf ----------------------------------------------
 * Два ключа, как в настоящих конфигах: "ключ значение", '#' — комментарий.
 * auto понимает только yes/no (регистр важен — честное упрощение, как
 * и весь остальной разбор: конфиг пишет человек, а не машина). */
static int read_cfg(void)
{
    static char buf[CFG_MAX];
    char *p;
    int have_repo = 0;

    if (read_small(CFG_PATH, buf, sizeof(buf)) <= 0)
        return -1;
    p = buf;
    while (*p) {
        char *eol = strchr(p, '\n');
        char *line;

        if (eol)
            *eol = 0;
        line = trim(p);
        if (*line && *line != '#') {
            if (strncmp(line, "auto ", 5) == 0) {
                g_auto = (strcmp(trim(line + 5), "yes") == 0);
            } else if (strncmp(line, "repo ", 5) == 0) {
                char *v = trim(line + 5);
                size_t len = strlen(v);

                while (len > 0 && v[len - 1] == '/')   /* хвостовой слэш  */
                    v[--len] = 0;                      /* срезаем: дальше */
                if (len > 0 && len <= REPO_MAX) {      /* добавляем сами  */
                    memcpy(g_repo, v, len + 1);
                    have_repo = 1;
                }
            }
        }
        if (!eol)
            break;
        p = eol + 1;
    }
    return have_repo ? 0 : -1;
}

/* URL файла репозитория: repo + "/..." в статический буфер. Пустая
 * строка — не влезло (проверяется вызывающим). */
static const char *repo_url(const char *rest)
{
    static char url[URL_MAX + 1];

    if (strlen(g_repo) + 1 + strlen(rest) > URL_MAX) {
        url[0] = 0;
        return url;
    }
    ap_str(ap_str(ap_str(url, g_repo), "/"), rest);  /* repo + "/" + rest */
    return url;
}

/* --- MANIFEST -------------------------------------------------------------- */

/* Разобрать одну строку манифеста: 64 hex, пробел, размер, пробел, путь.
 * В 0 при успехе. Формат жёсткий сознательно: MANIFEST генерирует
 * mkupdate.py, а не человек, — и любое отклонение лучше поймать сразу. */
static int parse_manifest_line(char *line, int idx)
{
    long size = 0;
    char *p;

    if (strlen(line) < 64 + 1 + 1 + 1)
        return -1;
    for (int i = 0; i < 64; i++)
        if (hexval((unsigned char)line[i]) < 0)
            return -1;
    memcpy(g_man[idx].sha, line, 64);
    g_man[idx].sha[64] = 0;

    p = line + 64;
    if (*p != ' ')
        return -1;
    p++;
    if (*p < '0' || *p > '9')
        return -1;
    while (*p >= '0' && *p <= '9')
        size = size * 10 + (*p++ - '0');
    if (*p != ' ')
        return -1;
    p = trim(p);
    if (!path_sane(p))
        return -1;                     /* нет пути, длинный, со слэшем
                                        * или с «..» (см. path_sane)      */
    strcpy(g_man[idx].path, p);
    g_man[idx].size = size;
    return 0;
}

/* Разобрать манифест целиком. -1 при битости: манифест — единственный
 * источник правды о том, что ставить, и доверять битому нельзя. */
static int parse_manifest(char *buf)
{
    char *p = buf;
    int lineno = 0;

    g_nman = 0;
    while (*p) {
        char *eol = strchr(p, '\n');
        char *line;

        if (eol)
            *eol = 0;
        lineno++;
        line = trim(p);
        if (*line && *line != '#') {
            if (g_nman >= MANIFEST_MAX) {
                fprintf(2, "sysupdate: MANIFEST: больше %d файлов — "
                           "лимит системы\n", MANIFEST_MAX);
                return -1;
            }
            if (parse_manifest_line(line, g_nman) != 0) {
                fprintf(2, "sysupdate: MANIFEST: битая строка %d\n", lineno);
                return -1;
            }
            g_nman++;
        }
        if (!eol)
            break;
        p = eol + 1;
    }
    return g_nman > 0 ? 0 : -1;
}

/* --- REMOVE (Этап 26) ------------------------------------------------------ */

/* Путь из REMOVE вообще похож на путь? Строже, чем в MANIFEST: только
 * [a-z0-9._/-] без пробелов внутри — наши пути всегда такие, а тело
 * страницы ошибки ("404: Not Found", "not found") содержит пробелы,
 * двоеточия и заглавные буквы и отваливается уже здесь. Вместе с
 * path_sane («..», ведущий слэш, длина) это и есть вся валидация. */
static int remove_line_sane(const char *s)
{
    if (!path_sane(s))
        return 0;
    for (; *s; s++) {
        int c = (unsigned char)*s;

        if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
            c == '.' || c == '_' || c == '/' || c == '-')
            continue;
        return 0;
    }
    return 1;
}

/* Разобрать REMOVE целиком. Возвращает:
 *   0  — список разобран (и пустой список здесь — норма: удалять нечего);
 *   1  — тело НЕ ПОХОЖЕ на список путей: ни одной строки с валидным
 *        путём. Так выглядит тело 404 (curl без --fail отдаёт его как
 *        успех) — репозиторий до Этапа 26 или пустой файл. НЕ ошибка:
 *        удалять нечего, система работает как раньше;
 *   -1  — файл битый: путями похожие строки ЕСТЬ, но рядом и мусор, либо
 *        путей больше REMOVE_MAX. Такое решение принимать нельзя —
 *        честный отказ, как у битого MANIFEST. */
static int parse_remove(char *buf)
{
    char *p = buf;
    int nvalid = 0, nbad = 0;

    g_nrem = 0;
    /* Страница ошибки (в ней всегда есть '<') — не гадаем над чужим
     * HTML, трактуем сразу как «файла нет». */
    if (strchr(buf, '<') != NULL)
        return 1;

    while (*p) {
        char *eol = strchr(p, '\n');
        char *line;

        if (eol)
            *eol = 0;
        line = trim(p);
        if (*line && *line != '#') {
            if (!remove_line_sane(line)) {
                nbad++;
            } else if (g_nrem >= REMOVE_MAX) {
                fprintf(2, "sysupdate: REMOVE: больше %d путей — лимит "
                           "системы\n", REMOVE_MAX);
                return -1;
            } else {
                /* Дубль строки: повторный unlink того же пути дал бы
                 * ENOENT и ложный код 7 — чужие файлы мы не переписываем,
                 * а свои (mkupdate.py) дубли не генерирует. */
                int dup = 0;

                for (int j = 0; j < g_nrem && !dup; j++)
                    dup = strcmp(g_rem[j], line) == 0;
                if (!dup)
                    strcpy(g_rem[g_nrem++], line);
                nvalid++;
            }
        }
        if (!eol)
            break;
        p = eol + 1;
    }
    if (nvalid == 0)
        return 1;                       /* тело-404 / старый репозиторий  */
    if (nbad > 0) {
        fprintf(2, "sysupdate: REMOVE: битых строк: %d (строки-пути при "
                   "этом есть — файл не похож на наш список)\n", nbad);
        return -1;
    }
    return 0;
}

/* --- установка ------------------------------------------------------------- */

/* Скопировать файл байт в байт в уже открытый fd. 0 — успех, иначе
 * -errno последней неудачной записи (шифр strerror libc). */
static int copy_into(int dst, const char *src_path)
{
    static uint8_t buf[IO_BUF];
    int src = open(src_path, O_RDONLY, 0);
    int n, rc = 0;

    if (src < 0)
        return src;
    while ((n = read(src, buf, sizeof(buf))) > 0) {
        int off = 0;

        while (off < n) {
            int w = write(dst, buf + off, (size_t)(n - off));

            if (w <= 0) {
                rc = (w < 0) ? w : -28;   /* 28 = EIO-подобный «оборвалось» */
                break;
            }
            off += w;
        }
        if (rc != 0)
            break;
    }
    close(src);
    return rc;
}

/* Убрать стейджинг: файлы f0..f(n-1) и сам каталог. Ошибка здесь не
 * страшна (остатки перезапишутся в следующий раз) — поэтому тихо. */
static void stage_cleanup(int n)
{
    char name[40];

    for (int i = 0; i < n; i++) {
        char *w = ap_str(name, STAGE_DIR "/f");

        ap_num(w, i);
        unlink(name);
    }
    rmdir(STAGE_DIR);
}

/* --- main ------------------------------------------------------------------ */
static void usage(void)
{
    printf("Usage: sysupdate [--check] [--boot]\n"
           "\n"
           "Update RedCatOS from the repository (see /etc/update.conf).\n"
           "  --check   report what would be updated, write nothing\n"
           "  --boot    rc mode: run only when \"auto yes\" is set\n");
}

int main(int argc, char **argv)
{
    char lbuf[VER_MAX];                /* локальная версия               */
    char rbuf[VER_MAX];                /* версия из репозитория          */
    static char mbuf[MANIFEST_BUF];    /* манифест целиком               */
    static char rmbuf[REMOVE_BUF];     /* REMOVE целиком (Этап 26)        */
    int changed[MANIFEST_MAX];         /* индексы различающихся файлов   */
    int remidx[REMOVE_MAX];            /* индексы путей REMOVE, которые
                                        * реально есть на диске — их и
                                        * будем удалять                   */
    int nchanged = 0, ninstalled = 0, rc;
    int nremove = 0, nremoved = 0;     /* подлежит удалению / удалено     */
    int kupd = 0;                      /* в пакете образ ядра (Этап 25)   */
    int skipped = 0;                   /* запрещённых путей в манифесте  */

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--check") == 0) {
            g_check = 1;
        } else if (strcmp(argv[i], "--boot") == 0) {
            g_boot = 1;
        } else if (strcmp(argv[i], "--help") == 0 ||
                   strcmp(argv[i], "-h") == 0) {
            usage();
            return 0;
        } else {
            usage();
            return 1;
        }
    }

    /* --- конфиг: есть ли чему обновляться и хотим ли мы это при загрузке -- */
    if (read_cfg() != 0) {
        if (g_boot)
            return 0;                  /* rc не должен ругаться на системы
                                        * без репозитория: молча пропуск */
        fprintf(2, "sysupdate: %s не найден или в нём нет строки \"repo\""
                   " — обновляться неоткуда\n", CFG_PATH);
        return 1;
    }
    if (g_boot && !g_auto) {
        printf("sysupdate: авто-проверка выключена "
               "(включается \"auto yes\" в %s)\n", CFG_PATH);
        return 0;
    }

    /* --- шаг 1: сверка версий -------------------------------------------- */
    lbuf[0] = 0;
    if (read_small(VER_PATH, lbuf, sizeof(lbuf)) > 0)
        strcpy(lbuf, trim(lbuf));      /* trim может вернуть смещение —
                                        * копируем обратно в начало      */
    else
        lbuf[0] = 0;                   /* файла нет — любая версия нова  */

    if (repo_url("VERSION")[0] == 0) {
        fprintf(2, "sysupdate: адрес репозитория слишком длинный\n");
        return 1;
    }
    rc = 0;
    if (curl_fetch(repo_url("VERSION"), rbuf, sizeof(rbuf), T_META, &rc) < 0) {
        if (g_boot) {
            printf("sysupdate: нет связи с репозиторием — проверка "
                   "при загрузке пропущена\n");
            return 0;                  /* загрузка не должна страдать     */
        }
        fprintf(2, "sysupdate: нет связи с репозиторием (curl, код %d)\n",
                rc);
        return 2;
    }
    strcpy(rbuf, trim(rbuf));
    /* Ответ без «<» — примитивная, но честная защита от страницы ошибки
     * (404 от чужого сервера): curl без --fail считает её успехом. */
    if (rbuf[0] == 0 || strchr(rbuf, '<') != NULL) {
        fprintf(2, "sysupdate: ответ по VERSION не похож на версию "
                   "(страница ошибки?)\n");
        return 3;
    }
    /* Совпадение версий — ещё НЕ «актуальна» (§18.5, полевой отчёт):
     * установка, прерванная посреди шага 6, оставляла /etc/version новым,
     * а часть файлов старой, — и прежняя «быстрая дорога» отвечала
     * «актуальна» ВСЕГДА, чиниться было нечем. Версия — первый фильтр,
     * истина — sha256 локальных файлов из MANIFEST. */
    int vers_eq = strcmp(lbuf, rbuf) == 0;

    /* --- шаг 2: манифест (теперь ВСЕГДА: без него нет сверки хэшей) --- */
    rc = 0;
    if (curl_fetch(repo_url("MANIFEST"), mbuf, sizeof(mbuf), T_META, &rc) < 0) {
        if (g_boot) {
            printf("sysupdate: нет связи с репозиторием — обновление "
                   "отложено\n");
            return 0;
        }
        fprintf(2, "sysupdate: нет связи с репозиторием (curl, код %d)\n",
                rc);
        return 2;
    }
    if (parse_manifest(mbuf) != 0) {
        fprintf(2, "sysupdate: MANIFEST не разобран — обновляться нельзя\n");
        return 3;
    }

    /* --- шаг 2.5: REMOVE (Этап 26, опционален) ---------------------------
     * Список путей, которые пакет просит удалить. Качаем КАЖДЫЙ запуск,
     * даже когда версии совпали: файл из REMOVE, существующий локально,
     * — это расхождение, и чинит его любой запуск (самопочинка §18.5).
     * Старые репозитории (до Этапа 26) файла не имеют: curl без --fail
     * считает 404 успехом, parse_remove узнаёт такое тело по отсутствию
     * валидных путей и молча оставляет список пустым — работает как
     * раньше. Обрыв самой загрузки тоже не беда: файлы обновляться не
     * мешают, а удаление догонит следующий запуск. */
    rc = 0;
    if (curl_fetch(repo_url("REMOVE"), rmbuf, sizeof(rmbuf), T_META, &rc) < 0) {
        fprintf(2, "sysupdate: REMOVE не получен (curl, код %d) — "
                   "удаления отложены до следующего запуска\n", rc);
    } else if (parse_remove(rmbuf) < 0) {
        fprintf(2, "sysupdate: REMOVE не разобран — доверять "
                   "репозиторию нельзя\n");
        return 3;
    }

    printf("sysupdate: сверяю локальные файлы с манифестом (%d)...\n",
           g_nman);

    /* --- шаг 3: что различается? (без единой записи на диск) --------------
     * Быстрый путь: размер не совпал — файл уже точно другой, хэш считать
     * не нужно. Совпал — считаем sha256 и сверяем дайджест. Файла нет
     * локально — он «различается» по определению: установка его создаст. */
    for (int i = 0; i < g_nman; i++) {
        uint8_t dig[32];
        long size = -1;
        char full[PATH_LEN + 2];
        char mine[65];

        if (is_forbidden(g_man[i].path)) {
            skipped++;
            continue;
        }
        ap_str(ap_str(full, "/"), g_man[i].path);
        if (sha256_file(full, dig, &size) != 0 ||
            size != g_man[i].size) {
            changed[nchanged++] = i;
            continue;
        }
        to_hex(dig, mine);
        if (!hex_eq(mine, g_man[i].sha))
            changed[nchanged++] = i;
    }

    /* REMOVE (Этап 26): какие пути из списка ещё существуют на диске?
     * Удаление — работа только при НАЛИЧИИ файла: нет его — удалять нечего,
     * и повтор после удачного удаления снова «актуальна». Только обычные
     * файлы: каталог unlink() не берёт (EISDIR), а устройства — чужая
     * территория пакета. Запрещённые пути не удаляются никогда — та же
     * защита в двух местах, что и для установки. Путь, перечисленный И в
     * MANIFEST (противоречие пакета: файл и ставится, и удаляется) —
     * доверяем манифесту: файл положено иметь. */
    for (int i = 0; i < g_nrem; i++) {
        char full[PATH_LEN + 2];
        struct stat st;
        int in_man = 0;

        if (is_forbidden(g_rem[i])) {
            skipped++;
            continue;
        }
        for (int j = 0; j < g_nman && !in_man; j++)
            in_man = strcmp(g_man[j].path, g_rem[i]) == 0;
        if (in_man) {
            printf("sysupdate: %s есть в манифесте — файл положено "
                   "иметь, удалять не буду\n", g_rem[i]);
            continue;
        }
        ap_str(ap_str(full, "/"), g_rem[i]);
        if (stat(full, &st) != 0)
            continue;                   /* уже нет — удалять нечего      */
        if (!S_ISREG(st.st_mode)) {
            printf("sysupdate: REMOVE: %s — не обычный файл, пропущено\n",
                   g_rem[i]);
            continue;
        }
        remidx[nremove++] = i;
    }
    /* Ядро попало в список на установку? (Этап 25) Файл выше уже прошёл
     * или пройдёт сверку sha256 с манифестом — применяем только такое. */
    for (int i = 0; i < nchanged; i++)
        if (!strcmp(g_man[changed[i]].path, KUP_MANIFEST))
            kupd = 1;
    if (skipped > 0)
        printf("sysupdate: запрещённые пути пропущены: %d "
               "(конфиг и учётки обновляются только руками)\n", skipped);

    /* План удаления (Этап 26) — вслух и ДО вердикта: в --check это
     * половина ответа «что бы сделал sysupdate», а при установке — ровно
     * то, что произойдёт ниже, шагом удаления. */
    if (nremove > 0) {
        printf("sysupdate: подлежат удалению (REMOVE): %d\n", nremove);
        for (int i = 0; i < nremove; i++)
            printf("  -%s\n", g_rem[remidx[i]]);
    }

    /* --- вердикт: версия, файлы и REMOVE говорят вместе --------------------
     * Исходов шесть (Этап 26 прибавил три), и каждый называет причину
     * вслух. «Актуальна» возможно только когда сошлись И версия, И хэши,
     * И на REMOVE ничего не подлежит удалению; расхождение при равных
     * версиях — типовой след прерванной установки (или недоделанного
     * удаления со старой утилиты), и мы его ЧЕСТНО ЧИНИМ, а не отмечаем
     * как норму. */
    if (vers_eq) {
        if (nchanged == 0 && nremove == 0) {
            printf("sysupdate: версия %s актуальна, файлы совпадают\n",
                   lbuf);
            return 0;
        }
        if (nchanged == 0)
            printf("sysupdate: внимание: версия %s совпадает, "
                   "но подлежит удалению файлов: %d\n", lbuf, nremove);
        else
            printf("sysupdate: внимание: версия %s совпадает, "
                   "но файлов различается: %d\n", lbuf, nchanged);
    } else {
        if (nchanged == 0 && nremove == 0) {
            printf("sysupdate: файлы уже совпадают с репозиторием "
                   "(локальная версия \"%s\", там \"%s\")\n", lbuf, rbuf);
            return 0;
        }
        if (nchanged == 0)
            printf("sysupdate: файлы уже совпадают с репозиторием "
                   "(локальная версия \"%s\", там \"%s\"), "
                   "но подлежит удалению файлов: %d\n",
                   lbuf, rbuf, nremove);
        else
            printf("sysupdate: версия %s → %s, файлов различается: %d\n",
                   lbuf, rbuf, nchanged);
    }

    /* --- шаг 4: --check заканчивается здесь: списка хватает --------------- */
    if (g_check) {
        for (int i = 0; i < nchanged; i++)
            printf("  %s\n", g_man[changed[i]].path);
        printf("sysupdate: проверка завершена, ничего не записано "
               "(для установки выполните sysupdate)\n");
        return 0;
    }

    /* --- /etc/version ставим ПОСЛЕДНИМ ------------------------------------
     * Установка прервана (Ctrl+C, севший диск) — версия осталась СТАРОЙ,
     * и следующий запуск сам доделает начатое. Порядок манифеста —
     * случайность (алфавитка путей), а версия — не файл как файл, а
     * метка «что уже установлено», поэтому её место в самом конце. */
    for (int i = 0; i + 1 < nchanged; i++) {
        if (!strcmp(g_man[changed[i]].path, VER_PATH + 1)) {
            int t = changed[i];
            changed[i] = changed[nchanged - 1];
            changed[nchanged - 1] = t;
            break;
        }
    }

    /* --- шаги 5-6 только когда есть что ставить --------------------------
     * Чистый запуск «только удаление» (nchanged == 0, ну непустой REMOVE)
     * не должен трогать корень: ни mkdir /update.tmp (на read-only корне
     * при загрузке с CD это был бы ложный код 5, а остаток после
     * аварийного прерывания — ловушка EEXIST), ни пустых циклов. Вердикт
     * выше пропускает сюда и случай «только удаление», и он обязан
     * дойти до шага 8, не упираясь в стейджинг. */
    if (nchanged > 0) {
        /* --- шаг 5: стейджинг ------------------------------------------------- */
        rc = mkdir(STAGE_DIR, 0755);
        if (rc < 0) {
            fprintf(2, "sysupdate: не могу создать %s: %s — установка "
                       "невозможна (корень только для чтения?)\n",
                    STAGE_DIR, strerror(-rc));
            return 5;
        }
        for (int i = 0; i < nchanged; i++) {
            int idx = changed[i];
            char name[40], url[URL_MAX + 1], rest[PATH_LEN + 8];
            uint8_t dig[32];
            char hex[65];
            long size = -1;
            int c;

            /* Прогресс вслух: полевой отчёт (§18.5) — «висит минутами без
             * единой строки». Теперь по тишине видно, КАКОЙ файл ждёт. */
            printf("sysupdate: скачивание %d/%d: %s\n",
                   i + 1, nchanged, g_man[idx].path);

            ap_num(ap_str(name, STAGE_DIR "/f"), i);
            ap_str(ap_str(rest, "files/"), g_man[idx].path);
            strcpy(url, repo_url(rest));
            if (url[0] == 0) {
                fprintf(2, "sysupdate: URL слишком длинный: %s\n",
                        g_man[idx].path);
                stage_cleanup(i);
                return 1;
            }
            c = curl_getfile(url, name, T_FILE);
            if (c != 0) {
                fprintf(2, "sysupdate: скачивание %s не удалось "
                           "(curl, код %d) — обновление отменено\n",
                        g_man[idx].path, c);
                stage_cleanup(i + 1);
                return 2;
            }
            if (sha256_file(name, dig, &size) != 0 ||
                size != g_man[idx].size) {
                fprintf(2, "sysupdate: размер %s не сошёлся "
                           "— обновление отменено, ничего не записано\n",
                        g_man[idx].path);
                stage_cleanup(i + 1);
                return 4;
            }
            to_hex(dig, hex);
            if (!hex_eq(hex, g_man[idx].sha)) {
                fprintf(2, "sysupdate: хэш НЕ сошёлся: %s "
                           "— обновление отменено, ничего не записано\n",
                        g_man[idx].path);
                stage_cleanup(i + 1);
                return 4;
            }
        }

        /* --- шаг 6: всё проверено — ставим ------------------------------------ */
        /* Каталог под ядро: на установках до Этапа 25 его может не быть,
         * а O_CREAT не создаёт родителей. EEXIST (каталог уже есть) — норма. */
        if (kupd)
            mkdir(KUP_DIR, 0755);
        for (int i = 0; i < nchanged; i++) {
            int idx = changed[i];
            char name[40], full[PATH_LEN + 2];
            int fd;

            ap_num(ap_str(name, STAGE_DIR "/f"), i);
            ap_str(ap_str(full, "/"), g_man[idx].path);
            /* O_CREAT на существующий файл сохраняет inode (и его mode —
             * см. шапку про setuid); на отсутствующий создаёт новый 0644. */
            fd = open(full, O_WRONLY | O_CREAT | O_TRUNC, 0644);
            if (fd < 0) {
                fprintf(2, "sysupdate: не смог записать %s: %s\n",
                        full, strerror(-fd));
                stage_cleanup(nchanged);
                return 5;
            }
            rc = copy_into(fd, name);
            close(fd);
            if (rc != 0) {
                fprintf(2, "sysupdate: запись %s оборвалась: %s\n",
                        full, strerror(-rc));
                stage_cleanup(nchanged);
                return 5;
            }
            ninstalled++;
        }
        stage_cleanup(nchanged);
    }

    /* --- шаг 7: ядро (Этап 25) -------------------------------------------
     * boot/kernel.bin — образ ядра, присланный пакетом. Файловая часть
     * уже стоит в SFS; теперь ядро САМО пишет образ в загрузочную
     * область (сырой доступ к дискетам у userspace нет и быть не
     * должно — kupdate() читает ровно /boot/kernel.bin, путь зашит).
     * Применяем ТОЛЬКО если файл ставился в ЭТОМ запуске — иначе это
     * была бы перезапись ядра на каждой мелочной правке пакета. */
    if (kupd) {
        printf("sysupdate: применяю образ ядра к загрузочной области\n");
        rc = kupdate();
        if (rc < 0) {
            fprintf(2, "sysupdate: ядро НЕ применено: %s\n", strerror(-rc));
            fprintf(2, "sysupdate: файлы обновлены, ядро осталось прежним — "
                       "повторите sysupdate (повтор безопасен)\n");
            return 6;
        }
        printf("sysupdate: ядро применено — вступит в силу после "
               "перезагрузки (reboot)\n");
    }

    /* --- шаг 8: удаления из REMOVE (Этап 26) ------------------------------
     * В самом конце — после файлов и ядра. Прерывание (обрыв, сбой диска)
     * оставляет лишний файл на месте, и СЛЕДУЮЩИЙ запуск его доделает:
     * REMOVE сверяется заново при каждом запуске (тот же принцип
     * самопочинки, что у /etc/version и хэшей, §18.5). После ядра —
     * потому что сбой unlink'а не должен лишать систему применения
     * ядра: файлы стоят, ядро применено, а nremove > 0 на повторе сам
     * заведёт вердикт, и удаление доделается. */
    for (int i = 0; i < nremove; i++) {
        char full[PATH_LEN + 2];

        ap_str(ap_str(full, "/"), g_rem[remidx[i]]);
        rc = unlink(full);
        if (rc < 0) {
            fprintf(2, "sysupdate: не смог удалить %s: %s\n",
                    full, strerror(-rc));
            fprintf(2, "sysupdate: файлы обновлены, удаление не доделано — "
                       "повторите sysupdate (повтор безопасен)\n");
            return 7;
        }
        printf("sysupdate: удалён файл: %s\n", g_rem[remidx[i]]);
        nremoved++;
    }
    printf("sysupdate: обновлено файлов: %d, версия: %s\n",
           ninstalled, rbuf);
    /* Отдельной строкой, а не внутри общей: старый формат «обновлено
     * файлов: N, версия: V» остаётся читаемым и для установок, где
     * удалять нечего (REMOVE не получен / список пуст). */
    if (nremoved > 0)
        printf("sysupdate: удалено файлов: %d (REMOVE)\n", nremoved);
    return 0;
}
