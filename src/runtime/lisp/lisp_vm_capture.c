/* The Lisp evaluator with capture, as a second capability.
 *
 * Same instruction set as src/runtime/lisp/lisp_vm.c, plus the tagged value
 * dialect and the CLOSURE/ENV opcodes. It is a separate LOWERED capability
 * because it costs about 1,900 LUTs more than the base evaluator, and a program
 * that never closes over a frame should not pay for it. The compiler picks the
 * dialect, and the frontend emits a call to the capability that matches.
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
 * A value is tagged in its low bit -- a fixnum is `n << 1`, a closure is
 * `(environment << 9) | (function << 1) | 1` -- so arithmetic untags, computes
 * and retags. Constant shifts, so the tag is wiring on the circuit, and it is
 * what makes a captured frame a value no number can imitate.
 *
 * The rules for a LOWERED body: pointer-free arithmetic on the caller's words,
 * no recursion, no libc, and static helpers named per capability.
 */
#include "lisp_isa.h"

/* Tagged to a fixnum and back. The tag is one bit, and the arithmetic shift is
 * exact because a tagged value is always even. */
static int lisp_untag(unsigned value) { return (int)value >> 1; }
static unsigned lisp_tag(int value) { return (unsigned)value << 1; }

unsigned cfrt_lisp_vm_capture(unsigned *code, unsigned count) {
    unsigned stack[LISP_VALUE_DEPTH];
    unsigned frame[LISP_CALL_DEPTH * LISP_FRAME_SLOTS];
    unsigned globals[LISP_GLOBAL_SLOTS];
    unsigned calls[LISP_CALL_DEPTH];
    unsigned saved_env[LISP_CALL_DEPTH];
    unsigned env[LISP_ENV_WORDS];
    unsigned sp = 0, fp = 0, depth = 0, pc = 0, result = 0, done = 0;
    unsigned heap[LISP_HEAP_WORDS];
    unsigned heap_used = 0;
    unsigned env_base = 0, env_used = 0;

    while (!done && pc < count) {
        unsigned ins = code[pc];
        unsigned op = ins >> LISP_OP_SHIFT;
        unsigned payload = ins & LISP_PAYLOAD_MASK;
        pc = pc + 1;
        if (op == LISP_OP_NUM) {
            /* The payload is 28 bits, so a negative literal has to be
             * sign-extended before it is tagged: without this, -7 arrives as
             * 2^28 - 7 and every comparison against it is wrong. */
            unsigned raw = (payload & LISP_SIGN_BIT)
                               ? (payload | ~LISP_PAYLOAD_MASK)
                               : payload;
            stack[sp] = raw << 1;
            sp = sp + 1;
        } else if (op == LISP_OP_ADD) {
            sp = sp - 1;
            stack[sp - 1] = lisp_tag(lisp_untag(stack[sp - 1]) + lisp_untag(stack[sp]));
        } else if (op == LISP_OP_SUB) {
            sp = sp - 1;
            stack[sp - 1] = lisp_tag(lisp_untag(stack[sp - 1]) - lisp_untag(stack[sp]));
        } else if (op == LISP_OP_MUL) {
            sp = sp - 1;
            stack[sp - 1] = lisp_tag(lisp_untag(stack[sp - 1]) * lisp_untag(stack[sp]));
        } else if (op == LISP_OP_LT) {
            /* Signed, because the values are fixnums: an unsigned compare makes
             * (-1 < 0) false and every loop bound with a negative fails. */
            sp = sp - 1;
            if (lisp_untag(stack[sp - 1]) < lisp_untag(stack[sp]))
                stack[sp - 1] = lisp_tag(1);
            else
                stack[sp - 1] = 0u;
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
            /* Every call carries an environment: a plain call pushes zero, a
             * call through a closure pushes the offset its value carries. The
             * callee never discovers the difference. */
            unsigned next_env = stack[sp - 1];
            sp = sp - 1;
            if (depth < LISP_CALL_DEPTH) {
                calls[depth] = pc;
                saved_env[depth] = env_base;
                depth = depth + 1;
                fp = fp + LISP_FRAME_SLOTS;
                env_base = next_env;
                pc = payload;
            } else {
                done = 1;         /* the call depth is the program's bound */
            }
        } else if (op == LISP_OP_AND || op == LISP_OP_OR || op == LISP_OP_XOR ||
                   op == LISP_OP_SHL || op == LISP_OP_SHR) {
            unsigned b = (unsigned)lisp_untag(stack[sp - 1]);
            unsigned a = (unsigned)lisp_untag(stack[sp - 2]);
            unsigned r;
            if (op == LISP_OP_AND) r = a & b;
            else if (op == LISP_OP_OR) r = a | b;
            else if (op == LISP_OP_XOR) r = a ^ b;
            else if (op == LISP_OP_SHL) r = a << (b & 31u);
            else r = a >> (b & 31u);
            stack[sp - 2] = lisp_tag((int)r);
            sp = sp - 1;
        } else if (op == LISP_OP_DIV || op == LISP_OP_MOD) {
            /* One divide serves both opcodes: the remainder is the dividend
             * minus the quotient times the divisor, so a program that uses both
             * still costs one sequential divider's worth of cycles per element.
             * Division by zero is defined as zero, which is what the host's
             * CORE evaluator answers as well -- an interpreter has to pick
             * something. */
            int divisor = lisp_untag(stack[sp - 1]);
            int dividend = lisp_untag(stack[sp - 2]);
            int quotient = 0, remainder = 0;
            if (divisor != 0) {
                quotient = dividend / divisor;
                remainder = dividend - quotient * divisor;
            }
            stack[sp - 2] = lisp_tag(op == LISP_OP_DIV ? quotient : remainder);
            sp = sp - 1;
        } else if (op == LISP_OP_POP) {
            sp = sp - 1;              /* discard: the no-such-function path */
        } else if (op == LISP_OP_CALLABLE) {
            stack[sp - 1] = stack[sp - 1] & LISP_CALLABLE_MASK;
        } else if (op == LISP_OP_ENV_OF) {
            stack[sp - 1] = stack[sp - 1] >> LISP_ENV_SHIFT;
        } else if (op == LISP_OP_CAPTURE) {
            /* One value per opcode, so the environment needs no copy loop. The
             * allocator still advances past a full environment; CLOSURE is what
             * detects that and answers zero rather than a truncated frame. */
            sp = sp - 1;
            if (env_used < LISP_ENV_WORDS) env[env_used] = stack[sp];
            env_used = env_used + 1;
        } else if (op == LISP_OP_CLOSURE) {
            unsigned caps = payload >> 8;
            unsigned func = payload & 0xFFu;
            unsigned start = env_used - caps;
            if (start + caps <= LISP_ENV_WORDS)
                stack[sp] = (start << LISP_ENV_SHIFT) | (func << 1) | LISP_CLOSURE_MARK;
            else
                stack[sp] = 0u;
            sp = sp + 1;
        } else if (op == LISP_OP_ENV_LOAD) {
            stack[sp] = env[env_base + payload];
            sp = sp + 1;
        } else if (op == LISP_OP_VNEW) {
            unsigned n = (unsigned)lisp_untag(stack[sp - 1]), i;
            stack[sp - 1] = lisp_tag((int)heap_used);
            for (i = 0; i < n && heap_used + i < LISP_HEAP_WORDS; i++)
                heap[heap_used + i] = 0u;
            heap_used = heap_used + n;
            if (heap_used > LISP_HEAP_WORDS) heap_used = LISP_HEAP_WORDS;
        } else if (op == LISP_OP_VGET) {
            unsigned index = (unsigned)lisp_untag(stack[sp - 1]);
            unsigned base = (unsigned)lisp_untag(stack[sp - 2]);
            unsigned offset = base + index;
            stack[sp - 2] = offset < LISP_HEAP_WORDS ? heap[offset] : 0u;
            sp = sp - 1;
        } else if (op == LISP_OP_VSET) {
            unsigned value = stack[sp - 1];
            unsigned index = (unsigned)lisp_untag(stack[sp - 2]);
            unsigned base = (unsigned)lisp_untag(stack[sp - 3]);
            unsigned offset = base + index;
            if (offset < LISP_HEAP_WORDS) heap[offset] = value;
            stack[sp - 3] = value;
            sp = sp - 2;
        } else if (op == LISP_OP_RET) {
            if (depth == 0) {
                done = 1;
            } else {
                depth = depth - 1;
                fp = fp - LISP_FRAME_SLOTS;
                env_base = saved_env[depth];
                pc = calls[depth];
            }
        } else {
            result = (unsigned)lisp_untag(stack[sp - 1]);
            done = 1;
        }
    }
    return result;
}
