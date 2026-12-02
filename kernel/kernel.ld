/* kernel.ld — линковочный скрипт ядра RedCatOS.
 *
 * ГЛАВНОЕ ПРАВИЛО: ядро линкуется по адресу 0x100000, и это же — его
 * физический адрес (identity-mapping, решение §11.5). Никаких переездов
 * и пересчётов reloc'ов не будет — весь код работает с «настоящими»
 * адресами, что сильно упрощает отладку в GDB и чтение дампов.
 *
 * Порядок секций важен:
 *   .text.entry ПЕРВАЯ — образ (kernel.bin) начинается с _start,
 *   и stage2 может бездумно прыгать на 0x100000 (см. mkimage.py).
 *
 * Символы __kernel_start/__kernel_end — «свободная память начинается
 * отсюда» для PMM (Этап 4).
 */

ENTRY(_start)

KERNEL_PHYS = 0x100000;

/* PHDRS — явное разделение сегментов ELF по правам: иначе ld склеит
 * всё в один RWX-сегмент и будет ругаться. На саму загрузку (у нас
 * плоский binary через objcopy) это не влияет — разделение нужно
 * только для «красоты» ELF и отладчика. */
PHDRS
{
    text  PT_LOAD FLAGS(5);   /* 5 = R+X: код            */
    ro    PT_LOAD FLAGS(4);   /* 4 = R  : константы      */
    data  PT_LOAD FLAGS(6);   /* 6 = RW : данные + BSS   */
}

SECTIONS
{
    . = KERNEL_PHYS;

    __kernel_start = .;

    .text : ALIGN(16)
    {
        *(.text.entry)             /* entry.asm — обязан быть первым! */
        *(.text)
        *(.text.*)
    } :text

    .rodata : ALIGN(16)
    {
        *(.rodata)
        *(.rodata.*)
    } :ro

    .data : ALIGN(16)
    {
        *(.data)
        *(.data.*)
    } :data

    .bss : ALIGN(16)
    {
        __bss_start = .;
        *(.bss)
        *(.bss.*)
        *(COMMON)
        . = ALIGN(4);
        __bss_end = .;
    } :data

    __kernel_end = .;

    /DISCARD/ :
    {
        *(.comment)
        *(.note*)
        *(.eh_frame*)
    }
}
