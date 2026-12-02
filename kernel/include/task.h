/* task.h — задачи RedCatOS: состояния, структура, API планировщика (Этап 7).
 *
 * Модель (см. docs §6.6):
 *   · статическая таблица на TASK_MAX задач — никакой кучи под сами
 *     структуры: предсказуемо, отладимо, нет рекурсии «память под память»;
 *   · у каждой задачи СВОЙ ядерный стек (8 КиБ): в него складываются
 *     кадры прерываний и вызовов syscall'ов. Именно стек — предмет
 *     переключения switch_to; user-стек задачи живёт в её адресном
 *     пространстве и ядром не управляется;
 *   · у каждой задачи СВОЙ page directory (решение форка №1): CR3
 *     переключается в schedule(), ядерная половина (0..1GiB) у всех
 *     общая — см. vmm_create_pd().
 *
 * SIMPLIFIED (осознанно, пересмотр на Этапе 9):
 *   · ядро не ПЕРЕКЛЮЧАЕТСЯ по таймеру: тик может прийти и в середину
 *     syscall'а (гейт 0x80 — trap gate, IF=1), но sched_maybe_switch
 *     фильтрует по CS кадра и свитчит только возвраты в ring 3 — так
 *     куча/драйверы не требуют блокировок;
 *   · fork копирует страницы целиком, без COW.
 *
 * Таблица fd (Этапы 8-9): массив указателей на struct vfs_file — как
 * struct file в Linux. Слоты 0..2 — не «магические коды», а статические
 * объекты stdin/stdout: поэтому dup2 может подменить stdout файлом или
 * пайпом — на этом держатся |> и >> (Этап 9).
 */
#ifndef REDCATOS_TASK_H
#define REDCATOS_TASK_H

#include "types.h"

struct irq_frame;
struct vfs_file;               /* определение — в vfs.h (не тащим сюда) */

#define TASK_MAX     16      /* слотов в таблице задач                */
#define KSTACK_SIZE  8192    /* 8 КиБ: syscall → vfs → sfs укладываются */
#define USTACK_TOP   0xC0000000u  /* верх user-стека (вниз — 16 КиБ)  */
#define USTACK_PAGES 4
#define USER_BASE    0x40000000u  /* база user-кода (решение §12.1)   */

#define FD_MAX      16       /* слотов fd в одной задачи (fd[FD_MAX])  */
#define CWD_MAX     128      /* рабочий каталог задачи: ≤ 127 + NUL    */

enum task_state {
    TASK_FREE = 0,           /* слот не занят                          */
    TASK_READY,              /* ждёт очереди процессора                */
    TASK_RUNNING,            /* исполняется прямо сейчас               */
    TASK_BLOCKED,            /* ждёт события (exit ребёнка, ввод)      */
    TASK_ZOMBIE,             /* завершился, ждёт reap в wait()         */
};

struct task {
    int32_t  pid, ppid;
    enum task_state state;
    uint32_t *pd;            /* page directory (физ = вирт, identity)  */
    void    *kstack;         /* 8 КиБ под ядерный стек (NULL у задачи 0)*/
    uint32_t kstack_top;     /* верх стека = то, что кладём в TSS.esp0 */
    uint32_t ksp;            /* сохранённый ESP внутри switch_to       */
    int      exit_code;
    int      discard_chain;  /* бросить цепочку вызовов при следующем
                              * schedule() — так работают exit и execve */
    struct vfs_file *fd[FD_MAX]; /* таблица fd: NULL = свободен; 0..2 —
                              * обычные объекты (TTY), заполняются при
                              * spawn (см. task_init_stdio)            */
    void    *block_obj;      /* на чём спит BLOCKED-задача: объект
                              * события (struct pipe *) или NULL. Ждущие
                              * wait() указатель не ставят — их будит
                              * task_exit ребёнка напрямую (Этап 9)    */
    char     cwd[CWD_MAX];   /* рабочий каталог: абсолютный нормализо-
                              * ванный путь; chdir меняет (Этап 9)     */
    int32_t  uid, gid;       /* эффективные учётные записи (Этап 10):
                              * uid = КЕМ считается задача (0 = root) —
                              * от него зависят привилегии; наследуются
                              * fork, меняет setuid — «сессия» login'а  */
    int32_t  ruid;           /* реальный uid (§12.19): КТО запустил.
                              * exec файл с S_ISUID меняет ТОЛЬКО uid —
                              * su/rudo по ruid узнают вызывающего.
                              * SIMPLIFIED: два uid вместо ruid/euid/suid*/
    uint64_t wake_jiffies;   /* ЭТАП 10: срок пробуждения nanosleep.
                              * Блокируется на объекте TASK_ON_TIMER —
                              * тик таймера сам будит таких (sched.c)    */
    char     comm[16];       /* ЭТАП 11: «как зовут» исполняемый образ —
                              * basename пути (/bin/ls → "ls"). Нужен
                              * только для /proc/PID и ps: ни ядро, ни
                              * libc по нему НЕ работают (имена — забота
                              * /etc/passwd, §12.5 п. 25)               */
    int      killed;         /* ПРЕРЫВАНИЕ (Ctrl+C): задача помечена к
                              * завершению. Выставляет task_interrupt_job,
                              * задача умирает сама на ближайшей границе —
                              * в цикле ожидания или в sched_maybe_switch.
                              * Флаг вместо чужого task_exit: убить задачу
                              * из IRQ чужой цепочки = потерять EOI/кадр. */
};

/* Код выхода при прерывании: 128+SIGINT — та же конвенция, что у sh
 * (см. handle_exception и docs §14.9). */
#define TASK_EXIT_INTERRUPTED 130

/* Маркер объекта сна по времени: block_obj == TASK_ON_TIMER означает
 * «сплю до wake_jiffies», а не «сплю на пайпе/строке». Отдельное поле
 * состояния не заводим — один указатель и так различает причины. */
#define TASK_ON_TIMER ((void *)1)

/* Таблица задач открыта для task.c (wait/форк ходят по детям напрямую:
 * TASK_MAX = 16 — обход дешевле, чем индексы и связи). */
extern struct task task_table[TASK_MAX];

/* --- планировщик (kernel/proc/sched.c) --------------------------------- */
void sched_init(void);                  /* задача 0 = kmain, таблица, esp0 */
void sched_timer(struct irq_frame *f);  /* квант: need_resched из ring 3   */
void sched_maybe_switch(struct irq_frame *f); /* ЕДИНСТВЕННАЯ точка свитча в IRQ:
                                              * переключает только кадры из
                                              * ring 3 (гейт по CS)          */
void schedule(void);                    /* выбор следующего + switch_to    */
void sched_yield(void);                 /* добровольная уступка (tty и др.) */
void sched_wake(struct task *t);        /* BLOCKED → READY                 */
int  sched_any_ready(void);             /* есть ли READY кроме текущей —
                                         * ею пользуется idle-цикл task 0
                                         * (task_wait_idle, Этап 10)       */
void sched_wake_timers(void);           /* проспавшие по сроку → READY;
                                         * зовётся из sched_timer (IRQ0)   */
int  sched_active(void);                /* планировщик уже запущен?        */
struct task *task_current(void);
int  task_current_pid(void);
struct task *task_alloc(void);          /* слот + новый pid, или NULL      */
struct task *task_by_pid(int pid);

/* Выставить comm = basename(path): "/bin/ls" → "ls". Длина обрезается
 * до sizeof(comm)-1 — как в Linux, где comm это 16 байт с NUL. */
void task_set_comm(struct task *t, const char *path);
void task_release(struct task *t);      /* слот → FREE                     */

/* --- операции над задачами (kernel/proc/task.c) ------------------------- */
/* argv = NULL → эмулируется «/путь» (argc = 1). Указатели в argv берутся
 * из памяти ЗАВОДЯЩЕГО (kmain/шелл): elf_load успевает скопировать их
 * в новый стек за время вызова — как в реальном execve. */
int  task_spawn(const char *path, char *const argv[]); /* запуск «init» → sh */
int  task_fork(struct irq_frame *f);    /* SYS_fork: клон текущей          */
int  task_execve(const char *upath, char *const *uargv);  /* SYS_execve    */
void task_exit(int code);               /* SYS_exit: → ZOMBIE, не возвр.   */
int  task_wait(int upid, int *ustatus); /* waitpid: reap зомби, иначе блок */
/* Прервать «foreground job» — детей задачи, которая сейчас ждёт в wait()
 * (см. docs §14.9). Зовётся из IRQ1 по Ctrl+C: только выставляет killed
 * и будит BLOCKED-детей, само убийство — на границах самой задачи. */
void task_interrupt_job(void);
/* То же, что task_wait, но для ЗАДАЧИ 0: она НЕ уходит в BLOCKED, а
 * работает как idle-процесс — уступает READY-задачам и спит на hlt,
 * когда не спит никто. Пока task 0 живёт, pick() всегда найдёт кого
 * запустить → паника «no runnable task» возможна только при настоящем
 * баге (Этап 10, см. §12.5). */
int  task_wait_idle(int upid, int *ustatus);

/* Положить в fd[0..2] статические объекты stdin/stdout (syscall.c) и
 * выставить cwd = "/". Вызывается при spawn и для задачи 0 (sched_init);
 * fork копирует оба поля сам. */
void task_init_stdio(struct task *t);

#endif /* REDCATOS_TASK_H */
