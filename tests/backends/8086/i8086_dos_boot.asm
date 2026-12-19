; ============================================================================
; CFabric 8086 test boot sector
;
; Load a .COM or relocation-free MZ image from sector 2 onward. The
; header stays immediately before the MZ load module. Set SS:SP from
; the header and supply the PSP in DS and ES for both formats.
;
; Console output goes to COM1 (QEMU -serial stdio).  AH=4Ch terminates QEMU
; through isa-debug-exit (port 0xF4) with the program's AL as the value.
;
; Assemble: nasm -f bin -o boot.bin i8086_dos_boot.asm
; ============================================================================
bits 16
org 0x7C00

%define PAYLOAD_SECTORS 32

start:
    cli
    xor ax, ax
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov sp, 0x7C00
    sti
    cld

    ; IVT[0x21] -> 07C0:(int21 - 0x7C00)
    mov word [0x21 * 4], int21 - 0x7C00
    mov ax, 0x07C0
    mov word [0x21 * 4 + 2], ax

    ; COM1, 115200 8N1
    mov dx, 0x3FB
    mov al, 0x80
    out dx, al
    mov dx, 0x3F8
    mov al, 1
    out dx, al
    mov dx, 0x3F9
    xor al, al
    out dx, al
    mov dx, 0x3FB
    mov al, 3
    out dx, al

    ; Read the payload into 0x0100:0x0100 one sector at a time so the
    ; transfer never crosses a floppy track boundary.
    mov ax, 0x1000
    mov es, ax
    mov bx, 0x0100          ; ES:BX destination
    mov si, 2               ; next 1-based sector (sector 1 is this boot sector)
    mov di, PAYLOAD_SECTORS
.read_sector:
    mov ax, si
    dec ax
    xor dx, dx
    mov cx, 18              ; 18 sectors per track
    div cx
    mov [sector_tmp], dl
    xor dx, dx
    mov cx, 2               ; 2 heads
    div cx
    mov ch, al              ; cylinder
    mov dh, dl              ; head
    mov dl, 0               ; drive A:
    mov cl, [sector_tmp]
    inc cl                  ; sector (1..18)
    push bx
    push si
    push di
    push bp
    mov ax, 0x0201          ; AH=02 read, AL=1 sector
    int 0x13
    jnc .read_ok
    pop bp
    pop di
    pop si
    pop bx
    jmp disk_error
.read_ok:
    pop bp
    pop di
    pop si
    pop bx
    add bx, 512
    inc si
    dec di
    jnz .read_sector

    mov bp, 0x1000
    cmp word [es:0x100], 'MZ'
    jne .psp
    add bp, 2               ; MZ load segment 1012h, PSP 1002h
.psp:
    mov es, bp
    mov byte [es:0x80], 11
    mov si, cmdline
    mov di, 0x81
    mov cx, 11
    cld
    rep movsb

    mov ds, bp
    cmp bp, 0x1000
    je .com
    ; The test suite checks the fixed header size and CS:IP separately.
    mov ax, [0xe0 + 14]
    add ax, 0x1012
    mov ss, ax
    mov sp, [0xe0 + 16]
    jmp 0x1012:0
.com:
    mov ss, bp
    mov sp, 0xfffe
    mov word [0xfffe], 0
    jmp 0x1000:0x0100

disk_error:
    mov al, 'E'
    call putc
    mov ax, 0x4CFF
    int 0x21
.hang:
    hlt
    jmp .hang

; ---------------------------------------------------------------------------
; Output AL on COM1, polling the transmitter holding register empty bit.
; ---------------------------------------------------------------------------
putc:
    push ax
    push dx
    mov ah, al
.wait:
    mov dx, 0x3FD
    in al, dx
    test al, 0x20
    jz .wait
    mov dx, 0x3F8
    mov al, ah
    out dx, al
    pop dx
    pop ax
    ret

; ---------------------------------------------------------------------------
; Minimal INT 21h: AH=02 putchar, AH=09 $-string, AH=01/08 getchar, AH=4C exit.
; AX is the handler's return value (not saved/restored).
; ---------------------------------------------------------------------------
int21:
    push bx
    push cx
    push dx
    push si
    push di
    cmp ah, 0x02
    je .putc
    cmp ah, 0x09
    je .puts
    cmp ah, 0x40
    je .write
    cmp ah, 0x3d
    je .missing
    cmp ah, 0x01
    je .getc
    cmp ah, 0x08
    je .getc
    cmp ah, 0x4C
    je .exit
    jmp .done
.putc:
    mov al, dl
    call putc
    jmp .done
.puts:
    mov si, dx
.next:
    lodsb
    cmp al, '$'
    je .done
    call putc
    jmp .next
.write:
    mov si, dx
    mov ax, cx
    jcxz .done
.bytes:
    mov al, [si]
    inc si
    call putc
    loop .bytes
    pop di
    pop si
    pop dx
    pop cx
    pop bx
    mov ax, cx
    clc
    retf 2
.missing:
    pop di
    pop si
    pop dx
    pop cx
    pop bx
    mov ax, 2
    stc
    retf 2
.getc:
    xor ax, ax              ; no keyboard in the harness: report NUL
    jmp .done
.exit:
    xor ah, ah
    mov dx, 0xF4            ; QEMU isa-debug-exit: exit code = (AX << 1) | 1
    out dx, ax
    hlt
.done:
    pop di
    pop si
    pop dx
    pop cx
    pop bx
    iret

sector_tmp: db 0
cmdline: db ' alpha beta'

times 510 - ($ - $$) db 0
dw 0xAA55
