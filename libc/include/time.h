/* time.h — времена (Этап 10: только timespec для nanosleep).
 *
 * Поля в точности как в Linux на i386: time_t = long = 4 байта,
 * nsec — тоже long (4 байта). Поэтому ядро читает nanosleep-буфер как
 * два int32 и раскладывает их: [0] = секунды, [1] = наносекунды.
 *
 * SIMPLIFIED: clock_gettime/ gettimeofday нет — время системы умеет
 * только «спать до срока» (jiffies-таймер, 10 мс точности).
 */
#ifndef EDU_TIME_H
#define EDU_TIME_H

struct timespec {
    long tv_sec;      /* секунды                                */
    long tv_nsec;     /* наносекунды, 0 <= tv_nsec < 1000000000  */
};

/* Сколько наносекунд в одном тике системного таймера (PIT 100 Гц).
 * «Сон короче тика» в ядре превращается в 0 — это не ошибка, а
 * предел разрешения машинных часов. */
#define EDU_TICK_NS 10000000L

#endif /* EDU_TIME_H */
