/* pipe.c — реализация анонимного канала (Этап 9).
 *
 * Здесь только «физика» кольцевого буфера и сон на объекте; политика
 * (как концы попадают в fd, что делает fork) живёт в syscall.c/task.c.
 *
 * ГЛАВНЫЕ ТОНКОСТИ:
 *   1. Один слот кольца держим всегда «пустым»: full и различимы без
 *      отдельного счётчика — классический приём кольцевых буферов.
 *   2. Будим спящих ПОСЛЕ каждой порции данных (а не в конце write):
 *      иначе deadlock — писатель уснёт на полном буфере, а читатель,
 *      которого он «дожидался», спит и не разбудится.
 *   3. Сон без irq_save безопасен: между «проверил условие» и
 *      schedule() никто не подсунется — ядро не прерывается на квант
 *      (прерывание таймера смотрит на CS: только ring 3 уходит в
 *      sched_maybe_switch). Это свойство ядра non-preemptive (§6.6).
 */
#include "pipe.h"
#include "vfs.h"
#include "heap.h"
#include "string.h"
#include "task.h"
#include "syscall.h"                 /* EPIPE */
#include "kprintf.h"

/* Разбудить всех, кто спит на ЭТОМ объекте (block_obj == p). Обход
 * таблицы задач: TASK_MAX = 16 — дешевле, чем вести списки ожидания,
 * и не надо ничего вынимать из спящей задачи. Spuriousrious-пробуждения
 * допустимы: каждый цикл while (...) перепроверяет своё условие. */
static void pipe_wake_all(struct pipe *p)
{
    for (int i = 0; i < TASK_MAX; i++) {
        struct task *t = &task_table[i];
        if (t->state == TASK_BLOCKED && t->block_obj == p)
            sched_wake(t);
    }
}

static int pipe_empty(const struct pipe *p) { return p->head == p->tail; }
static int pipe_full(const struct pipe *p)
{
    return ((p->head + 1) % PIPE_BUF_SIZE) == p->tail;
}

/* Готов ли read к немедленному возврату (Этап 27, SYS_POLL): данные есть
 * или писателей нет вовсе (тогда read вернёт 0 = EOF — это тоже «готово»). */
int pipe_ready(const struct pipe *p)
{
    return !pipe_empty(p) || p->writers == 0;
}

/* Общий «сон на пайпе»: текущая задача → BLOCKED, указатель объекта в
 * task.block_obj, свитч. Будит pipe_wake_all из read/write/release. */
static void pipe_sleep(struct pipe *p)
{
    struct task *self = task_current();
    self->state = TASK_BLOCKED;
    self->block_obj = p;
    schedule();

    /* Пробудился раньше срока? Если это Ctrl+C (§14.9) — умираем здесь:
     * все ожидания на пайпе идут через эту функцию, одного места хватает. */
    if (self->killed)
        task_exit(TASK_EXIT_INTERRUPTED);
}

/* --- создание концов ------------------------------------------------------- */

int pipe_open(struct vfs_file **rd_out, struct vfs_file **wr_out)
{
    struct pipe *p = (struct pipe *)kmalloc(sizeof(*p));
    if (!p)
        return -ENOMEM;
    memset(p, 0, sizeof(*p));
    p->readers = 1;                    /* по одному концу каждого типа */
    p->writers = 1;

    struct vfs_file *rd = (struct vfs_file *)kmalloc(sizeof(*rd));
    struct vfs_file *wr = (struct vfs_file *)kmalloc(sizeof(*wr));
    if (!rd || !wr) {
        if (rd) kfree(rd);
        if (wr) kfree(wr);
        kfree(p);
        return -ENOMEM;
    }
    memset(rd, 0, sizeof(*rd));
    memset(wr, 0, sizeof(*wr));
    rd->kind   = FILE_PIPE;
    rd->access = ACC_R;                /* левый конец — только читать   */
    rd->refs   = 1;
    rd->pipe   = p;
    wr->kind   = FILE_PIPE;
    wr->access = ACC_W;                /* правый — только писать        */
    wr->refs   = 1;
    wr->pipe   = p;

    *rd_out = rd;
    *wr_out = wr;
    return 0;
}

void pipe_release(struct pipe *p, int was_writer)
{
    if (!p)
        return;
    if (was_writer)
        p->writers--;
    else
        p->readers--;
    /* Кто-то ждал «конца»: писателей — на EOF-условие (writers == 0 →
     * EPIPE), читателей — на данные (readers == 0 → EOF). */
    pipe_wake_all(p);
    if (p->readers == 0 && p->writers == 0)
        kfree(p);                      /* последняя пара концов ушла     */
}

/* --- чтение/запись --------------------------------------------------------- */

int pipe_read(struct pipe *p, void *buf, int len)
{
    while (pipe_empty(p)) {
        if (p->writers == 0)
            return 0;                  /* EOF: в пайп больше никто не пишет */
        pipe_sleep(p);                 /* разбудит писатель или закрытие    */
    }

    uint8_t *dst = (uint8_t *)buf;
    int n = 0;
    while (n < len && !pipe_empty(p)) {  /* «сколько есть» — как Linux,      */
        dst[n++] = p->buf[p->tail];      /* возврат длиннее len невозможен  */
        p->tail = (p->tail + 1) % PIPE_BUF_SIZE;
    }
    pipe_wake_all(p);                  /* место освободилось — бодрим пишущих */
    return n;
}

int pipe_write(struct pipe *p, const void *buf, int len)
{
    if (p->readers == 0)
        return -EPIPE;                 /* Linux: SIGPIPE + EPIPE. SIMPLIFIED */

    const uint8_t *src = (const uint8_t *)buf;
    int n = 0;
    while (n < len) {
        while (pipe_full(p)) {
            if (p->readers == 0)
                return n ? n : -EPIPE;   /* часть уже записана — вернуть её */
            pipe_sleep(p);
        }
        /* Порция: пишем, пока есть место и данные не кончились. */
        while (n < len && !pipe_full(p)) {
            p->buf[p->head] = src[n++];
            p->head = (p->head + 1) % PIPE_BUF_SIZE;
        }
        pipe_wake_all(p);              /* будим ЧИТАТЕЛЕЙ сразу после порции:
                                        * без этого deadlock (см. шапку)   */
    }
    return n;
}
