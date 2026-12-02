/* bootinfo.h — заголовок ядра в памяти: команда данных между этапами загрузки.
 *
 * Путь данных (Этап 4, расширен E820):
 *   mkimage.py пишет первые 16 байт на LBA 17
 *     → boot.asm читает их в физический адрес 0x0500 (real mode)
 *     → stage2 собирает карту памяти INT 15h E820 в 0x1000 и дописывает
 *       в boot_info поля e820_count (+16) и e820_ptr (+20)
 *     → stage2 ставит VBE-режим (INT 10h AX=4Fxx) и дописывает поля
 *       кадрового буфера fb_* (+24..43); режим не нашёлся — там нули
 *     → stage2 по полям переносит ядро на 0x100000, прыгает в entry
 *     → entry.asm сохраняет EBP (= 0x0500) и передаёт указатель в kmain().
 *
 * Итог: ядро узнаёт реальный объём RAM из первых рук, а не «гадая»
 * регистром CMOS или размером QEMU-флага -m, а адрес кадрового буфера
 * получает от BIOS, а не хардкодит (см. fb.c: «уровень 2»).
 */
#ifndef REDCATOS_BOOTINFO_H
#define REDCATOS_BOOTINFO_H

#include "types.h"

#define BOOTINFO_MAGIC 0x31554445u   /* 'EDU1' */

/* Биты «типа» в записи E820 (поле type). Встречаемые: 1 = usable RAM,
 * 2 = reserved, 3 = ACPI reclaimable, 4 = ACPI NVS, 5 = bad RAM. */
#define E820_USABLE 1

struct boot_info {
    uint32_t magic;      /*  0: BOOTINFO_MAGIC                                */
    uint32_t entry;      /*  4: адрес entry, на который прыгнул stage2        */
    uint32_t size;       /*  8: размер образа ядра в байтах (без паддинга)    */
    uint32_t sectors;    /* 12: размер в секторах (с паддингом до 512)        */
    uint32_t e820_count; /* 16: число записей E820 (заполняет stage2)         */
    uint32_t e820_ptr;   /* 20: физ. адрес таблицы записей (0x1000)          */
    /* --- VBE (уровень 2, заполняет stage2 после INT 10h AX=4Fxx) ----------
     * fb_addr == 0 означает «режим не нашли» — ядро остаётся в текстовом
     * режиме 80×25 (см. fb.c). Маски цветов нужны, потому что порядок
     * каналов в пикселе решает BIOS, а не мы: может быть и RGB, и BGR. */
    uint32_t fb_addr;    /* 24: физ. адрес LFB (0 = нет режима)               */
    uint32_t fb_pitch;   /* 28: байт в строке (>= ширина * bpp/8)             */
    uint16_t fb_width;   /* 32: пикселей по горизонтали                       */
    uint16_t fb_height;  /* 34: пикселей по вертикали                         */
    uint8_t  fb_bpp;     /* 36: бит на пиксель (32 или 24 — остальные бракуем)*/
    uint8_t  fb_red_pos; /* 37: сдвиг красного канала                         */
    uint8_t  fb_red_len; /* 38: ширина красного канала (бит)                  */
    uint8_t  fb_grn_pos; /* 39 */
    uint8_t  fb_grn_len; /* 40 */
    uint8_t  fb_blu_pos; /* 41 */
    uint8_t  fb_blu_len; /* 42 */
    uint8_t  fb_mode;    /* 43: номер VBE-режима (для лога)                   */
}; /* 44 байта: 16 — mkimage, 16..23 — stage2/E820, 24..43 — stage2/VBE */

/* Одна запись E820 — ровно 24 байта, как возвращает BIOS (PACKED обязателен:
 * без него gcc выровняет uint64 по 8 и разъедет всё на 4 байта). */
struct e820_entry {
    uint64_t base;    /* физический адрес начала диапазона    */
    uint64_t length;  /* длина в байтах                       */
    uint32_t type;    /* E820_USABLE и т.д.                   */
    uint32_t acpi;    /* расширенные атрибуты ACPI (24-й байт) */
} PACKED;

static inline const struct e820_entry *boot_e820(const struct boot_info *bi)
{
    return (const struct e820_entry *)(uintptr_t)bi->e820_ptr;
}

#endif /* REDCATOS_BOOTINFO_H */
