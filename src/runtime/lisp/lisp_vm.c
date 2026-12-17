/* The Lisp evaluator's hardware-safe shape, as a capability.
 *
 * This is the base evaluator: numbers are raw words and a function value is its
 * index. A program that closes over a frame needs the tagged dialect, which is
 * src/runtime/lisp/lisp_vm_capture.c -- a second capability, so a program that
 * does not capture does not pay for the machinery.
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
    unsigned heap[LISP_HEAP_WORDS];
    unsigned heap_used = 0;
    unsigned sp = 0, fp = 0, depth = 0, pc = 0, result = 0, done = 0;

    while (!done && pc < count) {
        unsigned ins = code[pc];
        unsigned op = ins >> LISP_OP_SHIFT;
        unsigned payload = ins & LISP_PAYLOAD_MASK;
        pc = pc + 1;
        if (op == LISP_OP_NUM) {
            /* The payload is 28 bits, so a negative literal has to be
             * sign-extended: without this, -7 arrives as 2^28 - 7 and every
             * comparison against it is wrong. */
            stack[sp] = (payload & LISP_SIGN_BIT) ? (payload | ~LISP_PAYLOAD_MASK)
                                                  : payload;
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
            /* Signed, because the values are fixnums: an unsigned compare makes
             * (-1 < 0) false and every loop bound with a negative fails. */
            sp = sp - 1;
            if ((int)stack[sp - 1] < (int)stack[sp]) stack[sp - 1] = 1u;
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
        } else if (op == LISP_OP_VNEW) {
            /* A fresh vector is zeroed, like the IR heap and the C fixture. */
            unsigned n = stack[sp - 1], i;
            stack[sp - 1] = heap_used;
            for (i = 0; i < n && heap_used + i < LISP_HEAP_WORDS; i++)
                heap[heap_used + i] = 0u;
            heap_used = heap_used + n;
            if (heap_used > LISP_HEAP_WORDS) heap_used = LISP_HEAP_WORDS;
        } else if (op == LISP_OP_VGET) {
            unsigned index = stack[sp - 1], base = stack[sp - 2];
            unsigned offset = base + index;
            /* Only the words allocated by VNEW have been initialized. */
            stack[sp - 2] = offset < heap_used ? heap[offset] : 0u;
            sp = sp - 1;
        } else if (op == LISP_OP_VSET) {
            unsigned value = stack[sp - 1], index = stack[sp - 2], base = stack[sp - 3];
            unsigned offset = base + index;
            if (offset < heap_used) heap[offset] = value;
            stack[sp - 3] = value;
            sp = sp - 2;
        } else if (op == LISP_OP_TAILCALL) {
            /* A tail call reuses the current frame and return address: the
             * arguments are already on the stack and the callee's prologue
             * stores them over this frame, so a tail-recursive loop keeps one
             * frame and one slot of call depth. */
            pc = payload;
        } else if (op == LISP_OP_AND || op == LISP_OP_OR || op == LISP_OP_XOR ||
                   op == LISP_OP_SHL || op == LISP_OP_SHR) {
            unsigned b = stack[sp - 1], a = stack[sp - 2], r;
            if (op == LISP_OP_AND) r = a & b;
            else if (op == LISP_OP_OR) r = a | b;
            else if (op == LISP_OP_XOR) r = a ^ b;
            else if (op == LISP_OP_SHL) r = a << (b & 31u);
            else r = a >> (b & 31u);
            stack[sp - 2] = r;
            sp = sp - 1;
        } else if (op == LISP_OP_DIV || op == LISP_OP_MOD) {
            /* One divide serves both opcodes: the remainder is the dividend
             * minus the quotient times the divisor, so a program that uses both
             * still costs one sequential divider's worth of cycles per element.
             * Division by zero is defined as zero, which is what the host's
             * CORE evaluator answers as well -- an interpreter has to pick
             * something. */
            unsigned divisor = stack[sp - 1];
            unsigned dividend = stack[sp - 2];
            unsigned quotient = 0, remainder = 0;
            if (divisor != 0u) {
                quotient = (unsigned)((int)dividend / (int)divisor);
                remainder = dividend - quotient * divisor;
            }
            stack[sp - 2] = (op == LISP_OP_DIV) ? quotient : remainder;
            sp = sp - 1;
        } else if (op == LISP_OP_POP) {
            sp = sp - 1;              /* discard: the no-such-function path */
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
