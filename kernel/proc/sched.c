/* sched.c — таблица задач и планировщик round-robin (Этап 7).
 *
 * ТРИ вещи, на которых всё держится:
 *
 *  1. Переключение = свитч стеками (switch_to, arch/switch.asm). Каждая
 *     задача спит на СВОЁМ ядерном стеке, поэтому сохранить/восстановить
 *     контекст — это два mov esp + ret.
 *
 *  2. ЕДИНСТВЕННАЯ точка переключения из прерываний — конец
 *     irq_dispatch (sched_maybe_switch). Почему не по месту: кадр
 *     прерывания лежит на стеке задачи, и «уйти» из середины означало бы
 *     одновременно возвращаться по чужому кадру. А вот «уйти» из конца
 *     dispatch легко: цепочка вызовов задачи самосогласована, и когда её
 *     снова выберут, она раскрутится до своего iret.
 *
 *  3. Прерываем только ring 3 (sched_timer). Ядро НЕ preemptive —
 *     SIMPLIFIED: куча и драйверы не защищены блокировками, им нужен
 *     запрет на переключение посреди работы. Цены за это нет: syscall'ы
 *     всё равно блокируются осознанно (wait/exit), а уступка из ядерного
 *     цикла делается sched_yield() в безопасных местах (tty и др.).
 */
#include "task.h"
#include "irq.h"
#include "gdt.h"
#include "vmm.h"
#include "vfs.h"
#include "pit.h"                      /* jiffies_get: сроки nanosleep (Этап 10) */
#include "syscall.h"                 /* tty_stdin_obj/tty_stdout_obj (Этап 9) */
#include "kprintf.h"
#include "kpanic.h"

/* Задача 0 — сам kmain: её стек построил entry.asm, поля ниже лишь
 * описывают это «родовое» пространство (kstack=NULL: не из кучи,
 * освобождать нечего). */
extern uint32_t stack_top;              /* верх стека из entry.asm */
extern void switch_to(uint32_t *save_slot, uint32_t next_esp);

struct task task_table[TASK_MAX];
static struct task *current;
static int need_resched;                /* квант истёк (выставляет sched_timer) */
static int sched_on;                    /* sched_init уже отработал?           */
static int next_pid = 1;                /* 0 занят задачей-0                   */
static uint32_t discard_slot;           /* «мусорная» ячейка: сюда пишется ESP
                                         * бросаемой цепочки (exit/exec) — она
                                         * никому не понадобится             */

void sched_init(void)
{
    struct task *t = &task_table[0];
    t->pid  = 0;
    t->ppid = -1;
    t->state = TASK_RUNNING;
    t->pd = vmm_kernel_pd();            /* ядро: identity, как и до Этапа 7 */
    t->kstack = NULL;
    t->kstack_top = (uint32_t)&stack_top;
    task_init_stdio(t);                 /* fd 0,1,2 + cwd: единообразно */
    task_set_comm(t, "swapper");        /* задача 0 = idle (как в Linux)  */
    current = t;
    tss_set_esp0(t->kstack_top);        /* на случай входа из ring3 до свитча */
    sched_on = 1;
}

int  sched_active(void)          { return sched_on; }
struct task *task_current(void)  { return current; }
int  task_current_pid(void)      { return current->pid; }

struct task *task_alloc(void)
{
    for (int i = 0; i < TASK_MAX; i++) {
        struct task *t = &task_table[i];
        if (t->state == TASK_FREE) {
            uint32_t fl = irq_save();   /* pid выдаём атомарно на время IRQ */
            int pid = next_pid++;
            irq_restore(fl);
            t->pid = pid;
            /* Слот мог остаться от прошлой задачи — учётку НЕ наследуем:
             * она достаётся только по наследству в task_fork. Новое по умолчанию
             * root (0): так запускаются все задачи из ядра (kmain, spawn). */
            t->uid = t->gid = t->ruid = 0;
            t->wake_jiffies = 0;
            t->killed = 0;                /* прерывание не наследуется */
            return t;
        }
    }
    return NULL;                        /* таблица полна → -ENOMEM у вызывающего */
}

struct task *task_by_pid(int pid)
{
    for (int i = 0; i < TASK_MAX; i++)
        if (task_table[i].state != TASK_FREE && task_table[i].pid == pid)
            return &task_table[i];
    return NULL;
}

void task_release(struct task *t)
{
    /* Таблица fd (Этап 8): закрываем здесь — единая точка освобождения
     * ресурсов задачи: и reap зомби, и пути неудачного spawn ведут в
     * task_release. refs в struct vfs_file решает, освободится ли файл
     * окончательно или им ещё владеет второй держатель (fork). */
    for (int i = 0; i < FD_MAX; i++) {
        if (t->fd[i]) {
            vfs_file_close(t->fd[i]);
            t->fd[i] = NULL;               /* слот должен быть чист для
                                            * следующего task_alloc */
        }
    }
    uint32_t fl = irq_save();
    t->state = TASK_FREE;
    t->pid = t->ppid = -1;
    t->pd = NULL;
    t->kstack = NULL;
    t->kstack_top = 0;
    t->ksp = 0;
    t->discard_chain = 0;
    t->block_obj = NULL;               /* объект-событие — не наследуется */
    t->killed = 0;                     /* флаг прерывания (§14.9) — чист  */
    irq_restore(fl);
}

void sched_wake(struct task *t)
{
    /* Просыпаем только реально спящего: выставление READY для RUNNING
     * сломало бы инвариант «одна RUNNING-задача на CPU». */
    if (t->state == TASK_BLOCKED)
        t->state = TASK_READY;
}

void sched_timer(struct irq_frame *f)
{
    /* Сроки nanosleep (Этап 10) проверяются ЗДЕСЬ, а не в задаче: тик —
     * единственное, что гарантированно придёт спящему по времени. Кадр
     * пока не важен: мы лишь помечаем READY, свитч и так случится только
     * при возврате в ring 3 (см. sched_maybe_switch). */
    sched_wake_timers();

    /* Квант: rotates round-robin ТОЛЬКО когда кольцо 3 (см. шапку файла).
     * Тик, пришедший из ядра (когда задача в syscall/hlt), не переключает. */
    if ((f->cs & 3) == 3)
        need_resched = 1;
}

/* Есть ли задача, готовая работать вместо текущей (Этап 10). Нужно
 * idle-циклу task 0: решить, уступать ли процессор или спать на hlt. */
int sched_any_ready(void)
{
    for (int i = 0; i < TASK_MAX; i++)
        if (task_table[i].state == TASK_READY)
            return 1;
    return 0;
}

/* Просыпаем тех, чей срок вышел (task.block_obj == TASK_ON_TIMER).
 * Обход дешевый (16 слотов), отдельной «приоритетной очереди таймеров»
 * не делаем — SIMPLIFIED: для sleep'а в учебной ОС точности 10 мс хватит. */
void sched_wake_timers(void)
{
    uint64_t now = jiffies_get();
    for (int i = 0; i < TASK_MAX; i++) {
        struct task *t = &task_table[i];
        if (t->state == TASK_BLOCKED && t->block_obj == TASK_ON_TIMER &&
            now >= t->wake_jiffies) {
            t->block_obj = NULL;
            t->state = TASK_READY;
        }
    }
}

/* Кто запускается следующим. Обход круговой от текущего — честный
 * round-robin без квантовых счётчиков. */
static struct task *pick(void)
{
    int idx = (int)(current - task_table);
    for (int i = 1; i <= TASK_MAX; i++) {
        struct task *t = &task_table[(idx + i) % TASK_MAX];
        if (t->state == TASK_READY)
            return t;
    }
    /* Готовых нет: продолжаем текущую, если она вообще может работать
     * (BLOCKED/ZOMBIE здесь означают, что никто не работает — тупик). */
    if (current->state == TASK_RUNNING)
        return current;
    return NULL;
}

void schedule(void)
{
    uint32_t fl = irq_save();           /* выбор + свитч — атомарная секция */
    struct task *prev = current;
    struct task *next = pick();
    if (!next)
        panic("sched: no runnable task (deadlock)");

    /* Цепочку вызовов бросаем, когда она мертва по определению: зомби
     * (его kstack освободит wait) или execve (старый кадр указывает в
     * освобождённые страницы). Такой задаче ESP не сохраняем — вместо
     * этого switch_to запишет в discard_slot, а ksp останется
     * craft_frame-овским. */
    int discard = prev->discard_chain || prev->state == TASK_ZOMBIE;
    prev->discard_chain = 0;

    if (next == prev && !discard) {     /* некого переключать */
        irq_restore(fl);
        return;
    }

    /* Смена состояний — только при РЕАЛЬНОМ свитче: в ветке
     * next == prev (execve бросает цепочку, других задач нет) задача
     * остаётся RUNNING, иначе pick() перестал бы её считать рабочей. */
    if (next != prev) {
        next->state = TASK_RUNNING;
        if (prev->state == TASK_RUNNING)
            prev->state = TASK_READY;
        current = next;
    }

    /* Обе операции — ДО свитча: новая задача должна встретить свой
     * esp0 (вход из ring3) и свой CR3, а CR3 поменять можно только
     * пока kernel-половина у всех общая — что верно всегда. */
    tss_set_esp0(next->kstack_top);
    vmm_activate(next->pd);

    switch_to(discard ? &discard_slot : &prev->ksp, next->ksp);
    /* ← сюда попадает prev, когда ЕГО снова выбрали: чужая задача уже
     * работает, а наш стек и наши флаги (fl) целы. */

    irq_restore(fl);
}

void sched_maybe_switch(struct irq_frame *f)
{
    /* До sched_init() задач нет вовсе (current == NULL): прерывания уже
     * работают, но свитчиться не к кому — выходим молча. */
    if (!sched_on)
        return;

    /* ГЕЙТ ПО CS — сердце non-preemptive-ядра (§6.6) и главный баг
     * Этапа 9. Переключаемся только тогда, когда кадр прерывания
     * собран из ring 3:
     *
     *   · кадр int 0x80 — всегда из ring 3 (пользователь единственный,
     *     кто зовёт syscall'ы), значит syscall-граница в irq.c:80 проходит
     *     и отрабатывает discard_chain (execve);
     *   · тик, пришедший из ring 3, — штатный квант, sched_timer уже
     *     выставил need_resched;
     *   · НО тик, пришедший В СЕРЕДИНУ syscall'а (IF=1, потому что гейт
     *     0x80 — trap gate 0xEF, а не interrupt gate), имеет cs кольца 0.
     *     Такой кадр мы пропускаем.
     *
     * Именно третий случай ранил: task_exit выставляет ZOMBIE (245),
     * потом долго пишет в serial через klog (247) и только потом будит
     * родителя (251). Внутри этого окна тик зовёт schedule(), pick() не
     * находит READY (родитель ещё BLOCKED) → ложная паника
     * «no runnable task (deadlock)». Гейт убирает окно целиком: смену
     * состояния и рассылку события нельзя прервать свитчем, потому что
     * свитч из кольца 0 теперь запрещён, а явный schedule() в конце
     * task_exit/task_wait/pipe_sleep так и остался единственной точкой
     * ухода задачи. */
    if ((f->cs & 3) != 3)
        return;

    /* ПРЕРЫВАНИЕ (Ctrl+C, §14.9): помеченная задача умирает ЗДЕСЬ —
     * на границе ring 0/ring 3, до возврата в user. task_exit из этой
     * точки безопасен: для int 0x80 PIC-EOI не нужен, а для аппаратного
     * прерывания EOI уже отправлен (irq.c шлёт pic_eoi ДО нас) — иначе
     * потерялся бы EOI и система осталась бы без IRQ. */
    if (current->killed)
        task_exit(TASK_EXIT_INTERRUPTED);

    if (need_resched) {
        need_resched = 0;
        schedule();
    } else if (current->discard_chain || current->state != TASK_RUNNING) {
        /* exit/execve/wait выставили состояние сами — переключаемся,
         * даже если тик не приходил. Для exit/wait это страховка (они
         * зовут schedule() сами), для execve — основной путь. */
        schedule();
    }
}

void sched_yield(void)
{
    if (sched_on)
        schedule();                     /* задача остаётся READY → вернётся */
}
