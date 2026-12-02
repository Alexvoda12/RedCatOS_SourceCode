/* task.c — создание, fork, execve, exit, wait (Этап 7).
 *
 * Главная хитрость файла — craft_frame: сборка ИСКУССТВЕННОГО кадра на
 * ядерном стеке свежей (или перезапускаемой) задачи. Раскладка обязана
 * в точности совпадать с тем, что ждёт switch_to (arch/switch.asm) и
 * эпилог isr.asm:
 *
 *   низ адресов                    [edi][esi][ebx][ebp]   <- их pop'ает switch_to
 *                                  [task_resume]          <- ret из switch_to
 *                                  [pushad-блок]          --\
 *                                  [gs fs es ds]            | irq_frame:
 *                                  [vec][err]               | их pop'ает эпилог
 *                                  [eip][cs][eflags]        | и iret сводит
 *                                  [user_esp][user_ss]     --/ в ring 3
 *   выс (вершина стека)
 *
 * Точка входа в эпилог (task_resume в isr.asm) ОДИНА для настоящего
 * возврата из irq_dispatch и для свежей задачи — после свитча код не
 * отличает одно от другого.
 *
 * SIMPLIFIED (осознанно): fork копирует страницы без COW; execve не
 * сохраняет vm-состояние (нет mmap/heap); репозиция сирот не делается
 * (wait() родителя обязан отработать — так и устроены наши тесты).
 */
#include "task.h"
#include "syscall.h"
#include "elf.h"
#include "irq.h"
#include "gdt.h"
#include "vmm.h"
#include "vfs.h"
#include "heap.h"
#include "kprintf.h"
#include "string.h"
#include "vga.h"     /* vga_screen_unfreeze_pid — авто-unfreeze экрана (Этап 27) */

extern void task_resume(void);        /* isr.asm: эпилог + iret */

#define EFLAGS_IF 0x202u              /* IF=1 + зарезервированный бит1 */

/* Стандартные потоки новой задачи + рабочий каталог. Объекты stdin/out
 * статические (syscall.c): их «владеют» все задачи сразу, refs у них
 * намеренно гигантский — закрытие одного fd не уничтожит чужой stdin. */
void task_init_stdio(struct task *t)
{
    t->fd[0] = &tty_stdin_obj;
    t->fd[1] = &tty_stdout_obj;
    t->fd[2] = &tty_stdout_obj;
    vfs_file_get(t->fd[0]);
    vfs_file_get(t->fd[1]);
    vfs_file_get(t->fd[2]);
    t->block_obj = NULL;
    strcpy(t->cwd, "/");
}

/* Собирает кадр по адресу base (см. шапку файла) и кладёт его в t->ksp. */
static void craft_frame(struct task *t, uint32_t base, uint32_t eip,
                        uint32_t user_esp, uint32_t eflags, uint32_t eax,
                        const struct irq_frame *src)
{
    uint32_t *sp = (uint32_t *)base;

    sp[0] = sp[1] = sp[2] = sp[3] = 0;   /* callee-регистры: мусор дозволен */
    sp[4] = (uint32_t)task_resume;       /* сюда уйдёт ret из switch_to     */

    struct irq_frame *f = (struct irq_frame *)(sp + 5);
    if (src) {
        *f = *src;                       /* fork: регистры родителя как есть */
    } else {
        memset(f, 0, sizeof(*f));
        f->ds = USER_DS;                 /* новая задача начинается с этих  */
        f->es = USER_DS;                 /* сегментов (fs/gs = 0: в flat-   */
    }                                    /* модели их никто не использует)  */
    f->eax       = eax;                  /* у fork-ребёнка это 0            */
    f->vec       = 0x80;                 /* косметика: эпилог вектор не читает */
    f->err       = 0;
    f->eip       = eip;
    f->cs        = USER_CS;
    f->eflags    = eflags;               /* IF обязателен: иначе user замрёт */
    f->user_esp  = user_esp;
    f->user_ss   = USER_DS;

    t->ksp = base;
}

#define CRAFT_SIZE (5 * 4 + sizeof(struct irq_frame))

/* --- comm: «как зовут этот образ» (Этап 11, для /proc/PID) ---------------
 * Ровно basename: отрезаем всё до последнего '/'. Обрезаем до 15 байт —
 * Linux хранит comm в 16 байтах, и это не каприз, а соглашение, на
 * которое опирается ps/top. */
void task_set_comm(struct task *t, const char *path)
{
    const char *base = path;
    for (const char *p = path; *p; p++)
        if (*p == '/')
            base = p + 1;

    int i = 0;
    while (base[i] && i < (int)sizeof(t->comm) - 1) {
        t->comm[i] = base[i];
        i++;
    }
    t->comm[i] = '\0';
}

/* --- запуск процесса из ядра (так родился pid 1) ------------------------ */
int task_spawn(const char *path, char *const argv[])
{
    struct task *t = task_alloc();
    if (!t)
        return -ENOMEM;

    void *ks = kmalloc(KSTACK_SIZE);
    if (!ks) {
        task_release(t);
        return -ENOMEM;
    }
    memset(ks, 0, KSTACK_SIZE);

    /* argv == NULL → «программа запущена без аргументов»: argv = {path}.
     * Указатели читаем сразу: elf_load скопирует строки в новый стек,
     * после чего указатели в памяти заводящего уже не нужны. */
    char *default_argv[2] = { (char *)path, NULL };
    char *const *av = argv ? argv : default_argv;

    uint32_t *pd;
    uint32_t entry, uesp;
    int rc = elf_load(path, av, &pd, &entry, &uesp);
    if (rc != 0) {
        kfree(ks);
        task_release(t);
        return rc;
    }

    t->kstack      = ks;
    t->kstack_top  = (uint32_t)ks + KSTACK_SIZE;
    t->pd          = pd;
    t->ppid        = task_current_pid();
    task_init_stdio(t);                /* fd 0,1,2 → TTY, cwd = "/"      */
    task_set_comm(t, path);            /* /bin/init → "init" (для /proc)  */
    craft_frame(t, t->kstack_top - CRAFT_SIZE,
                entry, uesp, EFLAGS_IF, 0, NULL);
    t->state       = TASK_READY;

    klog("proc: spawn %s -> pid %d", path, t->pid);
    return t->pid;
}

/* --- fork: клон текущей задачи ------------------------------------------ */
int task_fork(struct irq_frame *f)
{
    struct task *parent = task_current();
    struct task *t = task_alloc();
    if (!t)
        return -EAGAIN;                 /* как в Linux: таблица задач полна */

    void *ks = kmalloc(KSTACK_SIZE);
    if (!ks) {
        task_release(t);
        return -ENOMEM;
    }
    memset(ks, 0, KSTACK_SIZE);

    /* Своё адресное пространство — ядро копируется, user-половина
     * продублированной ГЛУБОКО (каждая страница: новый физкадр + memcpy):
     * это и есть решение форка №1 — изоляция через отдельный CR3. */
    t->pd = vmm_create_pd();
    if (!t->pd) {
        kfree(ks);
        task_release(t);
        return -ENOMEM;
    }
    vmm_clone_user(parent->pd, t->pd);

    /* Таблица fd (Этап 8): копируем УКАЗАТЕЛИ и поднимаем refs — родитель
     * и потомок делят один struct vfs_file с общей позицией чтения.
     * Это не «упрощение», а ровно семантика Linux: fork наследует открытые
     * файлы как одну «open file description». Слоты 0..2 копируются так
     * же (Этап 9): потомок получает те же stdin/stdout-объекты. */
    for (int i = 0; i < FD_MAX; i++) {
        t->fd[i] = parent->fd[i];
        if (t->fd[i])
            vfs_file_get(t->fd[i]);
    }
    /* cwd наследуется строкой (путь, а не inode — см. chdir в syscall.c);
     * block_obj НЕ копируется: в момент fork родитель в ring 3 и ни на
     * чём не спит, копировать там нечего. */
    memcpy(t->cwd, parent->cwd, sizeof(t->cwd));
    t->block_obj = NULL;
    /* Учётная запись (Этап 10): fork наследует uid/gid, как в Linux —
     * поэтому после login-смены uid все потомки уже непривилегированные.
     * ruid (§12.19) тоже: «кто запустил» от процесса к процессу идёт. */
    t->uid = parent->uid;
    t->gid = parent->gid;
    t->ruid = parent->ruid;

    t->kstack     = ks;
    t->kstack_top = (uint32_t)ks + KSTACK_SIZE;
    t->ppid       = parent->pid;
    /* Кадр ребёнка = кадр родителя в момент int 0x80, но с EAX=0:
     * обе ветки «после fork» идентичны, различие — в регистре. */
    craft_frame(t, t->kstack_top - CRAFT_SIZE,
                f->eip, f->user_esp, f->eflags, 0, f);
    t->state      = TASK_READY;

    klog("proc: fork %d -> pid %d", parent->pid, t->pid);
    return t->pid;
}

/* --- execve: подмена образа ТЕКУЩЕЙ задачи ------------------------------- */

int task_execve(const char *upath, char *const *uargv)
{
    /* Аргументы копируем в стек ЯДРА: после подмены CR3 user-память
     * старого образа станет чужой/освобождённой. user_strcpy описана
     * в syscall.h (общий инструмент open/execve). */
    char raw[128];
    char path[128];
    /* Аргумент ≤191 байта (SIMPLIFIED: у Linux на весь список argv стоит
     * своя страница, у нас — по 192 на аргумент из 8 КиБ ядерного стека).
     * Лимит ловился на практике: 64-байтового буфера не хватало длинному
     * URL (65 байт, raw.githubusercontent.com) — обрезка была ТИХОЙ, и
     * curl молча шёл на несуществующий путь (§16.7). */
    char argbuf[8][192];
    char *kargv[9];
    int argc = 0;

    user_strcpy(raw, upath, sizeof(raw));
    /* Относительный путь ("bin/ls") приводим к абсолютному от cwd задачи
     * и нормализуем ".."/"." — та же функция, что у open (Этап 9). */
    if (path_resolve(raw, path, sizeof(path)) != 0)
        return -ENOENT;
    if (uargv) {
        while (argc < 8 && uargv[argc]) {
            user_strcpy(argbuf[argc], uargv[argc], sizeof(argbuf[0]));
            kargv[argc] = argbuf[argc];
            argc++;
        }
    }
    kargv[argc] = NULL;

    uint32_t *npd;
    uint32_t entry, uesp;
    int rc = elf_load(path, kargv, &npd, &entry, &uesp);
    if (rc != 0)
        return rc;                      /* НИЧЕГО не тронуто — как в Linux */

    struct task *t = task_current();
    uint32_t *old = t->pd;
    t->pd = npd;
    vmm_activate(npd);                  /* новый CR3; kernel-половина общая */
    vmm_destroy_pd(old);                /* прежний образ мёртв */
    task_set_comm(t, path);             /* смена образа = смена имени (§12.6) */

    /* setuid-бинарь (§12.19): как в Linux, exec файла с битом S_ISUID
     * подменяет эффективный uid на владельца, а реальный (ruid) сохраняет
     * — su/rudo обязаны помнить, КТО их вызвал, пока не сменят uid сами.
     * Применяем ТОЛЬКО после успешного elf_load (при ошибке execve не
     * меняет ничего — см. выше). SIMPLIFIED: sgid нет — групп в ОС не
     * существует; DAC на запись не проверяется (mode при open — TODO). */
    struct vfs_inode ino;
    if (vfs_lookup(path, &ino) == 0 && S_ISREG(ino.raw.mode) &&
        (ino.raw.mode & S_ISUID) && t->uid != (int32_t)ino.raw.uid) {
        klog("proc: pid %d exec %s: setuid %d -> %d",
             t->pid, path, t->uid, ino.raw.uid);
        t->uid = (int32_t)ino.raw.uid;
    }
    /* Таблица fd намеренно НЕ трогается: execve сохраняет открытые файлы —
     * как в Linux (там это CLOEXEC-флаг, у нас его нет — SIMPLIFIED:
     * переживают все). */

    klog("proc: pid %d exec %s entry=%08x", t->pid, path, entry);

    /* Craft-кадр кладём НИЖЕ текущей цепочки вызовов, а не на вершину
     * стека: там лежат живые кадры syscall'а, которые мы ещё читаем,
     * пока не дойдём до schedule(). Сверху между кадром и нынешним ESP
     * оставляем 256 байт под кадры schedule()/switch_to. */
    uint32_t esp;
    __asm__ volatile("mov %%esp, %0" : "=r"(esp));
    craft_frame(t, (esp & ~15u) - 256, entry, uesp, EFLAGS_IF, 0, NULL);
    t->discard_chain = 1;               /* schedule() бросит старую цепочку */

    return 0;
}

/* --- exit: ZOMBIE, пока родитель не переписал --------------------------- */
void task_exit(int code)
{
    struct task *t = task_current();
    t->exit_code = code;

    /* Таблица fd (Этап 16): закрываем СРАЗУ при выходе, а не при reaping.
     * Раньше освобождение шло только через task_release, который ждёт
     * waitpid родителя, — и родитель, читающий пайп от умершего ребёнка,
     * висел в петле: EOF на пайпе наступает при writers == 0, а последний
     * держатель конца — умершая задача, чьи fd ждут reaping, то есть ждут
     * waitpid, который родитель вызовет ПОСЛЕ прочитанного EOF. Петля
     * поймана на sysupdate (Этап 16): curl_fetch ждал конца stdout'а
     * дочернего curl, а тот уже отработал. POSIX закрывает дескрипторы
     * при выходе задачи — здесь та же правка, и пайпы из шелла (§13.3)
     * становятся только честнее: EPIPE приходит раньше. */
    for (int i = 0; i < FD_MAX; i++) {
        if (t->fd[i]) {
            vfs_file_close(t->fd[i]);
            t->fd[i] = NULL;             /* task_release пропустит слот   */
        }
    }

    /* Этап 27: экран размораживаем ЗДЕСЬ, а не в task_release. GUI мог
     * умереть по любой причине: паника внутри его, kill от ядра, Ctrl+C
     * job-а — и текстовый дисплей обязан вернуться немедленно, иначе
     * после смерти GUI экран навсегда останется фризованным (fb/gfx
     * гейты пропускают рисование только владельцу) и ни один TTY-вывод
     * (включая панику) не покажется. vga_screen_unfreeze_pid пуст, если
     * фриз держит другой процесс или текстового фриза не было. */
    vga_screen_unfreeze_pid(t->pid);

    t->state = TASK_ZOMBIE;

    klog("proc: pid %d exited with code %d", t->pid, code);

    struct task *parent = task_by_pid(t->ppid);
    if (parent)
        sched_wake(parent);             /* ждущий wait() станет READY */

    for (;;)
        schedule();                     /* ZOMBIE → цепочку бросаем;
                                         * сюда больше не вернёмся */
}

/* --- прерывание foreground job (Ctrl+C, docs §14.9) ---------------------- */

/* pid задачи, сейчас ждущей в wait_common: её дети и есть «job».
 * Записывается самим wait(), читается из IRQ1 (Ctrl+C) — на однопроцессорном
 * машине гонки нет: IRQ придёт либо до записи, либо после. */
static int job_parent;

/* Пометить к завершению всех детей job-задачи и разбудить спящих.
 *
 * Это НЕ убийство: вызывается из IRQ1, а чужой task_exit бросил бы
 * кадр прерывания до pic_eoi (irq.c) — система потеряла бы IRQ1/IRQ0.
 * Сами задачи умирают на своих границах: циклы ожидания (wait/tty/
 * nanosleep/пайп) проверяют killed, а возвраты в ring 3 —
 * sched_maybe_switch. */
void task_interrupt_job(void)
{
    int n = 0;

    if (job_parent <= 1)
        return;                         /* init/idle не трогаем (см. выше) */

    uint32_t fl = irq_save();
    for (int i = 0; i < TASK_MAX; i++) {
        struct task *t = &task_table[i];
        if (t->state == TASK_FREE || t->state == TASK_ZOMBIE)
            continue;
        if (t->ppid != job_parent)
            continue;                   /* чужие дети не трогаем */
        t->killed = 1;
        if (t->state == TASK_BLOCKED) {
            /* Просыпаем: спящий на таймере/пайпе не сам проверит флаг —
             * его цикл проверит после пробуждения. block_obj = NULL, чтобы
             * sched_wake_timers не приняла его за всё ещё спящего по сроку. */
            t->block_obj = NULL;
            sched_wake(t);
        }
        n++;
    }
    irq_restore(fl);

    klog_serial("proc: SIGINT -> job of pid %d (%d task(s))",
                job_parent, n);
}

/* --- waitpid: дождаться зомби и освободить его ресурсы ------------------
 *
 * Две «половины» одного ожидания:
 *   · обычный путь (задачи 1..N) — уйти в BLOCKED и спать до событий;
 *   · idle-путь (только задача 0) — НЕ засыпать, а уступать READY-задачам
 *     и спать на hlt, пока не проснётся никто по времени (таймер).
 * Разделение нужно, чтобы pick() никогда не оставался без кандидата:
 * задача 0 — единственный, кто обязан быть доступен всегда (Этап 10). */
static int wait_common(int upid, int *ustatus, int idle)
{
    struct task *self = task_current();

    /* «Foreground job» для Ctrl+C (§14.9): пока ЭТА задача ждёт детей,
     * её дети — цель прерывания. SIMPLIFIED: вложенных wait() не бывает
     * (шелл и init ждут по очереди), поэтому одного статического слота
     * хватает.
     *
     * Регистрируются только «интерактивные» предки — живой шелл (или
     * login из сеанса): их ожидание детей и есть job. Системные же
     * переаперы НЕ регистрируются, и ключ — ppid, а не pid:
     *   · задача 0 (idle) — её не породил ни один форк (ppid = -1);
     *   · init — прямой потомок ЯДРА: его вызвал kmain (задача 0), так
     *     что init.ppid = 0, и его waitpid — это пережёвывание сеансов,
     *     а не запуск job.
     * Требование ppid > 0 читается как «предок обязан быть порождён
     * пользовательским процессом» — только такой бывает интерактивным.
     *
     * ФИКС (баг «Ctrl+C на начальном логине открывает root без пароля»):
     * раньше здесь стояло `pid > 1`, задуманное как «пропустить задачу 0
     * и init (pid ≤ 1)». Но init у нас НЕ pid 1: стадии 7–8 в kmain
     * спавнят hello/echo/cat/ls и забирают pid 1–5, поэтому init получает
     * pid 6. Гвардий его не пропускал → init писал job_parent = 6 → Ctrl+C
     * на приглашении `login:` убивал gate-login (его ppid = 6) с кодом 130
     * → init респавнил шелл, и оператор попадал в root БЕЗ входа. Угадывать
     * номер pid — ненадёжно (любая новая стадия загрузки его сдвинет),
     * поэтому исключение завязано на ppid = 0: стадии загрузки ломают его
     * больше не могут. Сеансовая форма (`login bob` из шелла) не задета:
     * там job_parent записывает сам шелл (его ppid = init ≠ 0), и Ctrl+C
     * по-прежнему прерывает дочерний login, а не начальный ворота. */
    if (self->pid > 0 && self->ppid > 0)
        job_parent = self->pid;

    for (;;) {
        /* Прерваны? Выходим сразу, не дожидаясь событий (штатный путь
         * для задачи, заблокированной в wait(): её разбудил
         * task_interrupt_job, а убивать её чужим task_exit нельзя). */
        if (self->killed && !idle) {
            job_parent = 0;
            task_exit(TASK_EXIT_INTERRUPTED);
        }

        /* Проверка «есть зомби?» и переход в BLOCKED должны быть одной
         * атомарной секцией: иначе ребёнок мог бы успеть выйти между
         * ними и не разбудить нас (классический lost wakeup). */
        uint32_t fl = irq_save();

        struct task *zombie = NULL;
        struct task *child  = NULL;
        for (int i = 0; i < TASK_MAX; i++) {
            struct task *c = &task_table[i];
            if (c->state == TASK_FREE || c->ppid != self->pid)
                continue;
            if (upid >= 0 && c->pid != upid)
                continue;
            child = c;
            if (c->state == TASK_ZOMBIE && !zombie)
                zombie = c;
        }

        if (zombie) {
            int pid  = zombie->pid;
            int code = zombie->exit_code;
            kfree(zombie->kstack);          /* стек можно отдать куче  */
            vmm_destroy_pd(zombie->pd);     /* и его страницы — PMM     */
            task_release(zombie);
            irq_restore(fl);
            if (ustatus)
                *ustatus = code;            /* user- или kernel-адрес — одинаково */
            klog("proc: reaped pid %d (code %d)", pid, code);
            job_parent = 0;                 /* ожидание кончилось → job снят */
            return pid;
        }

        if (!child) {                       /* ждать некого */
            irq_restore(fl);
            job_parent = 0;
            return -ECHILD;
        }

        if (idle) {
            /* Задача 0 остаётся работоспособной: пока она здесь, в таблице
             * всегда есть хоть один незаблокированный участник. «sti; hlt»
             * — один из классических идиоматических приёмов: STI вступает
             * в силу только после СЛЕДУЮЩЕЙ инструкции, поэтому прерывание
             * не может проскочить в окно между разрешением и засыпанием. */
            if (sched_any_ready()) {
                irq_restore(fl);
                schedule();                 /* уступаем READY-задаче        */
            } else {
                __asm__ volatile("sti; hlt");
                irq_restore(fl);            /* флаги задачи 0: IF и так 1    */
            }
            continue;
        }

        self->state = TASK_BLOCKED;         /* есть кого ждать — спим */
        irq_restore(fl);
        schedule();                         /* нас разбудит task_exit ребёнка */
    }
}

int task_wait(int upid, int *ustatus)
{
    return wait_common(upid, ustatus, 0);
}

int task_wait_idle(int upid, int *ustatus)
{
    return wait_common(upid, ustatus, 1);
}
