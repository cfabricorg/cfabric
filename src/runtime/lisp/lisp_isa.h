/* The bytecode the compiler emits and the lowered evaluator runs.
 *
 * One table, two hosts: src/runtime/lisp/lisp_core.c compiles source into these
 * words and src/runtime/lisp/lisp_vm.c executes them. `tools/gen_core_unit.py`
 * inlines this header into both generated units, so neither side can drift from
 * the other -- and since one CORE unit can carry both bodies, the guard matters:
 * the text may appear twice in a single translation unit.
 *
 * Instruction word: bits 31..28 opcode, low 28 bits payload.
 *
 *   0  NUM    payload: a constant; push it
 *   1  ADD    2  SUB    3  MUL    4  LT          pop two, push one
 *   5  JZ     payload: target pc, if the popped value is zero
 *   6  JMP    payload: target pc
 *   7  HALT   stop; the result is the top of the stack
 *   8  LOAD   payload: slot; push the slot's value
 *   9  STORE  payload: slot; pop into it
 *  10  CALL   payload: entry pc; push a return address, open a frame
 *  11  RET    return to the caller, leaving the result on the stack
 *  12  DIV    pop two, push the quotient (zero when the divisor is zero)
 *  13  MOD    pop two, push the remainder
 *  14  POP    drop the top value
 *
 * A function name evaluates to its index, so a call through a parameter is a
 * value the compiler can test against each candidate function -- no indirect
 * call, and no representation a fixnum does not already have.
 *
 * A slot below LISP_FRAME_SLOTS names the current call's frame -- its
 * parameters, stored by the prologue -- and a slot at or above it names a
 * program global. One pair of opcodes therefore reaches both, and the compiler
 * decides which by how far it counts.
 *
 * The bounds are static because the caller allocates nothing: `cfrt_lisp_vm`
 * declares every array from these numbers, so a program's storage is known when
 * it is compiled rather than when it runs.
 */
#ifndef CF_LISP_ISA_H
#define CF_LISP_ISA_H 1

#define LISP_OP_SHIFT     28
#define LISP_PAYLOAD_MASK 0x0FFFFFFFu
#define LISP_SIGN_BIT     0x08000000u   /* bit 27 of a 28-bit signed payload */
#define LISP_WORD(op, payload) \
    (((unsigned)(op) << LISP_OP_SHIFT) | ((unsigned)(payload) & LISP_PAYLOAD_MASK))

enum {
    LISP_OP_NUM = 0, LISP_OP_ADD, LISP_OP_SUB, LISP_OP_MUL,
    LISP_OP_LT, LISP_OP_JZ, LISP_OP_JMP, LISP_OP_HALT,
    LISP_OP_LOAD, LISP_OP_STORE, LISP_OP_CALL, LISP_OP_RET,
    LISP_OP_DIV, LISP_OP_MOD, LISP_OP_POP,
};

#define LISP_FRAME_SLOTS  8    /* parameters per call */
#define LISP_GLOBAL_SLOTS 16   /* top-level defines */
#define LISP_CALL_DEPTH   8    /* nested calls, so recursion is bounded */
#define LISP_VALUE_DEPTH  16   /* operands on the value stack */

/* Slot numbers as the compiler writes them into LOAD and STORE. */
#define LISP_SLOT_FRAME(i)  ((unsigned)(i))
#define LISP_SLOT_GLOBAL(i) ((unsigned)(LISP_FRAME_SLOTS + (unsigned)(i)))

#endif /* CF_LISP_ISA_H */
