# MIPS32 object-mode startup stub: stack, kmain, spin.
# Assemble with an LLVM clang targeting mips-unknown-linux:
#   clang --target=mips-unknown-linux -mabi=32 -c object_start.s
    .set noreorder
    .set noat
.section .text.start,"ax",@progbits
.globl _start
_start:
    lui   $sp, 0x8800
    jal   kmain
    nop
1:  b 1b
    nop

# Console for the linked image: the malta FPGA 16550 UART.
.section .text.putchar,"ax",@progbits
.globl putchar
putchar:
    lui   $8, 0xbf00
    ori   $8, $8, 0x0900
    sb    $4, 0($8)
    jr    $ra
    nop
