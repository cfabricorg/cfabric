; Optional DOS small-model routines. All branches are local to a fragment.
cpu 8086
bits 16

; DS = PSP, ES = data segment, DI = argv table. Leave argc and argv
; on the stack, with DS restored to the application data segment.
argv:
    push di
    lea bx, [di + 32]          ; 16 near pointers, then token storage
    xor ax, ax
    mov [es:bx], al            ; argv[0] = ""
    mov ax, bx
    stosw
    inc bx
    mov dx, 1
    mov si, 0x80
    lodsb
    and ax, 0x7f
    mov cx, ax
.skip:
    jcxz .done
    lodsb
    dec cx
    cmp al, ' '
    jbe .skip
    cmp dx, 15                 ; reserve the final NULL pointer
    jae .done
    mov [es:di], bx
    add di, 2
    inc dx
    xor ah, ah                 ; quote state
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
    mov [es:bx], al
    inc bx
.next:
    jcxz .end
    lodsb
    dec cx
    jmp .char
.end:
    mov byte [es:bx], 0
    inc bx
    jmp .skip
.done:
    xor ax, ax
    stosw
    push es
    pop ds
    push dx

; DS:SI = ASCIIZ string. Return zero in AX.
puts:
    lodsb
    test al, al
    jz .newline
    mov dl, al
    mov ah, 2
    int 0x21
    jmp puts
.newline:
    mov dl, 13
    mov ah, 2
    int 0x21
    mov dl, 10
    mov ah, 2
    int 0x21
    xor ax, ax
    ret
