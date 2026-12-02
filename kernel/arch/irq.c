/* irq.c — диспетчер прерываний: единственная точка, куда ведут все 48 векторов.
 *
 * Работа диспетчера:
 *   vec < 32  → исключение CPU. #BP (3) — точка останова, не фатальна,
 *               всё остальное = дамп регистров + panic (см. docs §6.1).
 *   vec 32..47 → «наш» обработчик из таблицы (таймер, клавиатура),
 *               затем обязательно EOI в PIC — без него PIC перестаёт
 *               слать прерывания этого уровня вообще (классическая
 *               загадка «таймер молчит»).
 */
#include "irq.h"
#include "pic.h"
#include "kprintf.h"
#include "kpanic.h"
#include "kdb.h"
#include "gdt.h"
#include "task.h"
#include "syscall.h"

#define MAX_VEC 48

static irq_handler_t handlers[MAX_VEC];

void irq_register(int vec, irq_handler_t h)
{
    if (vec >= 32 && vec < MAX_VEC)
        handlers[vec] = h;
}

/* Имена исключений — по Intel SDM, таблица 6-1. Причина держать её рядом:
 * "page fault at ..." без имени причины почти бесполезна. */
static const char *const exception_names[32] = {
    "divide error", "debug", "NMI", "breakpoint", "overflow",
    "bound range", "invalid opcode", "device not available",
    "double fault", "coprocessor overrun", "invalid TSS",
    "segment not present", "stack fault", "general protection",
    "page fault", "reserved", "x87 FPU", "alignment check",
    "machine check", "SIMD FPU", "virtualization", "control protection",
};

static void handle_exception(struct irq_frame *f)
{
    /* #BP — это int3: точка останова отладчика. Она НЕ фатальна,
     * мы её используем как «живой тест», что IDT работает (см. kmain). */
    if (f->vec == 3) {
        klog("breakpoint (int3) at eip=%08x - ignored", f->eip);
        return;
    }

    /* Дамп регистров делает KDB (общий с Ctrl+Alt+D формат — одна функция
     * вместо двух копий кода), дальше — либо смерть процесса, либо panic. */
    kdb_dumpf(f, "EXCEPTION %u: %s", f->vec,
              f->vec < 32 ? exception_names[f->vec] : "reserved");

    /* Исключение пришло из ring 3 — упал ПРОЦЕСС, а не ядро: убиваем
     * виновника (exit-код 128+N — та же конвенция, что у sh для сигналов)
     * и даём system'у жить дальше. SIMPLIFIED: настоящие ядра тут ещё
     * доставляют SIGSEGV владельцу; у нас родителю просто вернётся
     * ненулевой код в wait(). */
    if ((f->cs & 3) == 3) {
        klog("proc: killing pid %d: exception %u",
             task_current_pid(), f->vec);
        task_exit(128 + (int)f->vec);   /* не возвращается */
    }

    panic("halted after exception %u", f->vec);
}

void irq_dispatch(struct irq_frame *f)
{
    if (f->vec < 32) {
        handle_exception(f);
        return;
    }

    /* Syscall — НЕ из таблицы IRQ-обработчиков: вектор 0x80 вне диапазона
     * 32..47, и у него нет PIC-EOI (это не прерывание, а int из ring 3). */
    if (f->vec == 0x80) {
        syscall_dispatch(f);
        /* Кадр int 0x80 собран из ring 3 → гейт в sched_maybe_switch
         * проходит: execve отдаёт discard_chain, задача уходит. */
        sched_maybe_switch(f);
        return;
    }

    irq_handler_t h = handlers[f->vec];
    if (h)
        h(f);

    pic_eoi(f->vec);

    /* ЕДИНСТВЕННАЯ точка переключения из прерываний (см. sched.c).
     * Передаём f дальше: sched_maybe_switch смотрит на CS кадра и
     * переключает только возвраты в ring 3. Квант (need_resched)
     * выставляет sched_timer — тому нужен свой кадр таймера. */
    if (f->vec == 32)
        sched_timer(f);
    sched_maybe_switch(f);
}
