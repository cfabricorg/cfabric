// Named local operands survive inlining and changes to the stack frame.
I64 AddOne(I64 value)
{
#ifdef HAS_ASM
    asm {
#ifdef IS_ARM_64
        LDR X9, [&value]
        ADD X9, X9, 1
        STR X9, [&value]
#endif
#ifdef IS_X86_64
        MOVQ RAX, &value[RBP]
        ADDQ RAX, 1
        MOVQ &value[RBP], RAX
#endif
#ifdef IS_RISCV
        ld t0, 0(&value)
        addi t0, t0, 1
        sd t0, 0(&value)
#endif
    };
    return value;
#else
    return value+1;
#endif
}

"AddOne(41)=%d\n", AddOne(41);
