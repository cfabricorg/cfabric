/* The Lisp evaluator's hardware-safe shape, as a capability.
 *
 * A tree-walk recurses and an FSMD cannot, so the evaluator becomes a bytecode
 * VM: a program counter, frames addressed by a frame pointer, and jumps. This is
 * the body F4 proved in simulation, now in the catalog: tools/gen_core_unit.py
 * copies it into the unit, and the frontend appends it to the program before
 * parsing, so the result is ordinary netlist cores and reaches native and RTL
 * alike.
 *
 * The instruction set is src/runtime/lisp/lisp_isa.h, inlined into the unit by
 * the generator: the compiler in lisp_core.c writes these words and this file
 * reads them, one table and no convention to drift.
 *
 * A call pushes a return address, opens a frame of LISP_FRAME_SLOTS words and
 * jumps to the callee's entry. The callee's prologue is a run of STOREs that pop
 * the arguments the caller pushed, so the convention needs no register ABI: the
 * values arrive on the stack, the callee names them by slot.
 *
 * The rules for a LOWERED body: pointer-free arithmetic on the caller's words,
 * no recursion, no libc, and static helpers named per capability.
 */
#include "lisp_isa.h"

unsigned cfrt_lisp_vm(unsigned *code, unsigned count) {
    unsigned stack[LISP_VALUE_DEPTH];
    unsigned frame[LISP_CALL_DEPTH * LISP_FRAME_SLOTS];
    unsigned globals[LISP_GLOBAL_SLOTS];
    unsigned calls[LISP_CALL_DEPTH];
    unsigned sp = 0, fp = 0, depth = 0, pc = 0, result = 0, done = 0;

    while (!done && pc < count) {
        unsigned ins = code[pc];
        unsigned op = ins >> LISP_OP_SHIFT;
        unsigned payload = ins & LISP_PAYLOAD_MASK;
        pc = pc + 1;
        if (op == LISP_OP_NUM) {
            stack[sp] = payload;
            sp = sp + 1;
        } else if (op == LISP_OP_ADD) {
            sp = sp - 1;
            stack[sp - 1] = stack[sp - 1] + stack[sp];
        } else if (op == LISP_OP_SUB) {
            sp = sp - 1;
            stack[sp - 1] = stack[sp - 1] - stack[sp];
        } else if (op == LISP_OP_MUL) {
            sp = sp - 1;
            stack[sp - 1] = stack[sp - 1] * stack[sp];
        } else if (op == LISP_OP_LT) {
            sp = sp - 1;
            if (stack[sp - 1] < stack[sp]) stack[sp - 1] = 1u;
            else stack[sp - 1] = 0u;
        } else if (op == LISP_OP_JZ) {
            sp = sp - 1;
            if (stack[sp] == 0u) pc = payload;
        } else if (op == LISP_OP_JMP) {
            pc = payload;
        } else if (op == LISP_OP_LOAD) {
            if (payload < LISP_FRAME_SLOTS) stack[sp] = frame[fp + payload];
            else stack[sp] = globals[payload - LISP_FRAME_SLOTS];
            sp = sp + 1;
        } else if (op == LISP_OP_STORE) {
            sp = sp - 1;
            if (payload < LISP_FRAME_SLOTS) frame[fp + payload] = stack[sp];
            else globals[payload - LISP_FRAME_SLOTS] = stack[sp];
        } else if (op == LISP_OP_CALL) {
            if (depth < LISP_CALL_DEPTH) {
                calls[depth] = pc;
                depth = depth + 1;
                fp = fp + LISP_FRAME_SLOTS;
                pc = payload;
            } else {
                done = 1;         /* the call depth is the program's bound */
            }
        } else if (op == LISP_OP_RET) {
            if (depth == 0) {
                done = 1;
            } else {
                depth = depth - 1;
                fp = fp - LISP_FRAME_SLOTS;
                pc = calls[depth];
            }
        } else {
            result = stack[sp - 1];
            done = 1;
        }
    }
    return result;
}
