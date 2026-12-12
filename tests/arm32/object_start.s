@ ARM32 object-mode startup stub: stack, VFP enable, kmain, semihosting exit.
@ Assemble with:
@   clang --target=armv7-none-eabi -mcpu=cortex-a15 -c object_start.s
.syntax unified
.arm

.section .text.start,"ax",%progbits
.global _start
_start:
    movw r0, #0
    movt r0, #0x4800
    mov sp, r0
    mrc p15, 0, r0, c1, c0, 2
    orr r0, r0, #0x00F00000
    mcr p15, 0, r0, c1, c0, 2
    mov r0, #0x40000000
    vmsr fpexc, r0
    isb
    bl kmain
    mov r0, #0x18
    movw r1, #0x0026
    movt r1, #0x0002
    svc #0x123456
1:  b 1b

@ Console for the linked image: PL011 UART on QEMU's ARM virt machine.
.section .text.putchar,"ax",%progbits
.global putchar
putchar:
    movw r1, #0
    movt r1, #0x0900
    strb r0, [r1]
    bx lr
