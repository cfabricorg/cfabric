; MZ startup for programs that need the IA-32 backend.
; tools/gen_dos32_stub.py exports each named fragment separately. Only the
; first fragment has a fixed origin. The others have local branches only.
bits 16
org 0
cpu 386

info        equ 0x480
load_base   equ info
file_offset equ info + 4
file_size   equ info + 8
stack_top   equ info + 12
init_addr   equ info + 16
main_addr   equ info + 20
exit_code   equ info + 24
psp_offset  equ info + 28
file_status equ info + 32
out_len     equ info + 36
video_mode  equ info + 40
stdout_buf  equ info + 64
out_cap     equ 192
filename    equ stdout_buf + out_cap
stack_size  equ 0x8000

core:
    jmp start

; DOS loads below 1 MiB. Only the low 24 base bits need patching.
gdtr:
    dw gdt_end - gdt - 1
    dd 0
gdt:
    dq 0
    dq 0x00cf9a000000ffff       ; 08h code32
    dq 0x00cf92000000ffff       ; 10h data32
    dq 0x00009a000000ffff       ; 18h code16
    dq 0x000092000000ffff       ; 20h data16
gdt_end:
real_ss: dw 0
layout:  dd 0, 0, 0, 0, 0       ; file offset, size, stack, init, main

bits 32
protected:
    mov ax, 0x10
    mov ds, ax
    mov es, ax
    mov fs, ax
    mov gs, ax
    mov ss, ax
    mov esp, [stack_top]
    cld
    mov eax, [init_addr]
    test eax, eax
    jz .main
    call eax
.main:
    call [main_addr]
    mov [exit_code], eax
    cli
    jmp word 0x18:leave_pm

bits 16
leave_pm:
    mov ax, 0x20
    mov ds, ax
    mov es, ax
    mov fs, ax
    mov gs, ax
    mov ss, ax
    mov eax, cr0
    and al, 0xfe
    mov cr0, eax
return_far:
    jmp 0:real_exit             ; writer sets IP, start sets CS

start:
    mov bp, ds                  ; PSP segment
    push cs
    pop ds
    push cs
    pop es
    mov [real_ss], ss
    mov [return_far + 3], cs

    ; The boot block may be in extra memory beyond the loaded image.
    cld
    xor eax, eax
    mov di, info
    mov cx, 128
    rep stosw
    mov si, layout
    mov di, file_offset
    mov cx, 5
    rep movsd

    mov ax, cs
    shl eax, 4
    mov [load_base], eax
    movzx edx, bp
    shl edx, 4
    sub edx, eax
    mov [psp_offset], edx
    mov edx, eax
    shr edx, 16
    mov di, gdt + 8 + 2
    mov cx, 4
.descriptor:
    mov [di], ax
    mov [di + 2], dl
    add di, 8
    loop .descriptor
    add eax, gdt
    mov [gdtr + 2], eax

; Optional. The first quoted or unquoted token overrides the default path.
; Record an error in the boot block and let main decide what to do.
preload:
    mov ds, bp
    mov si, 0x80
    lodsb
    and ax, 0x7f
    mov cx, ax
.skip:
    jcxz .open
    lodsb
    dec cx
    cmp al, ' '
    jbe .skip
    mov di, filename
    xor ah, ah
.char:
    cmp al, '"'
    jne .plain
    xor ah, 1
    jmp .next
.plain:
    test ah, ah
    jnz .store
    cmp al, ' '
    jbe .end
.store:
    cmp di, filename + 63
    jae .bad_path
    stosb
.next:
    jcxz .end
    lodsb
    dec cx
    jmp .char
.end:
    xor al, al
    stosb
.open:
    push cs
    pop ds
    mov dx, filename
    mov ax, 0x3d00
    int 0x21
    jnc .read
.bad_path:
    push cs
    pop ds
    inc byte [file_status]      ; 1 = cannot open
    jmp .done
.read:
    mov bx, ax
    mov byte [file_status], 2   ; empty or failed read
    mov eax, [file_offset]
    shr eax, 4
    mov dx, cs
    add ax, dx
    push ds
    mov ds, ax
    xor dx, dx
    mov cx, 0xfff1              ; read one byte beyond the accepted limit
    mov ah, 0x3f
    int 0x21
    pop ds
    jc .close
    test ax, ax
    jz .close
    cmp ax, 0xfff0
    jbe .ok
    inc byte [file_status]      ; 3 = file too large
    jmp .close
.ok:
    mov [file_size], ax
    mov byte [file_status], 0
.close:
    mov ah, 0x3e
    int 0x21
.done:

video:
    mov ah, 0x0f
    int 0x10
    mov [video_mode], al
    mov ax, 0x13
    int 0x10

enter:
    cli
    lgdt [gdtr]
    mov eax, cr0
    or al, 1
    mov cr0, eax
    jmp 0x08:protected

real_exit:
    mov ax, cs
    mov ds, ax
    mov es, ax
    mov ss, [real_ss]
    mov sp, stack_size
    sti

restore:
    xor ah, ah
    mov al, [video_mode]
    int 0x10

terminate:
    ; Counted output can include '$'. Bound legacy '$' strings too.
    mov dx, stdout_buf
    mov cx, [out_len]
    jcxz .legacy
    cmp cx, out_cap
    jbe .write
    mov cx, out_cap
    jmp .write
.legacy:
    cmp byte [stdout_buf], 0
    je .exit
    cld
    mov di, dx
    mov al, '$'
    mov cx, out_cap
    repne scasb
    jne .length
    dec di
.length:
    mov cx, di
    sub cx, dx
    jcxz .exit
.write:
    mov bx, 1
    mov ah, 0x40
    int 0x21
.exit:
    mov al, [exit_code]
    mov ah, 0x4c
    int 0x21

bits 32
; Optional initializer. The writer patches the two immediate operands and
; appends a jump to the program initializer, or a return if there is none.
zero_fill:
    mov edi, 0
    mov ecx, 0
    xor eax, eax
    rep stosb

; Protected-mode wrappers take the argument in EAX. Each is linked once on first use.
bits 32
puts:
    mov edx, eax
    mov ecx, [out_len]
.copy:
    mov al, [edx]
    test al, al
    jz .newline
    cmp ecx, out_cap
    jae .full
    mov [stdout_buf + ecx], al
    inc edx
    inc ecx
    jmp .copy
.newline:
    cmp ecx, out_cap - 2
    ja .full
    mov word [stdout_buf + ecx], 0x0a0d
    add ecx, 2
    xor eax, eax
    jmp .done
.full:
    or eax, -1
.done:
    mov [out_len], ecx
    ret

putchar:
    mov ecx, [out_len]
    cmp ecx, out_cap
    jae .full
    movzx eax, al
    mov [stdout_buf + ecx], al
    inc ecx
    mov [out_len], ecx
    ret
.full:
    or eax, -1
    ret
