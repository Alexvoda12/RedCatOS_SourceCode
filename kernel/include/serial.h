/* serial.h — COM1 (16550 UART): главный канал отладки.
 *
 * В QEMU запускается с `-serial stdio`, поэтому всё, что мы пишем сюда,
 * появляется в терминале хоста. Это удобнее VGA-окна: логи можно grep'ать,
 * а при падении ядра дамп регистров гарантированно доживёт до хоста.
 * Инициализацию COM1 уже делал stage2 — здесь мы «забираем» драйвер на
 * себя (повторная настройка безвредна и делает драйвер самодостаточным).
 */
#ifndef REDCATOS_SERIAL_H
#define REDCATOS_SERIAL_H

#include "types.h"

void serial_init(void);              /* 115200 8N1, без прерываний UART  */
void serial_putc(char c);            /* поллинг LSR: ждём, пока буфер пуст */
void serial_write(const char *s);

#endif /* REDCATOS_SERIAL_H */
