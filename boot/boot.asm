;==============================================================================
; boot.asm — Этап 2: загрузчик RedCatOS, часть 1 (MBR, ровно 512 байт)
;==============================================================================
;
; Что делает (см. docs/01-architecture.md §4):
;   1. Нормализует сегменты (BIOS может вызвать нас как 07C0:0000).
;   2. Запрашивает у BIOS геометрию диска (INT 13h AH=08h: сколько
;      секторов на трек и сколько головок).
;   3. Читает stage2 (16 секторов) в 0x0000:0x8000.
;   4. Читает заголовок ядра (LBA 17) в 0x0500, проверяет магию и размер.
;   5. Читает ядро в «низкий» стейджинг 0x20000 — почему низко, а не
;      сразу на 1 МиБ: буфер INT 13h задаётся парой segment:offset, и
;      надёжно писать выше ~1 МиБ BIOS не умеет. Поднять ядро на место
;      (memcpy на 0x100000) — уже задача stage2 в protected mode.
;   6. Передаёт управление stage2, номер диска — в DL.
;
; Почему CHS (AH=02h), а не LBA (AH=42h):
;   Расширения INT 13h (AH=41h/42h) не обязательны по спецификации.
;   SeaBIOS, например, ЯВНО ИХ ОТКЛЮЧАЕТ для El Torito-эмулируемого диска
;   (src/disk.c: «if (regs->ah > 0x16) ... Only old-style commands
;   supported») — то есть при загрузке с ISO-образа LBA-путь не работает
;   вовсе, и MBR падал с «ERR: no INT13h LBA». Читаем только по CHS:
;   он обязателен у любого BIOS. // SIMPLIFIED: работает, пока образ
;   мелкий — лимит CHS (1024 цилиндра × 256 голов × 63 сектора) нас
;   не касается, большие диски загрузчик не обслуживает.
;
; Сборка:  nasm -f bin boot/boot.asm -o boot/boot.bin
;==============================================================================

        bits 16
        org  0x7C00                ; BIOS загружает MBR именно сюда

; --- контракт памяти (один раз задан здесь, ниже не меняется) ---------------
STAGE2_OFFSET   equ 0x8000         ; stage2: 0x8000..0x9FFF (8 КиБ)
STAGE2_SECTORS  equ 16             ; = 8 КиБ
STAGE2_MAGIC    equ 0x32534445     ; 'EDS2' — контрольная метка stage2
BOOTINFO_ADDR   equ 0x0500         ; сюда кладём заголовок ядра для stage2
KERNEL_STAGING  equ 0x20000        ; стейджинг ядра: 0x20000..0x7FFFF
MAX_KERNEL_SIZE equ 0x60000        ; предел стейджинга: 384 КиБ
HEADER_LBA      equ 17             ; LBA заголовка ядра
KERNEL_LBA      equ 18             ; LBA образа ядра
MAGIC           equ 0x31554445     ; 'EDU1' — магия заголовка ядра

;==============================================================================
start:
        ; BIOS мог перейти сюда по 07C0:0000 — делаем дальний прыжок на
        ; сегмент 0, чтобы все дальнейшие адреса были чисто линейными.
        jmp 0x0000:normalized
normalized:
        cli                        ; запрещаем прерывания на время настройки
        xor  ax, ax
        mov  ds, ax                ; DS = ES = SS = 0
        mov  es, ax
        mov  ss, ax
        mov  sp, 0x7C00            ; стек растёт вниз от MBR
        sti                        ; прерывания можно вернуть: стек готов
        cld                        ; stos/lodsd — вперёд
        mov  [boot_drive], dl      ; DL = номер диска от BIOS (0x80 = 1-й HDD)

        mov  si, msg_banner
        call puts10                ; печать через BIOS: видно в VGA-окне сразу

;--- 1. Геометрия диска: INT 13h AH=08h -------------------------------------
; Выход: CH = младшие 8 бит последнего цилиндра, CL(биты 0..5) = секторов
; на трек, DH = последняя голова (0-based), DL = число дисков.
        mov  ah, 0x08
        mov  dl, [boot_drive]
        xor  di, di                ; ES:DI = таблица параметров (нужна флоппи)
        int  0x13
        jc   err_disk              ; диск не отдал геометрию — читать нечем
        and  cx, 0x3F              ; секторов на трек (и гасим CH)
        mov  [spt], cx
        xor  ah, ah                ; AH был 0x08 — обнуляем
        mov  al, dh                ; последняя голова
        inc  ax                    ; ... → число головок
        mov  [heads], ax

;--- 2. Читаем stage2: LBA 1, STAGE2_SECTORS секторов → 0x0000:0x8000 --------
        mov  ax, STAGE2_OFFSET >> 4    ; 0x8000 → сегмент 0x0800
        mov  es, ax
        xor  bx, bx                ; ES:BX = 0800:0000 = 0x8000
        xor  eax, eax
        inc  eax                   ; EAX = LBA 1
        mov  cx, STAGE2_SECTORS
        call read_sectors
        jc   err_disk

        ; страховка: не прыгнули ли мы в мусор?
        cmp  dword [STAGE2_OFFSET + 2], STAGE2_MAGIC   ; см. boot/stage2.asm
        jne  err_stage2

;--- 3. Читаем заголовок ядра: LBA 17 → 0x0050:0000 (=0x0500) ---------------
        mov  ax, BOOTINFO_ADDR >> 4    ; 0x0500 → сегмент 0x0050
        mov  es, ax
        xor  bx, bx
        mov  eax, HEADER_LBA
        mov  cx, 1
        call read_sectors
        jc   err_disk

        cmp  dword [BOOTINFO_ADDR], MAGIC    ; 'EDU1'?
        jne  err_header
        cmp  dword [BOOTINFO_ADDR + 8], MAX_KERNEL_SIZE
        ja   err_too_big             ; не влезает в стейджинг — вежливо откажем

;--- 4. Читаем ядро: LBA 18 → 0x20000, одним проходом ------------------------
; Число секторов пишется mkimage как dword; берём младшее слово — при
; // SIMPLIFIED это безопасно, пока ядро меньше 65536 секторов (32 МиБ).
        mov  ax, KERNEL_STAGING >> 4      ; сегмент 0x2000 (=0x20000)
        mov  es, ax
        xor  bx, bx
        mov  eax, KERNEL_LBA
        mov  cx, [BOOTINFO_ADDR + 12]     ; размер ядра в секторах
        call read_sectors
        jc   err_disk

        mov  si, msg_ok
        call puts10
        mov  dl, [boot_drive]       ; передаём номер диска дальше (на будущее)
        jmp  0x0000:STAGE2_OFFSET   ; ← весь stage2 начинается здесь

;==============================================================================
; read_sectors — прочитать CX секторов начиная с LBA EAX в буфер ES:0
;   Выход: CF=1, если BIOS сообщил об ошибке.
;   После каждого сектора сегмент буфера сдвигается на 32 параграфа = 512 байт,
;   поэтому смещение внутри сегмента всегда 0. BIOS по спецификации вправе
;   испортить AX/BX/CX/DX/SI/DI/BP — состояние держим в стеке и памяти.
;==============================================================================
read_sectors:
.next:  push cx
        call read_sector
        jc   .fail
        pop  cx
        inc  eax                   ; следующий LBA
        mov  bx, es
        add  bx, 512 >> 4          ; +32 параграфа = следующие 512 байт
        mov  es, bx
        loop .next                 ; CX-- и прыгаем, пока CX != 0
        ret
.fail:  pop  cx
        ret                        ; CF=1 остаётся от int 13h

;==============================================================================
; read_sector — прочитать ОДИН сектор по CHS через INT 13h AH=02h
;   Вход:  EAX = LBA, буфер в ES:BX (!). Смещение именно BX: DI у AH=02h
;          ни при чём — DI BIOS использует только у AH=08h (таблица
;          параметров флоппи). Этап 12 честно поймал и эту путаницу.
;   Выход: CF=1 при ошибке BIOS (AH = код ошибки).
;
;   Перевод LBA → CHS:
;     сектор = LBA % spt + 1
;     врем   = LBA / spt
;     голова = врем % heads
;     цилиндр= врем / heads
;   Формат регистров BIOS: CH = цилиндр[7:0], CL[5:0] = сектор,
;   CL[7:6] = цилиндр[9:8], DH = голова, DL = номер диска.
;==============================================================================
read_sector:
        push eax                   ; BIOS может испортить AX — LBA бережём в стеке
        xor  edx, edx
        div  word [spt]            ; AX = LBA/spt, DX = LBA%spt
        inc  dx                    ; номер сектора (нумерация с 1)
        mov  cl, dl                ; ... он не больше 63, старшие биты CL = 0
        xor  dx, dx
        div  word [heads]          ; AX = цилиндр, DX = голова
        mov  ch, al                ; цилиндр[7:0]
        ror  ah, 2                 ; цилиндр[9:8] → биты 6..7 (CL уже готов)
        or   cl, ah
        mov  dh, dl                ; голова
        mov  dl, [boot_drive]
        mov  ax, 0x0201            ; AH=02h чтение, AL=1 сектор
        xor  bx, bx                ; смещение буфера всегда 0 (сдвигаем сегмент)
        int  0x13
        pop  eax
        ret

;==============================================================================
; puts10 — вывести ASCIIZ-строку из SI через BIOS (INT 10h, AH=0Eh)
; Работает сразу после Power-On, ничего инициализировать не надо.
;==============================================================================
puts10:
        lodsb
        test al, al
        jz   .done
        mov  ah, 0x0E             ; teletype output
        mov  bx, 0x0007           ; обычная серая страница
        int  0x10
        jmp  puts10
.done:  ret

;--- пути ошибок: печатаем и умираем (cli+hlt), мигать не будем -------------
; ВАЖНО: каждая метка должна сама прыгать в fatal. Писать «mov si, X; jmp
; fatal» ОДНОЙ строкой нельзя — в NASM ';' начинает КОММЕНТАРИЙ, jmp
; отбрасывается, и все метки проваливаются в последнюю: любая ошибка
; печатала бы «ERR: kernel too big». Этап 12 поймал именно это.
err_no_lba:  mov si, msg_err_lba
             jmp fatal
err_disk:    mov si, msg_err_disk
             jmp fatal
err_stage2:  mov si, msg_err_st2
             jmp fatal
err_header:  mov si, msg_err_hdr
             jmp fatal
err_too_big: mov si, msg_err_big
             jmp fatal
fatal:
        call puts10                ; увидим в VGA-окне даже без serial
.hang:  cli
        hlt
        jmp  .hang

;==============================================================================
; Данные MBR (в пределах 510 байт; байты 510..511 = подпись 0x55AA)
;==============================================================================
boot_drive:     db 0
spt:            dw 0               ; секторов на трек   (из AH=08h)
heads:          dw 0               ; число головок      (из AH=08h)

msg_banner:     db "RedCatOS MBR", 13, 10, 0
msg_ok:         db "ok", 13, 10, 0
msg_err_lba:    db "ERR: no geometry", 0
msg_err_disk:   db "ERR: disk read", 0
msg_err_st2:    db "ERR: stage2 magic", 0
msg_err_hdr:    db "ERR: kernel header", 0
msg_err_big:    db "ERR: kernel too big", 0

;--- MBR: код + данные + подпись ----------------------------------------------
; Байты 0x1BE..0x1FD — таблица разделов MBR. Её пишет tools/mkimage.py,
; поэтому загрузчику в неё ЛЕЗТЬ ЗАПРЕЩЕНО: следующая строка заставит nasm
; упасть, если код+данные вылезут за 0x1BE (446 байт). А таблица нужна
; не «для красоты»: SeaBIOS при El Torito-эмуляции берёт геометрию диска
; именно из CHS последнего сектора раздела 0 (src/cdrom.c:
; CDEmu.chs = mbr->partitions[0].last). Без неё AH=08h вернёт spt=0,
; и наш read_sector уйдёт в деление на ноль — так и зависал ISO на Этапе 12.
        times 0x1BE - ($ - $$) db 0
        times 0x1FE - ($ - $$) db 0   ; 64 байта под 4 записи разделов
        dw   0xAA55                   ; подпись: без неё BIOS не загрузит
