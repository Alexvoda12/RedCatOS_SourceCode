;==============================================================================
; entry.asm — точка входа ядра RedCatOS (Этап 3)
;==============================================================================
;
; stage2 заканчивается так: EBP = &boot_info, EAX = entry, jmp EAX.
; Значит, сюда мы приходим с:
;   · ring 0, 32 бит, paging ON (identity 64 МиБ);
;   · EBP → struct boot_info (физ. 0x0500);
;   · стек — тот, что поднял stage2 (0x9C000);
;   · IF = 0 (прерывания выключены — IDT ещё не построена).
;
; Что делает entry.asm, В ЭТОМ ПОРЯДКЕ (порядок важен!):
;   1. Свой стек (.bss) — не зависим от stage2.
;   2. Сохранить boot_info (EBP) в ESI: пока EBP не трогаем, а BSS-очистка
;      ниже пишет ровно в тот регион, где лежит стек — очищать стек
;      с уже положенным в него значением нельзя.
;   3. Обнулить .bss (C-код считает глобальные переменные нулевыми —
;      это требование C, загрузчик bss не грузит вовсе).
;   4. gdt_init() — забрать GDT у stage2 (у нас своя, «настоящая»).
;   5. kmain(boot_info).
;
; Секция .text.entry лежит ПЕРВОЙ в kernel.ld — поэтому образ ядра
; начинается с _start, и stage2 может прыгать на 0x100000 без уточнений.
;==============================================================================

        bits 32

section .text.entry
        global _start
        extern kmain
        extern gdt_init
        extern __bss_start
        extern __bss_end

STACK_SIZE equ 16384              ; 16 КиБ — щедро для учебного ядра

_start:
        cli                       ; прерывания запретили в stage2, подтверждаем
        mov  esp, stack_top
        cld                       ; std-режим запрещён: stosb должен идти вперёд

        ; Шаг 2: спасаем boot_info. ESI в cdecl — сохраняемое callee'ом
        ; регистр, так что gdt_init его не тронет, а kmain получит аргументом.
        mov  esi, ebp
        xor  ebp, ebp             ; чистый кадр для C (backtrace-ы)

        ; Шаг 3: .bss → нули. Стек тут же, но он ещё пуст (ни одного push),
        ; кроме... мы его только что настроили — чистка ничего не ломает.
        mov  edi, __bss_start
        mov  ecx, __bss_end
        sub  ecx, edi             ; байтов = конец - начало
        xor  eax, eax
        rep  stosb

        ; Шаг 4: собственная GDT (структура в kernel/arch/gdt.c)
        call gdt_init

        ; Шаг 5: kmain(boot_info)
        push esi
        call kmain
        add  esp, 4

        ; kmain не должен возвращаться, но на будущее — честная петля.
.hang:  cli
        hlt
        jmp  .hang

section .bss
        align 16
stack_bottom:
        resb STACK_SIZE
        global stack_top             ; sched.c: верх стека задачи 0 (TSS.esp0)
stack_top:
