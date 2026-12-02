;==============================================================================
; hello.S — первая пользовательская программа RedCatOS (Этап 7, пересобранный
;            на Этапе 8 через общую libc)
;==============================================================================
;
; Сознательно на ассемблере: своя libc появилась на Этапе 8, а здесь важно
; увидеть «голый» ABI системных вызовов:
;   EAX — номер syscall, EBX/ECX/EDX — аргументы, int 0x80, EAX — результат.
;
; Сценарий покрывает ВСЕ syscall'ы Этапа 7:
;   write → fork → [ребёнок] write, exit → [родитель] waitpid, write, exit.
;
; С Этапа 8 точка входа — НЕ _start, а main: общий _start из libc/src/
; start.asm сам читает argc/argv со стека, зовёт main и передаёт её
; возврат в exit(). Ребёнок показывает «старый» путь (сырой exit через
; int 0x80 — не возвращается), родитель — «новый» (return 0 из main).
;
; Собирается: nasm -f elf32 + ld -T user/user.ld (см. Makefile).
;==============================================================================
        bits 32
        global main

SYS_EXIT    equ 1
SYS_FORK    equ 2
SYS_WRITE   equ 4
SYS_WAITPID equ 7

section .text
main:
        ; write(1, msg_start, msg_start_len)
        mov  eax, SYS_WRITE
        mov  ebx, 1
        mov  ecx, msg_start
        mov  edx, msg_start_len
        int  0x80

        ; fork() — EAX: 0 у ребёнка, pid родителя у родителя
        mov  eax, SYS_FORK
        int  0x80
        test eax, eax
        jnz  .parent

        ; --- ребёнок (pid = parent+1) ---
        mov  eax, SYS_WRITE
        mov  ebx, 1
        mov  ecx, msg_child
        mov  edx, msg_child_len
        int  0x80

        mov  eax, SYS_EXIT            ; exit(0)
        xor  ebx, ebx
        int  0x80
        ; сюда исполнение не вернётся: task_exit() зомби и свитчит

.parent:
        ; waitpid(-1, &status, 0): -1 = ждать любого ребёнка
        mov  eax, SYS_WAITPID
        mov  ebx, -1
        mov  ecx, status              ; сюда ядро положит код выхода
        xor  edx, edx                 ; flags: не используются (SIMPLIFIED)
        int  0x80

        mov  eax, SYS_WRITE
        mov  ebx, 1
        mov  ecx, msg_parent
        mov  edx, msg_parent_len
        int  0x80

        xor  eax, eax             ; return 0 → _start (libc) → exit(0)
        ret                       ; «новый» путь выхода процесса

; Строки — в отдельной секции: ld вынесет их в свой PT_LOAD, и загрузчик
; (elf.c) покажет многосегментную ELFку даже на таком крошечном примере.
section .rodata
msg_start:      db "hello from ring 3", 10
msg_start_len   equ $ - msg_start
msg_child:      db "hello from child", 10
msg_child_len   equ $ - msg_child
msg_parent:     db "parent: child reaped", 10
msg_parent_len  equ $ - msg_parent

section .bss
align 4
status:         resd 1               ; int для waitpid(...)
