/* port.h — ввод-вывод через порты x86 (in/out).
 *
 * В защищённом режиме доступ к портам — это отдельные инструкции,
 * и только ring 0 может их выполнять. Ядро «говорит с железом» именно так:
 * клавиатура, PIC, PIT, COM1, VGA-CRTC — всё через порты.
 */
#ifndef REDCATOS_PORT_H
#define REDCATOS_PORT_H

#include "types.h"

/* Побайтовый вывод/ввод.
 * Ключевые ограничения GCC-инлайн-ассемблера:
 *   "a"(val)   → значение обязано быть в AL/AX/EAX (соглашение для out);
 *   "Nd"(port) → номер порта: либо в DX, либо (если он умещается в байт)
 *                немедленный операнд — так gcc экономит mov в dx.
 *   "=a"(r)    → результат возвращаем в AL (выводная операнда).
 */
static inline void outb(uint16_t port, uint8_t val)
{
    __asm__ volatile("outb %0, %1" : : "a"(val), "Nd"(port));
}

static inline uint8_t inb(uint16_t port)
{
    uint8_t ret;
    __asm__ volatile("inb %1, %0" : "=a"(ret) : "Nd"(port));
    return ret;
}

static inline void outw(uint16_t port, uint16_t val)
{
    __asm__ volatile("outw %0, %1" : : "a"(val), "Nd"(port));
}

/* 16-битный ввод — читаем канал данных ATA (порт 0x1F0). Данные на диске
 * хранятся по словам, и inw в цикле вдвое экономит обращений к порту
 * по сравнению с двумя inb. */
static inline uint16_t inw(uint16_t port)
{
    uint16_t ret;
    __asm__ volatile("inw %1, %0" : "=a"(ret) : "Nd"(port));
    return ret;
}

/* 32-битный вывод (Этап 11): выключение питания через Bochs/QEMU-
 * совместимый порт 0xB004 и запись адреса в конфигурационный адресный
 * регистр PCI (0xCF8) — обе в arch/power.c. */
static inline void outl(uint16_t port, uint32_t val)
{
    __asm__ volatile("outl %0, %1" : : "a"(val), "Nd"(port));
}

/* 32-битный ввод (Этап 12.14): ответ PCI на запись адреса в 0xCF8
 * приходит через порт 0xCFC. Нужен, чтобы узнать базу регистров питания
 * ACPI (PMBASE), а не подставлять её в слепую. */
static inline uint32_t inl(uint16_t port)
{
    uint32_t ret;
    __asm__ volatile("inl %1, %0" : "=a"(ret) : "Nd"(port));
    return ret;
}

/* Задержка ~1 мкс: пишем в «заглушку» 0x80 — легаси-порт, который
 * существует именно для таких пауз при программировании PIC/PIT. */
static inline void io_wait(void)
{
    outb(0x80, 0);
}

#endif /* REDCATOS_PORT_H */
