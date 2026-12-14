/* The Lisp evaluator's hardware-safe shape, as a capability.
 *
 * A tree-walk recurses and an FSMD cannot, so the evaluator becomes a bytecode
 * VM: a program counter, a stack in a local array, and jumps. This is the body
 * F4 proved in simulation, now in the catalog: tools/gen_core_unit.py copies it
 * into the unit, and the frontend appends it to the program before parsing, so
 * the result is ordinary netlist cores and reaches native and RTL alike.
 *
 * Instruction: bits 31..28 opcode, low 28 payload.
 *   0 NUM  1 ADD  2 SUB  3 MUL  4 LT  5 JZ  6 JMP  7 HALT
 *
 * The rules for a LOWERED body: pointer-free arithmetic on the caller's words,
 * no recursion, no libc, and static helpers named per capability.
 */
unsigned cfrt_lisp_vm(unsigned *code, unsigned count) {
    unsigned stack[16];
    unsigned sp = 0, pc = 0, result = 0, done = 0;

    while (!done && pc < count) {
        unsigned ins = code[pc];
        unsigned op = ins >> 28;
        pc = pc + 1;
        if (op == 0) {
            stack[sp] = ins & 0x0FFFFFFFu;
            sp = sp + 1;
        } else if (op == 1) {
            sp = sp - 1;
            stack[sp - 1] = stack[sp - 1] + stack[sp];
        } else if (op == 2) {
            sp = sp - 1;
            stack[sp - 1] = stack[sp - 1] - stack[sp];
        } else if (op == 3) {
            sp = sp - 1;
            stack[sp - 1] = stack[sp - 1] * stack[sp];
        } else if (op == 4) {
            sp = sp - 1;
            if (stack[sp - 1] < stack[sp]) stack[sp - 1] = 1u;
            else stack[sp - 1] = 0u;
        } else if (op == 5) {
            sp = sp - 1;
            if (stack[sp] == 0u) pc = ins & 0x0FFFFFFFu;
        } else if (op == 6) {
            pc = ins & 0x0FFFFFFFu;
        } else {
            result = stack[sp - 1];
            done = 1;
        }
    }
    return result;
}
