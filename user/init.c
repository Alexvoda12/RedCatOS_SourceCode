/* init — «первый» пользовательский процесс, Этап 11.
 *
 * ПИД НЕ РАВЕН 1 — и это не опечатка. POSIX-шный init действительно
 * получает pid 1, но у нас pids 1..5 уже потрачены на самопроверки ядра
 * Этапов 7-8 (spawn/hello/fork/wait в kmain), поэтому init достаётся
 * getpid() = 6. Мы не подделываем номер и не «откатываем» счётчик перед
 * спавном: строка ниже печитает НАСТОЯЩИЙ pid, а отклонение от POSIX
 * записано в docs §12.6 — там же объяснено, почему честное «6» лучше,
 * чем красивая, но врущая «1».
 *
 * Роль классическая, из System V, и она ровно из трёх пунктов:
 *
 *   1) прочитать /etc/rc и выполнить его ПОСТРОЧНО, ожидая каждую строку;
 *   2) дать оператору ВОЙТИ: первый сеанс идёт под login (имя и пароль,
 *      а на свежей системе — ещё и создание первого пользователя),
 *      пока вход не удался — крутится его собственный цикл;
 *   3) породить шелл, ждать его смерти и породить снова (respawn).
 *
 * Пункт 2 — однократный: после того как первый сеанс завершился,
 * respawn возвращается к простому шеллу (как и раньше, без login) —
 * иначе `exit` из тестов упирался бы снова в приглашение пароля.
 *
 * Почему инициирует ядро, а не kmain: kmain — это задача 0 (idle), ей
 * нельзя делать работу, иначе в какой-то момент окажется, что «все спят».
 * После спавна init'а kmain просто уходит в вечное idle-ждание, а всё
 * остальное — уже пользовательский мир.
 *
 * Оба пункта — про две идеи, ради которых и затевался этот этап:
 *   * СИНХРОННОСТЬ rc: пока строка не отработала, следующая не началась —
 *     иначе «монтирование» и «запуск демона» гонялись бы между собой;
 *   * РЕСПАВН: шелл — это не «программа, которая раз запустилась», а
 *     сервис, чья смерть не должна оставить оператора без терминала.
 */
#include "syscall.h"
#include "stdio.h"
#include "string.h"
#include "stdlib.h"
#include "cat.h"     /* кот из build/cat.h — второй арт, перед motd */

#define RC_PATH  "\\etc\\rc"      /* пути в стиле Windows (Этап 20): оба   */
#define MOTD_PATH "\\etc\\motd"   /* стиля принимаются, этот — «наш»        */
#define SHELL      "\\bin\\sh"
#define LOGIN      "\\bin\\login" /* ворота первого входа (docs §12.18)       */
#define GUI        "\\bin\\gui"   /* графическая оболочка (Этап 27)          */
#define GUI_FLAG   "\\etc\\gui"   /* флаг-файл: GUI включается только им     */
#define RC_BYTES 4096          /* весь rc-скрипт читается в один буфер   */
#define RC_LINE  256           /* предельная длина одной строки           */
#define MOTD_BYTES 512         /* приветствие — маленькое                 */

/* Запустить одну строку rc: fork → exec sh -c строка → ждать.
 * Именно так устроено у настоящего init: каждый вызов — отдельный
 * процесс, и его код возврата остаётся для диагностики. */
static void rc_run(char *line)
{
    while (*line == ' ' || *line == '\t')
        line++;
    if (*line == 0 || *line == '#')
        return;                 /* пусто или комментарий                  */

    printf("init: rc: %s\n", line);

    int pid = fork();
    if (pid < 0) {
        fprintf(2, "init: fork failed, skipping line\n");
        return;
    }
    if (pid == 0) {
        char *argv[] = { SHELL, "-c", line, NULL };
        execve(SHELL, argv);
        fprintf(2, "init: %s not found\n", SHELL);  /* execve не удался   */
        exit(127);
    }

    int status = -1;
    waitpid(pid, &status, 0);
    if (status != 0)
        printf("init: rc: '%s' exited with %d\n", line, status);
}

/* Прочитать /etc/rc целиком и выполнить его построчно. Ни fopen, ни
 * malloc в libc нет — поэтому всё в стеке: 4 КиБ из 16-кибного
 * user-стека (см. elf.c) это ровно четверть, и больше не нужно. */
static void run_rc(void)
{
    int fd = open(RC_PATH, O_RDONLY, 0);
    if (fd < 0) {
        fprintf(2, "init: %s missing (%d), continuing\n", RC_PATH, fd);
        return;
    }

    char buf[RC_BYTES];
    int n = 0, r;
    while ((r = read(fd, buf + n, sizeof(buf) - 1 - n)) > 0)
        n += r;
    close(fd);
    buf[n] = 0;

    /* Разбиваем вручную, а не strtok'ом: нам нужно подменить каждый
     * '\n' на '\0', не потеряв признак «строка ещё была». */
    char *p = buf;
    while (*p) {
        char *nl = p;
        while (*nl && *nl != '\n')
            nl++;
        char eol = *nl;
        *nl = 0;
        rc_run(p);
        if (!eol)
            break;              /* дошли до конца буфера без '\n'          */
        p = nl + 1;
    }
}

/* Показать второй арт — кота из assets/ascii_cat_RedCatOS.txt (в сборку он
 * приходит как build/cat.h, см. правило в Makefile). Исходник подогнан под
 * терминал и вставляется БАЙТ-В-БАЙТ: tools/txt2h.py не меняет ни пробелы,
 * ни кодировку. Первый, большой арт — пиксель-логотип в баннере ядра
 * (build/logo.h), он остался прежним.
 * Ядро могло задать атрибут VGA напрямую, пользовательский код — нет,
 * поэтому здесь цвет идёт escape-последовательностью: наш tty их разбирает
 * (docs §12.9). Печатается ПЕРЕД каждым motd — упавший шелл поднимается
 * заново и снова встречает оператор артом. */
static void show_logo(void)
{
    write(1, "\033[1;31m", 7);              /* 1;31 = светло-красный     */
    for (int i = 0; i < CAT_ROWS; i++) {
        write(1, cat_rows[i], strlen(cat_rows[i]));
        write(1, "\n", 1);
    }
    write(1, "\033[0m", 4);                 /* сброс — дальше обычный текст */
}

/* Показать /etc/motd — приветствие перед приглашением. Ровно то, что делает
 * настоящий login/agetty после rc: файл лежит в SFS обычным текстом, но
 * содержит escape-последовательности цвета (см. docs §12.9) — наш tty их
 * понимает, и надпись на экране выглядит так же, как задумано.
 * Печатается на КАЖДОМ respawn: упавший шелл поднимается заново и снова
 * встречает оператора. Ошибка чтения не роняет загрузку (как с /etc/rc). */
static void show_motd(void)
{
    int fd = open(MOTD_PATH, O_RDONLY, 0);
    if (fd < 0)
        return;

    char buf[MOTD_BYTES];        /* стек: 512 байт из 16-кибного стека     */
    int n = 0, r;
    while ((r = read(fd, buf + n, sizeof(buf) - 1 - n)) > 0)
        n += r;
    close(fd);
    if (n <= 0)
        return;
    write(1, buf, n);            /* write, а не printf: в файле есть '%' и
                                  * escape — печатать как есть, без разбора */
    if (buf[n - 1] != '\n')
        write(1, "\n", 1);       /* иначе prompt приклеится к последней строке */
}

/* Ворота первого входа (docs §12.18): login спрашивает имя и пароль, на
 * свежей системе — сначала предлагает создать первого пользователя, и
 * exec'ит шелл уже от имени вошедшего. Процесс живёт ровно до конца
 * ПЕРВОГО сеанса, поэтому после него respawn возвращается к простому
 * шеллу без входа. Если login завершился так и не став шеллом (exec
 * не удался — дальше всё равно некуда), идём дальше: без терминала
 * оператору было бы не лучше. */
static void login_gate(void)
{
    printf("init: first session requires login\n");

    int pid = fork();
    if (pid < 0) {
        fprintf(2, "init: fork failed, login skipped\n");
        return;
    }
    if (pid == 0) {
        char *argv[] = { LOGIN, NULL };
        execve(LOGIN, argv);
        fprintf(2, "init: %s not found\n", LOGIN);
        exit(127);
    }

    int status = -1;
    waitpid(pid, &status, 0);
    /* Тот же текст, что и при смерти обычного шелла: с точки зрения
     * лога первый сеанс — такой же сеанс, его и завершаем. */
    printf("init: shell exited with %d, respawning\n", status);
}

/* Этап 27: графическая сессия поверх \bin\gui. Включается НЕ по умолчанию,
 * а только флаг-файлом \etc\gui (включить: touch \etc\gui) — иначе дымовые
 * и регрессионные тесты, ждущие текстовый login, наткнулись бы на чужой
 * фриз экрана. Пока флага нет — выходим молча, идёт обычный login_gate.
 * GUI сам рисует весь экран (freeze через KIOCGUI), здесь мы лишь ждём его
 * смерти. После выхода GUI — текстовый вход как страховка: оператор никогда
 * не остаётся без терминала, даже если \bin\gui упал или его выгрузили. */
static void gui_gate(void)
{
    int fd = open(GUI_FLAG, O_RDONLY, 0);
    if (fd < 0)
        return;                /* флага нет — GUI выключен (по умолчанию)  */
    close(fd);

    printf("init: gui flag found, starting %s\n", GUI);

    int pid = fork();
    if (pid < 0) {
        fprintf(2, "init: fork failed, gui skipped\n");
        return;
    }
    if (pid == 0) {
        char *argv[] = { GUI, NULL };
        execve(GUI, argv);
        fprintf(2, "init: %s not found\n", GUI);  /* execve не удался      */
        exit(127);
    }

    int status = -1;
    waitpid(pid, &status, 0);
    printf("init: gui exited with %d\n", status);
}

int main(void)
{
    printf("\033[1;32minit: RedCatOS starting (pid %d)\033[0m\n", getpid());
    run_rc();
    printf("init: \\etc\\rc done, spawning %s\n", SHELL);

    int gated = 0;                     /* вход уже спрашивали? (однократно) */
    for (;;) {
        show_logo();               /* логотип + приветствие перед prompt'ом */
        show_motd();
        if (!gated) {
            gated = 1;
            gui_gate();        /* Этап 27: сначала GUI (если включён флагом),
                                * после его выхода — текстовый login_gate */
            login_gate();
        }
        int pid = fork();
        if (pid < 0) {
            fprintf(2, "init: fork failed, retry in 1s\n");
            sleep(1);
            continue;
        }
        if (pid == 0) {
            char *argv[] = { SHELL, NULL };
            execve(SHELL, argv);
            fprintf(2, "init: %s not found\n", SHELL);
            exit(127);          /* без шелла пользователю делать нечего    */
        }

        /* Ждём детей. У init'а их ровно один — шелл, но циклом мы заодно
         * подбираем сирот, если однажды появится система переадресации
         * (см. TODO в task_exit). «-ECHILD» здесь означает «детей больше
         * нет» — значит, шелл умер и пора завести новый. */
        int status;
        while (waitpid(-1, &status, 0) > 0)
            printf("init: shell exited with %d, respawning\n", status);
    }
}
