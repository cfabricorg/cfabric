# RV32 object-mode startup stub: stack, FPU enable, kmain, test-finisher exit.
# Assemble with:
#   riscv64-elf-as -march=rv32imafdc -mabi=ilp32d -o object_start.o object_start.s
.section .text.start,"ax",@progbits
.global _start
_start:
    csrr t0, mhartid
    beqz t0, 1f
0:  wfi
    j 0b
1:  li t1, 0x6000
    csrs mstatus, t1
    la sp, _stack_top
    call kmain
    li t0, 0x100000
    li t1, 0x5555
    sw t1, 0(t0)
2:  j 2b

# Console for the linked image: NS16550A UART on QEMU's RISC-V virt machine.
.section .text.putchar,"ax",@progbits
.global putchar
putchar:
    li t1, 0x10000000
    sb a0, 0(t1)
    li a0, 0
    ret

.section .bss
.align 4
_stack:
    .space 65536
_stack_top:
