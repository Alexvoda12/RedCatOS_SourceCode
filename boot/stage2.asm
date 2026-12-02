;==============================================================================
; stage2.asm — Этап 2: загрузчик RedCatOS, часть 2 (real mode → protected mode)
;==============================================================================
;
; Загружается boot.asm по адресу 0x8000. Порядок работы (и почему именно
; такой — см. docs/01-architecture.md §4):
;
;   1. COM1 (115200 8N1) — ранний канал отладки, работает и в real mode.
;   2. A20: тест → контроллер 0x92 → (фолбэк) контроллер клавиатуры 8042.
;      Без A20 адрес 0x100000 «заворачивается» в 0x000000 — ядро невозможно
;      разместить выше 1 МиБ, а мы это делаем.
;   3. E820 (INT 15h): карта памяти BIOS → буфер 0x1000 + поля boot_info
;      (+16 count, +20 ptr). Этап 4 (PMM) строит битмапу именно по ней.
;   4. VBE (INT 10h AX=4Fxx): графический режим с линейным буфером →
;      поля boot_info fb_* (+24..43). Это «уровень 2»: без пикселей
;      консоль не нарисует Unicode-глифы (см. fb.c). Пока мы в real mode,
;      поэтому СТавим режим здесь — после входа в PM BIOS уже недоступен.
;      Не нашли режим → поля нулевые, ядро остаётся в текстовом 80×25.
;   5. GDT (flat model: base=0, limit=4GiB) + переход в ring 0, 32 бит.
;   6. Проверка заголовка ядра, перенос ядра 0x20000 → 0x100000 (memcpy).
;   7. Начальные страницы: PSE (4 МиБ страницы) — identity-map первых 64 МиБ.
;      Один directory на 16 записей вместо 16 page table по 1024 записи:
;      кода на порядок меньше, а для «первого приближения» быстрее в 4 раза.
;      Этап 4 достроит полноценные 4-КиБ таблицы поверх этой заглушки.
;   8. Включение CR0.PG, дальний прыжок (сбрасывает очередь выборки),
;      передача управления entry ядра: EBP = &boot_info.
;
; Контракт с ядром:
;   · EBP → буфер 0x0500 (struct boot_info: первые 16 байт — mkimage,
;     поля e820_count/e820_ptr — дописаны нами, см. bootinfo.h)
;   · EAX = entry ядра (мы просто jmp eax)
;   · стек: 0x9C000, растёт вниз; под ним 0x90000 занята page directory
;   · IF=0 (прерывания запрещены — ядро включит их само, когда будет IDT)
;
; Сборка:  nasm -f bin boot/stage2.asm -o boot/stage2.bin
;==============================================================================

        bits 16
        org  0x8000

; --- адреса (не менять — согласованы с boot.asm и docs §5.1) ---------------
KERNEL_PHYS     equ 0x100000       ; финальный адрес ядра
STAGING         equ 0x20000        ; откуда boot.asm привёз ядро
BOOTINFO        equ 0x0500         ; заголовок ядра (magic, entry, size, sectors)
PD_ADDR         equ 0x90000        ; начальная page directory (identity-map)
STACK_TOP       equ 0x9C000        ; верхушка стека stage2/ядра (EBDA ≈ 0x9FC00)
MAGIC           equ 0x31554445     ; 'EDU1'

;------------------------------------------------------------------------------
; Точка входа. Первые 6 байт: короткий прыжок + магия — boot.asm проверяет
; именно dword по адресу 0x8002 (см. cmp dword [STAGE2_OFFSET+2] в boot.asm).
;------------------------------------------------------------------------------
stage2_start:
        jmp   short .real_entry    ; EB 04 — перепрыгиваем метку
        dd    0x32534445           ; 'EDS2' — «stage2 здесь», не мусор
.real_entry:
        cli
        xor  ax, ax
        mov  ds, ax
        mov  es, ax
        mov  ss, ax
        mov  sp, 0x7C00            ; временный стек (тот же, что у MBR)
        sti
        cld

        call serial_init
        mov  si, s_real
        call puts16

        call a20_enable            ; сам падает в fatal16 при неудаче
        call e820_collect          ; карта памяти BIOS → boot_info[+16/+20]
        call vbe_setup             ; VBE-режим → boot_info[+24..43] (LFB)

;--- переход в protected mode ------------------------------------------------
        cli                        ; в PM прерываниями займётся ядро (IDT)
        lgdt [gdt_desc]
        mov  eax, cr0
        or   al, 1                 ; CR0.PE = 1 (Protection Enable)
        mov  cr0, eax
        ; Дальний прыжок в 32-битный сегмент кода: это И загрузка нового CS,
        ; И сброс pipeline (на старых CPU без него выборка продолжилась бы
        ; из очереди в 16-битном режиме).
        jmp  dword 0x08:pm_entry

;==============================================================================
;  ВСПОМОГАТЕЛЬНОЕ: COM1
;==============================================================================
serial_init:                       ; COM1 = 0x3F8: 115200, 8N1, без прерываний
        mov  dx, 0x3F9
        xor  al, al
        out  dx, al                ; IER=0: прерывания COM не используем
        mov  dx, 0x3FB
        mov  al, 0x80
        out  dx, al                ; LCR.DLAB=1 — регистры делителя открыты
        mov  dx, 0x3F8
        mov  al, 1                 ; делитель 1 → 115200 бод (115200/1)
        out  dx, al                ; младший байт делителя
        mov  dx, 0x3F9
        xor  al, al
        out  dx, al                ; старший байт делителя
        mov  dx, 0x3FB
        mov  al, 0x03              ; 8N1, DLAB=0 (данные снова в 0x3F8)
        out  dx, al
        mov  dx, 0x3FA
        mov  al, 0xC7              ; FIFO включён, очищен, порог 14 байт
        out  dx, al
        mov  dx, 0x3FC
        mov  al, 0x0B              ; DTR | RTS | OUT2 (стандартная комбинация)
        out  dx, al
        ret

putc16:                            ; вывести байт из AL в COM1
        push dx
        push ax                    ; символ кладём в стек...
.busy: mov  dx, 0x3FD
        in   al, dx
        test al, 0x20              ; LSR.THRE=1 → передатчик пуст
        jz   .busy
        mov  dx, 0x3F8
        pop  ax                    ; ...и достаём, когда можно писать
        out  dx, al
        pop  dx
        ret

puts16:                            ; ASCIIZ-строка из SI → COM1
        lodsb
        test al, al
        jz   .done
        call putc16
        jmp  puts16
.done:  ret

puts10:                            ; то же самое, но через BIOS → VGA-окно
        lodsb
        test al, al
        jz   .done
        mov  ah, 0x0E
        mov  bx, 0x0007
        int  0x10
        jmp  puts10
.done:  ret

;==============================================================================
;  E820 — карта памяти от BIOS (только real mode, вызывается ДО входа в PM)
;==============================================================================
; INT 15h E820 — единственный надёжный способ узнать, сколько RAM реально
; есть и какие диапазоны зарезервированы (ROM, ACPI, MMIO). Резервы из
; выдаваемых BIOS окон убирать нельзя — в битмапе PMM освободим только
; регионы типа 1 (usable).
;
; Записи кладём физически в 0x1000 (между нашими структурами и stage2:
; ни MBR, ни стек, растущий вниз от 0x7C00, сюда не заглядывают),
; по 24 байта, не больше 64 записей. Два поля таблицы дописываем в
; boot_info ПОСЛЕ 16 байт заголовка от mkimage (+16/+20) — сам заголовок
; не трогаем, иначе stage2 увидит «битую магию».
E820_BUF        equ 0x1000
E820_MAX        equ 64
E820_ENTRY_SZ   equ 24

e820_collect:
        mov  dword [BOOTINFO+16], 0      ; e820_count = 0 (на случай отказа)
        mov  di, E820_BUF
        xor  ebx, ebx                    ; EBX=0 — начало обхода
.next:
        mov  eax, 0xE820                 ; номер функции
        mov  edx, 0x534D4150             ; 'SMAP' — такую сигнатуру требует BIOS
        mov  ecx, E820_ENTRY_SZ          ; размер нашего буфера на запись
        push di                          ; некоторые BIOS ломают DI — сохраняем
        int  0x15
        pop  di
        jc   .done                       ; нет E820 — таблица останется пустой
        cmp  eax, 0x534D4150             ; BIOS обязан вернуть 'SMAP' в EAX
        jne  .done
        ; ECX = реально записанных байт: 24 на современных, 20 на старых
        ; (нет поля атрибутов ACPI). Недостающие 4 байта зануляем —
        ; иначе ядро прочитает мусор.
        cmp  ecx, E820_ENTRY_SZ
        jae  .stored
        mov  dword [di+20], 0
.stored:
        add  di, E820_ENTRY_SZ
        inc  dword [BOOTINFO+16]
        cmp  dword [BOOTINFO+16], E820_MAX
        jae  .done                       ; буфер закончился — хватит
        test ebx, ebx                    ; EBX=0 → последняя запись
        jnz  .next
.done:
        mov  dword [BOOTINFO+20], E820_BUF   ; e820_ptr
        mov  si, s_e820
        call puts16
        ret

;==============================================================================
;  VBE — линейный кадровый буфер («уровень 2», только real mode)
;==============================================================================
; Текстовый режим работает «без настройки» (0xB8000, 2 байта на клетку), а
; для Unicode-глифов нужны пиксели: в графическом режиме консоль сама
; рисует шрифт. Поэтому режим включаем ЗДЕСЬ, пока доступен BIOS — INT 10h
; это real-mode сервис, после записи в CR0 он уже не вызовется.
;
;   AX=4F00  «VBE Controller Info»: есть ли VBE вообще и где список режимов.
;            Байты 4..7 = 'VBE2' — иначе старый BIOS отдаст урезанную
;            структуру без указателя на список.
;   AX=4F01  «VBE Mode Info»: атрибуты, размеры, разрядность, физадрес LFB,
;            питч и сдвиги цветовых каналов.
;   AX=4F02  включить режим; бит 14 в BX (0x4000) = «рисовать в LFB».
;
; Отбор режима диктует консоль:
;   · поддерживается (бит 0 атрибутов) и работает через LFB (бит 7);
;   · 24 или 32 бита на пиксель: 8 бит потребовал бы программировать
;     палитру, 15/16 — пересобирать каналы; true-color проще и честнее;
;   · ширина и высота не обязаны быть кратны 8/16: GUI рисует
;     попиксельно, а текстовая консоль берёт floor(width / 8) колонок;
;   · очки: 32 бита дороже 24, затем больше ширина и высота (до
;     1024×768). Старый режим 640×480 остаётся запасным, если BIOS
;     не предлагает больше.
;
; Поля обязаны выдержать проверку (адрес ненулевой и кратен 4 КиБ, питч
; не меньше строки и не безумен) — так ловится и кривая структура BIOS.
;
; Если VBE нет или ни один режим не подошёл: поля fb_* остаются нулевыми
; и ядро продолжает в текстовом режиме — поведение как до «уровня 2».
;
; Буферы: ниже stage2 (0x8000), выше E820-таблицы (0x1000..0x1600):
;   0x6000 — Controller Info (512), 0x6200 — Mode Info (512), 0x6400 — скраб.
;==============================================================================
VBE_CTRL   equ 0x6000             ; VbeInfoBlock (VBE 2.0 = 512 байт)
VBE_MODE   equ 0x6200             ; VbeModeInfoBlock (512 байт)
VBE_CUR    equ 0x6400             ; номер режима в работе (word)
VBE_SCORE  equ 0x6402             ; score of best mode (word; 0 = none)
VBE_BMODE  equ 0x6404             ; номер лучшего режима (word)
FB_FIELDS  equ 5                  ; dword'ов полей fb_* в boot_info (20 байт)

vbe_setup:
        xor  ax, ax
        mov  es, ax                ; буферы по физическим адресам (DS = ES = 0)

        ; fb-поля в ноль: это уже готовый ответ ядру — «режима нет».
        ; Если дальше VBE откажется, повторно обнулять придётся только
        ; на случайных полях, оставшихся от частично принятых режимов.
        mov  di, BOOTINFO + 24
        mov  cx, FB_FIELDS
        xor  eax, eax
        rep  stosd

        ; --- 1. Controller Info -------------------------------------------
        mov  di, VBE_CTRL
        mov  cx, 512 / 4
        rep  stosd                 ; чистим всю структуру, включая хвост
        mov  di, VBE_CTRL          ; rep stosd продвинул DI на 512 байт вперёд —
        mov  dword [VBE_CTRL + 4], 'VBE2'   ; без возврата 4F00 ушёл бы в 0x6200
        mov  ax, 0x4F00
        int  0x10                  ; ES:DI = 0000:0x6000
        cmp  ax, 0x004F            ; AH=00 успех, AL=4F «функция поддержана»
        jne  .no4f00
        cmp  dword [VBE_CTRL], 'VESA'
        jne  .nosig
        ; 0 = «ещё ничего не приняли». Не 0xFF: дальше стоит сравнение
        ; «jbe — не лучше найденного», а при 0xFF любой реальный балл
        ; (1 или 2) лежал бы НИЖЕ «эталона» — и не один режим не прошёл бы.
        mov  word [VBE_SCORE], 0

        ; --- 2. список режимов --------------------------------------------
        ; Far-указатель VBE хранит как обычный x86: сначала смещение,
        ; потом сегмент. Страховка: если так прочитанный список не
        ; похож на список (первый номер >= 0x8000 = терминатор), пробуем
        ; слова наоборот — так делают несколько старых BIOS.
        mov  si, [VBE_CTRL + 0x0E]
        mov  ax, [VBE_CTRL + 0x10]
        mov  es, ax
        test word [es:si], 0x8000
        jz   .have_list
        mov  ax, [VBE_CTRL + 0x0E]
        mov  es, ax
        mov  si, [VBE_CTRL + 0x10]
        test word [es:si], 0x8000
        jnz  .nolist                ; обе интерпретации пусты — VBE молчит
.have_list:
        mov  ax, [es:si]
        add  si, 2
        test ax, ax
        js   .scanned              ; 0xFFFF — конец списка
        mov  [VBE_CUR], ax

        push si
        push es
        mov  cx, ax                ; CX = номер режима для AX=4F01
        xor  ax, ax
        mov  es, ax                ; буфер Mode Info — по физадресу 0x6200
        mov  ax, 0x4F01
        xor  bx, bx
        mov  di, VBE_MODE
        int  0x10
        pop  es
        pop  si
        cmp  ax, 0x004F
        jne  .have_list

        ; --- фильтры -------------------------------------------------------
        test word [VBE_MODE], 0x0081    ; бит0 = режим есть, бит7 = LFB
        jz   .have_list
        mov  al, [VBE_MODE + 0x19]      ; BitsPerPixel
        cmp  al, 32
        je   .bpp_ok
        cmp  al, 24
        jne  .have_list
.bpp_ok:
        mov  bx, [VBE_MODE + 0x12]      ; XResolution
        cmp  bx, 640                    ; минимум — те же 80 колонок
        jb   .have_list
        cmp  bx, 1024                   ; больше VRAM выделить не жалко,
        ja   .have_list                  ; но читать мегапиксели незачем
        ; widths need not be multiples of 8: the GUI is pixel-based
        ; and the text console uses floor(width/8) columns.
        mov  dx, [VBE_MODE + 0x14]      ; YResolution
        cmp  dx, 480
        jb   .have_list
        cmp  dx, 768
        ja   .have_list

        ; --- валидация полей LFB (ловим кривую структуру BIOS) ------------
        mov  eax, [VBE_MODE + 0x28]     ; PhysBasePtr
        test eax, eax
        jz   .have_list
        test al, 0x0F                   ; адрес обязан быть кратен 4 КиБ
        jnz  .have_list
        movzx ecx, word [VBE_MODE + 0x10] ; BytesPerScanLine (питч)
        cmp  ecx, 8192
        ja   .have_list
        movzx edx, bx                   ; ширина строки в байтах
        cmp  byte [VBE_MODE + 0x19], 32
        je   .x32
        lea  edx, [edx + edx * 2]       ; 24 бита → ×3
        jmp  .cmp_pitch
.x32:   shl  edx, 2                     ; 32 бита → ×4
.cmp_pitch:
        cmp  ecx, edx
        jb   .have_list                 ; питч не вмещает строку — мусор

        ; --- очки ----------------------------------------------------------
        xor  cx, cx
        cmp  byte [VBE_MODE + 0x19], 32
        jne  .n32
        add  cx, 256                    ; prefer 32 bpp strongly
.n32:   mov  ax, bx                     ; width / 8
        shr  ax, 3
        add  cx, ax
        mov  ax, [VBE_MODE + 0x14]      ; height / 16
        shr  ax, 4
        add  cx, ax
.score: cmp  cx, [VBE_SCORE]
        jbe  .have_list                 ; not better than best - skip
        mov  [VBE_SCORE], cx
        mov  ax, [VBE_CUR]
        mov  [VBE_BMODE], ax

        ; --- в лог: этот режим теперь лучший (видно, как идёт выбор) ------
        push si
        mov  si, s_dbg_c
        call puts16
        mov  ax, [VBE_CUR]
        call puthex16
        mov  si, s_dbg_r
        call puts16
        mov  ax, [VBE_MODE + 0x12]     ; XResolution
        call puthex16
        mov  si, s_dbg_x
        call puts16
        mov  ax, [VBE_MODE + 0x14]     ; YResolution
        call puthex16
        mov  si, s_dbg_b
        call puts16
        mov  al, [VBE_MODE + 0x19]     ; BitsPerPixel
        xor  ah, ah
        call puthex16
        mov  si, s_dbg_f
        call puts16
        mov  eax, [VBE_MODE + 0x28]    ; PhysBasePtr — где ляжет LFB
        push ax
        shr  eax, 16
        call puthex16
        pop  ax
        call puthex16
        mov  si, s_dbg_eol
        call puts16
        pop  si

        ; --- кандидат принят: его поля → boot_info -------------------------
        mov  eax, [VBE_MODE + 0x28]
        mov  [BOOTINFO + 24], eax        ; fb_addr
        movzx eax, word [VBE_MODE + 0x10]
        mov  [BOOTINFO + 28], eax        ; fb_pitch (от BIOS: может быть > ширины)
        mov  ax, [VBE_MODE + 0x12]
        mov  [BOOTINFO + 32], ax         ; fb_width
        mov  ax, [VBE_MODE + 0x14]
        mov  [BOOTINFO + 34], ax         ; fb_height
        mov  al, [VBE_MODE + 0x19]
        mov  [BOOTINFO + 36], al         ; fb_bpp
        mov  al, [VBE_MODE + 0x20]       ; RedFieldPosition
        mov  [BOOTINFO + 37], al
        mov  al, [VBE_MODE + 0x1F]       ; RedMaskSize
        mov  [BOOTINFO + 38], al
        mov  al, [VBE_MODE + 0x22]       ; GreenFieldPosition
        mov  [BOOTINFO + 39], al
        mov  al, [VBE_MODE + 0x21]       ; GreenMaskSize
        mov  [BOOTINFO + 40], al
        mov  al, [VBE_MODE + 0x24]       ; BlueFieldPosition
        mov  [BOOTINFO + 41], al
        mov  al, [VBE_MODE + 0x23]       ; BlueMaskSize
        mov  [BOOTINFO + 42], al
        mov  al, [VBE_BMODE]
        mov  [BOOTINFO + 43], al         ; fb_mode (для лога)
        jmp  .have_list

        ; --- 3. включаем лучший режим -------------------------------------
.scanned:
        cmp  word [VBE_SCORE], 0
        je   .nofit                     ; список пуст / ничего не подошло
        xor  ax, ax
        mov  es, ax
        mov  bx, [VBE_BMODE]
        or   bx, 0x4000                  ; бит 14 = LFB вместо банкового доступа
        mov  ax, 0x4F02
        int  0x10
        cmp  ax, 0x004F
        jne  .noset
        mov  si, s_vbe
        call puts16
        mov  ax, [VBE_BMODE]
        call puthex16                    ; номер режима в лог
        mov  si, s_vbe_lfb
        call puts16
        ret

; --- отказы VBE: сначала точная причина в лог, потом общий фолбэк ----------
.no4f00:
        mov  si, s_vbe_4f00
        call puts16
        jmp  .novbe
.nosig:
        mov  si, s_vbe_sig
        call puts16
        jmp  .novbe
.nolist:
        mov  si, s_vbe_list
        call puts16
        jmp  .novbe
.nofit:
        mov  si, s_vbe_none
        call puts16
        jmp  .novbe
.noset:                                 ; 4F02 отказал — режим выбран, но
        mov  si, s_vbe_set              ; включить его не дали (попадётся
        call puts16                     ; на следующей загрузке заново)

.novbe:                                  ; отказ: остаёмся в текстовом 80×25
        xor  ax, ax
        mov  es, ax
        mov  di, BOOTINFO + 24
        mov  cx, FB_FIELDS
        xor  eax, eax
        rep  stosd                        ; возможные поля непринятых режимов
        mov  si, s_novbe
        call puts16
        ret

; puthex16 — AX → четыре hex-цифры в COM1. Ломает AX, CX (BX сохраняет).
puthex16:
        push bx
        push cx
        mov  bx, ax
        mov  cx, 4
.ph:    rol  bx, 4
        mov  ax, bx
        and  al, 0x0F
        cmp  al, 9
        ja   .pa
        add  al, '0'
        jmp  .pc
.pa:    add  al, 'a' - 10
.pc:    call putc16
        loop .ph
        pop  cx
        pop  bx
        ret

;==============================================================================
;  A20 — линия адресации A20
;==============================================================================
; a20_check: ZF=1 → A20 ВЫКЛЮЧЕН (адрес заворачивается).
; Идея теста: пишем слово по физическому адресу X=0x700 и читаем адрес
; 0xFFFF0+0x710 = 0x100700. Если A20 выключен, старший бит отбрасывается
; и мы прочитаем то, что сами записали. (Остаточный риск: значение в
; 0x100700 случайно совпадёт — вероятность 1/65536; приемлемо для загрузчика.)
a20_check:
        push ds
        push es
        xor  ax, ax
        mov  ds, ax
        mov  ax, 0xFFFF
        mov  es, ax
        mov  word [0x0700], 0xAA55
        mov  ax, [es:0x0710]       ; физ 0x100700, при A20=off это 0x700
        cmp  ax, 0xAA55            ; совпало → заворот → A20 выключен
        pop  es
        pop  ds
        ret

a20_enable:
        call a20_check
        jz   .try_fast             ; выключен — пробуем включить
        mov  si, s_a20
        call puts16
        ret                        ; уже включён (это нормально)

.try_fast:                          ; способ 1: системный порт 0x92
        in   al, 0x92
        or   al, 00000010b         ; бит 1 = включить A20
        and  al, 11111110b         ; бит 0 = сброс, его НЕ ставим
        out  0x92, al
        call a20_check
        jz   .try_kbc
        ret                        ; получилось с первого раза

.try_kbc:                           ; способ 2: контроллер клавиатуры 8042
        call kbc_wait              ; (старый, медленный, зато универсальный)
        mov  al, 0xAD
        out  0x64, al              ; отключить клавиатуру, чтобы не мешала
        call kbc_wait
        mov  al, 0xD0
        out  0x64, al              ; «прочитать выходной порт 8042»
        call kbc_wait_in
        in   al, 0x60              ; текущее содержимое выходного порта
        or   al, 00000010b         ; выставляем бит A20
        push ax
        call kbc_wait
        mov  al, 0xD1
        out  0x64, al              ; «сейчас буду писать выходной порт»
        call kbc_wait
        pop  ax
        out  0x60, al              ; записываем порт с битом A20
        call kbc_wait
        mov  al, 0xAE
        out  0x64, al              ; включаем клавиатуру обратно
        call kbc_wait
        call a20_check
        jz   .fail
        ret

.fail:                              ; совсем не включилось — это фатально
        mov  si, s_a20_fail
        call puts16
        call puts10                ; ещё в real mode — BIOS-печать доступна
.fhang: hlt
        jmp  .fhang

kbc_wait:                          ; ждать, пока 8042 примет команду
        in   al, 0x64
        test al, 00000010b         ; статусный бит 1 = буфер команд полон
        jnz  kbc_wait
        ret
kbc_wait_in:                       ; ждать, пока 8042 пришлёт данные
        in   al, 0x64
        test al, 00000001b         ; статусный бит 0 = данные готовы
        jz   kbc_wait_in
        ret

;==============================================================================
;  GDT — глобальная таблица дескрипторов (временная, только для входа в PM)
;==============================================================================
; Модель «плоская»: база=0, лимит=4GiB, у кода и данных одни и те же
; сегменты — в 32-битном коде сегментация фактически выключена, и это
; нормально (в x86-64 её вообще убрали).
align 8
gdt_start:
        dq 0x0000000000000000      ; 0x00: обязательный нулевой дескриптор
        dq 0x00CF9A000000FFFF      ; 0x08: код, ring0, R/X, лимит 4GiB, 32 бит
        dq 0x00CF92000000FFFF      ; 0x10: данные, ring0, R/W, лимит 4GiB, 32 бит
gdt_end:
gdt_desc:
        dw gdt_end - gdt_start - 1 ; лимит = размер - 1 (требование lgdt)
        dd gdt_start                ; 32-битный адрес (в real mode с EGDT/PD
                                    ; это линейный = DS*16+offset, DS=0)

;==============================================================================
;  32-БИТНАЯ ЧАСТЬ
;==============================================================================
        bits 32
pm_entry:
        mov  ax, 0x10              ; селектор данных из GDT
        mov  ds, ax
        mov  es, ax
        mov  fs, ax
        mov  gs, ax
        mov  ss, ax
        mov  esp, STACK_TOP         ; нормальный 32-битный стек
        cld

        mov  esi, s_pm
        call puts32

;--- проверка заголовка (заполнил boot.asm) ---------------------------------
        cmp  dword [BOOTINFO], MAGIC
        je   .hdr_ok
        mov  esi, s_hdr_fail
        call fatal32
.hdr_ok:

;--- перенос ядра на финальное место: 0x20000 → 0x100000 --------------------
; Копируем dword-ами; размер кратен 512 (гарантирует mkimage), значит и 4.
        mov  esi, STAGING
        mov  edi, KERNEL_PHYS
        mov  ecx, [BOOTINFO + 8]   ; размер образа в байтах
        shr  ecx, 2                ; → dword-ы
        rep  movsd
        mov  esi, s_moved
        call puts32

;--- начальные страницы: identity-map первых 64 МиБ, PSE (4 МиБ) ------------
; Один page directory (4 КиБ), 16 заполненных записей — и вся низшая память
; доступна. Запись PDE с флагом PS=1 описывает 4 МиБ, не требуя page table.
        xor  eax, eax
        mov  edi, PD_ADDR
        mov  ecx, 1024
        rep  stosd                 ; обнуляем directory
        mov  edi, PD_ADDR
        mov  eax, 0x83             ; флаги: Present|Writable|PageSize(4МиБ)
        mov  ecx, 16               ; 16 × 4 МиБ = 64 МиБ
.fill: mov  [edi], eax
        add  eax, 0x400000         ; база следующей 4-МиБ области
        add  edi, 4
        loop .fill

        mov  eax, PD_ADDR
        mov  cr3, eax              ; CR3 = корень дерева страниц
        mov  eax, cr4
        or   eax, 1 << 4           ; CR4.PSE — разрешить 4-МиБ страницы
        mov  cr4, eax
        mov  eax, cr0
        or   eax, 1 << 31          ; CR0.PG = 1 — paging включён
        mov  cr0, eax
        jmp  dword 0x08:.paged     ; дальний прыжок: сбрасываем pipeline
.paged:
        mov  esi, s_pg
        call puts32

;--- передача управления ядру ------------------------------------------------
; Контракт: EBP → boot_info (0x0500). EBP специально не используется выше.
        mov  ebp, BOOTINFO
        mov  eax, [BOOTINFO + 4]   ; entry из заголовка
        mov  esi, s_jump
        push eax
        call puts32                ; «jump to ...» — напечатаем ДО прыжка
        pop  eax
        jmp  eax                   ; ← управление больше не возвращается

;==============================================================================
puts32:                            ; ASCIIZ-строка из ESI → COM1
        push eax
        push edx
.loop: lodsb
        test al, al
        jz   .done
        call putc32
        jmp  .loop
.done: pop  edx
        pop  eax
        ret

putc32:                            ; байт из AL → COM1 (16550 опрошен)
        push edx
        push eax
        mov  edx, 0x3FD
.busy: in   al, dx
        test al, 0x20              ; THRE: передатчик пуст?
        jz   .busy
        mov  dx, 0x3F8
        pop  eax
        out  dx, al
        pop  edx
        ret

fatal32:                           ; фатальная ошибка в PM: COM1 + VGA
        push esi
        call puts32
        pop  esi
        mov  edi, 0xB8000          ; текстовый видеобуфер
        mov  ah, 0x4F              ; белый текст на красном
.vga:  lodsb
        test al, al
        jz   .hang
        cmp  al, 13                ; переводы строк в этой печати не
        je   .vga                  ; поддерживаем — сообщение однострочное
        cmp  al, 10
        je   .vga
        mov  [edi], ax
        add  edi, 2
        jmp  .vga
.hang: cli
        hlt
        jmp  .hang

;==============================================================================
;  Сообщения (COM1; первые две дублируются в real mode ещё и через BIOS)
;==============================================================================
s_real:      db "stage2: real mode, COM1 ready", 13, 10, 0
s_a20:       db "stage2: A20 already enabled", 13, 10, 0
s_e820:      db "stage2: e820 map collected", 13, 10, 0
s_vbe:       db "stage2: VBE mode 0x", 0        ; + hex-номер режима
s_vbe_lfb:   db " set, LFB ready", 13, 10, 0
s_vbe_4f00:  db "stage2: VBE 4F00 not supported", 13, 10, 0
s_vbe_sig:   db "stage2: VBE signature mismatch", 13, 10, 0
s_vbe_list:  db "stage2: VBE mode list unreadable", 13, 10, 0
s_vbe_none:  db "stage2: VBE no mode passed filters", 13, 10, 0
s_vbe_set:   db "stage2: VBE 4F02 set failed", 13, 10, 0
; построчный отчёт о принятых кандидатах — как идёт выбор лучшего режима
s_dbg_c:     db "stage2: VBE candidate 0x", 0
s_dbg_r:     db " 0x", 0
s_dbg_x:     db "x", 0
s_dbg_b:     db " bpp=0x", 0
s_dbg_f:     db " lfb=0x", 0
s_dbg_eol:   db 13, 10, 0
s_novbe:     db "stage2: no usable VBE mode (text 80x25)", 13, 10, 0
s_a20_fail:  db "stage2 FATAL: cannot enable A20", 0
s_pm:        db "stage2: protected mode 32-bit", 13, 10, 0
s_hdr_fail:  db "stage2 FATAL: bad kernel header", 0
s_moved:     db "stage2: kernel copied to 0x00100000", 13, 10, 0
s_pg:        db "stage2: paging ON (PSE, identity 64 MiB)", 13, 10, 0
s_jump:      db "stage2: jump to kernel", 13, 10, 0

;--- размер задаёт Makefile/HACK ниже: файл должен быть кратен 512 ----------

