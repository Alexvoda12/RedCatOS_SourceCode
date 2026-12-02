/* kpanic.h — аварийная остановка.
 *
 * panic() печатает сообщение и навсегда останавливает машину (cli;hlt).
 * Это НЕ восстановление после ошибки — в ядре учебного проекта мы честно
 * признаём фатальность и даём человеку прочитать лог.
 */
#ifndef REDCATOS_KPANIC_H
#define REDCATOS_KPANIC_H

void panic(const char *fmt, ...);

#endif /* REDCATOS_KPANIC_H */
