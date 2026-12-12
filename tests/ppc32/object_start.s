# PPC32 object-mode startup stub: stack, kmain, spin.
# Assemble with an LLVM clang targeting powerpc-none-eabi:
#   clang --target=powerpc-none-eabi -m32 -c object_start.s
.section .text.start,"ax",@progbits
.globl _start
_start:
    lis 1, 0x0800
    bl kmain
1:  b 1b

# Console for the linked image: NS16550A UART on QEMU's bamboo machine.
.section .text.putchar,"ax",@progbits
.globl putchar
putchar:
    lis 4, 0xef60
    ori 4, 4, 0x0300
    stb 3, 0(4)
    li 3, 0
    blr
