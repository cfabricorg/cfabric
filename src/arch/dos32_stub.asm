; CFabric MS-DOS 32-bit protected-mode startup stub.
; Assembled with nasm -f bin; embedded into the compiler via dos32_stub.inc.
; Loaded as the first bytes of an MZ .EXE at load segment:0000.
; Layout (offsets relative to the load segment):
;   0x000..0x3FF  real-mode loader + exit routine
;   0x400         GDTR (6 bytes)
;   0x408         load linear address (dword)
;   0x420         GDT: null, code32, data32, code16, data16 (5 * 8 bytes)
;   0x480         boot info block (0x100 bytes)
;   0x580         ROM filename buffer (64 bytes, default "GAME.GB")
;   0x5C0         psp segment, file handle
;   0x5D0..0x6EF  real-mode stack area (SP starts at 0x6F0)
;   0x700         protected-mode entry trampoline (32-bit)
;   0x740         protected -> real switch (16-bit, still in pmode)
;   0x780         compiled 32-bit code starts (writer places code here)

%define GDTR_OFF      0x400
%define LOADLIN_OFF   0x408
%define GDT_OFF       0x420
%define INFO_OFF      0x480
%define INFO_LOADLIN  (INFO_OFF + 0)
%define INFO_ROMOFF   (INFO_OFF + 4)
%define INFO_ROMSIZE  (INFO_OFF + 8)
%define INFO_STACK    (INFO_OFF + 12)
%define INFO_INIT     (INFO_OFF + 16)
%define INFO_MAIN     (INFO_OFF + 20)
%define INFO_EXIT     (INFO_OFF + 24)
%define INFO_PSP      (INFO_OFF + 28)
%define INFO_STATUS   (INFO_OFF + 32)
%define INFO_OUT      (INFO_OFF + 64)
%define FILENAME_OFF  0x580
%define PSPSEG_OFF    0x5C0
%define HANDLE_OFF    0x5C2

bits 16
org 0
start:
    mov bp, ds                 ; entry DS = PSP segment
    mov ax, cs
    mov ss, ax
    mov sp, 0x06F0
    mov ds, ax
    mov es, ax
    mov [PSPSEG_OFF], bp

    ; load_linear = CS << 4
    xor eax, eax
    mov ax, cs
    shl eax, 4
    mov [LOADLIN_OFF], eax
    mov [INFO_LOADLIN], eax

    ; psp_offset = (PSP segment << 4) - load_linear
    mov edx, eax
    xor eax, eax
    mov ax, bp
    shl eax, 4
    sub eax, edx
    mov [INFO_PSP], eax

    ; Patch descriptor bases (base = load_linear)
    mov eax, [LOADLIN_OFF]
    mov edx, eax
    mov [GDT_OFF + 0x0A], ax
    mov [GDT_OFF + 0x12], ax
    mov [GDT_OFF + 0x1A], ax
    mov [GDT_OFF + 0x22], ax
    shr edx, 16
    mov [GDT_OFF + 0x0C], dl
    mov [GDT_OFF + 0x14], dl
    mov [GDT_OFF + 0x1C], dl
    mov [GDT_OFF + 0x24], dl
    mov [GDT_OFF + 0x0F], dh
    mov [GDT_OFF + 0x17], dh
    mov [GDT_OFF + 0x1F], dh
    mov [GDT_OFF + 0x27], dh

    mov word [GDTR_OFF], 39
    add eax, GDT_OFF
    mov [GDTR_OFF + 2], eax

    mov ax, cs
    mov [exit_far + 3], ax

    ; Parse the first command-line token into FILENAME_OFF (default GAME.GB).
    mov ax, [PSPSEG_OFF]
    mov ds, ax
    mov si, 0x80
    mov cl, [si]
    xor ch, ch
    inc si
.skip_ws:
    jcxz .parse_done
    mov al, [si]
    cmp al, ' '
    je .next_skip
    cmp al, 9
    je .next_skip
    cmp al, 13
    je .parse_done
    cmp al, 10
    je .parse_done
    cmp al, 0
    je .parse_done
    jmp .token_start
.next_skip:
    inc si
    dec cx
    jmp .skip_ws
.token_start:
    mov di, FILENAME_OFF
    xor bx, bx
    xor bp, bp
.token_loop:
    jcxz .token_end
    mov al, [si]
    inc si
    dec cx
    cmp al, '"'
    jne .no_quote
    xor bp, 1
    jmp .token_loop
.no_quote:
    test bp, bp
    jnz .store
    cmp al, ' '
    je .token_end
    cmp al, 9
    je .token_end
    cmp al, 13
    je .token_end
    cmp al, 10
    je .token_end
    cmp al, 0
    je .token_end
.store:
    cmp bx, 63
    jae .token_loop
    mov es:[di], al
    inc di
    inc bx
    jmp .token_loop
.token_end:
    mov byte es:[di], 0
.parse_done:
    mov ax, cs
    mov ds, ax
    mov es, ax

    ; Best-effort ROM load into the reserved window.  A missing/invalid ROM
    ; is recorded in INFO_STATUS and left for the protected-mode program to
    ; handle; generic DOS32 programs need no ROM file at all.
    mov ax, 0x3D00
    mov dx, FILENAME_OFF
    int 0x21
    jc .rom_open_fail
    mov [HANDLE_OFF], ax

    ; Seek to end for the file size.
    mov bx, ax
    mov ax, 0x4202
    xor cx, cx
    xor dx, dx
    int 0x21
    jc .rom_read_fail
    test dx, dx
    jnz .rom_big_fail
    cmp ax, 0
    je .rom_read_fail
    cmp ax, 0xFFF0
    ja .rom_big_fail
    mov [INFO_ROMSIZE], ax
    mov word [INFO_ROMSIZE + 2], 0

    ; Rewind.
    mov bx, [HANDLE_OFF]
    mov ax, 0x4200
    xor cx, cx
    xor dx, dx
    int 0x21
    jc .rom_read_fail

    ; Read the file into load_linear + rom_off.
    mov eax, [LOADLIN_OFF]
    add eax, [INFO_ROMOFF]
    mov edx, eax
    shr eax, 4
    and edx, 0x0F
    push ds
    mov ds, ax
    mov cx, cs:[INFO_ROMSIZE]
    mov bx, cs:[HANDLE_OFF]
    mov ah, 0x3F
    int 0x21
    pop ds
    jc .rom_read_fail
    cmp ax, [INFO_ROMSIZE]
    jne .rom_read_fail

    mov bx, [HANDLE_OFF]
    mov ah, 0x3E
    int 0x21
    mov byte [INFO_STATUS], 0
    jmp .rom_done

.rom_open_fail:
    mov byte [INFO_STATUS], 1
    mov word [INFO_ROMSIZE], 0
    mov word [INFO_ROMSIZE + 2], 0
    jmp .rom_done

.rom_big_fail:
    mov byte [INFO_STATUS], 3
    mov word [INFO_ROMSIZE], 0
    mov word [INFO_ROMSIZE + 2], 0
    jmp .rom_close

.rom_read_fail:
    mov byte [INFO_STATUS], 2
    mov word [INFO_ROMSIZE], 0
    mov word [INFO_ROMSIZE + 2], 0

.rom_close:
    mov bx, [HANDLE_OFF]
    mov ah, 0x3E
    int 0x21

.rom_done:
    ; Switch the video mode to 13h while BIOS/DOS is still reachable.
    mov ax, 0x0013
    int 0x10

    cli
    lgdt [GDTR_OFF]
    mov eax, cr0
    or al, 1
    mov cr0, eax
    jmp 0x08:0x700

exit_real:
    mov ax, cs
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov sp, 0x06F0
    sti
    mov ax, 0x0003             ; restore 80x25 text mode
    int 0x10
    cmp byte [INFO_OUT], 0
    je .no_output
    mov dx, INFO_OUT
    mov ah, 0x09
    int 0x21
.no_output:
    mov al, byte [INFO_EXIT]
    mov ah, 0x4C
    int 0x21
    hlt

times 0x400-($-$$) db 0
gdtr:      dw 0
           dd 0
loadlin:   dd 0

times 0x420-($-$$) db 0
gdt_null:   dq 0
gdt_code32: dq 0x00CF9A000000FFFF
gdt_data32: dq 0x00CF92000000FFFF
gdt_code16: dq 0x00009A000000FFFF
gdt_data16: dq 0x000092000000FFFF

times INFO_OFF-($-$$) db 0
info: times 0x100 db 0

times 0x580-($-$$) db 0
filename: db 'GAME.GB',0
times 0x5C0-($-$$) db 0
pspseg:  dw 0
handle:  dw 0

times 0x700-($-$$) db 0x90
bits 32
    mov ax, 0x10
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov fs, ax
    mov gs, ax
    mov esp, [INFO_STACK]
    mov eax, [INFO_INIT]
    test eax, eax
    jz .no_init
    call eax
.no_init:
    mov eax, [INFO_MAIN]
    call eax
    mov [INFO_EXIT], eax
    cli
    o16 jmp 0x18:0x740

times 0x740-($-$$) db 0x90
bits 16
    mov ax, 0x20
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov sp, 0x06F0
    mov eax, cr0
    and al, 0xFE
    mov cr0, eax
exit_far:
    jmp 0x0000:exit_real

times 0x780-($-$$) db 0
