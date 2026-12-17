/* Lisp bytecode -> CFabric IR, directly.
 *
 * The bytecode compiler in lisp_core.c already did the hard part: it resolved
 * names, frames, calls and globals into a linear program. This file lowers that
 * program to the compiler's own IR instead of emitting C around an interpreter:
 * one CFabric core per Lisp function, one core for the top-level program, a
 * register (flop slot) per frame slot and per live bytecode-stack position, and
 * ordinary labels and branches for control flow.
 *
 * The bytecode stack is symbolic inside a block and materialized into flop
 * slots at block boundaries. A stack depth is computed for every reachable
 * instruction first; a join with two different depths, an out-of-subset opcode,
 * or a capture program refuses the lowering and the caller falls back to the VM
 * path, so the interpreter stays the reference for everything not handled here.
 *
 * Numbers are 32-bit words, as in the VM. Every arithmetic result is sign
 * extended with OP_SXTW (so 32-bit wrap is explicit), comparisons are signed,
 * and division by zero yields zero through a guarded branch -- the x86 divider
 * traps where arm64 does not, so the divide must not be speculated. */
#include "frontend/frontend.h"
#include "cfabric_ir.h"
#include "cf_str.h"

void lisp_die(int line, const char *fmt, ...) __attribute__((noreturn));

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../runtime/lisp/lisp_isa.h"

#define LIR_MAX_FUNCS   64
#define LIR_NOT_REACHED 0xFFFFu
#define LIR_STACK_BASE  LISP_FRAME_SLOTS
#define LIR_STACK_FRAMES 32

typedef struct {
    unsigned entry;
    unsigned end;
    unsigned arity;
    unsigned core;
} LirFunc;

typedef struct {
    const unsigned *code;
    unsigned count;
    uint32_t globals_off;
    LirFunc funcs[LIR_MAX_FUNCS];
    unsigned func_count;
    unsigned main_start;
    unsigned main_core;
} LirProgram;

static unsigned lir_op(unsigned word) { return word >> LISP_OP_SHIFT; }
static unsigned lir_payload(unsigned word) { return word & LISP_PAYLOAD_MASK; }
static int32_t lir_signed_num(unsigned word) {
    unsigned p = lir_payload(word);
    if (p & LISP_SIGN_BIT) p |= ~LISP_PAYLOAD_MASK;
    return (int32_t)p;
}

static LirFunc *lir_find_func(LirProgram *p, unsigned entry) {
    for (unsigned i = 0; i < p->func_count; i++)
        if (p->funcs[i].entry == entry) return &p->funcs[i];
    return NULL;
}

/* Decode the program layout: the CALL targets are the function entries, and a
 * leading JMP jumps over the function bodies to the top-level program. */
static int lir_layout(LirProgram *p) {
    for (unsigned pc = 0; pc < p->count; pc++) {
        if (lir_op(p->code[pc]) != LISP_OP_CALL &&
            lir_op(p->code[pc]) != LISP_OP_TAILCALL) continue;
        unsigned target = lir_payload(p->code[pc]);
        if (target >= p->count) return 0;
        if (lir_find_func(p, target)) continue;
        if (p->func_count == LIR_MAX_FUNCS) return 0;
        p->funcs[p->func_count++].entry = target;
    }
    for (unsigned i = 1; i < p->func_count; i++) {
        LirFunc f = p->funcs[i];
        unsigned j = i;
        while (j && p->funcs[j - 1].entry > f.entry) {
            p->funcs[j] = p->funcs[j - 1];
            j--;
        }
        p->funcs[j] = f;
    }
    p->main_start = lir_op(p->code[0]) == LISP_OP_JMP ? lir_payload(p->code[0]) : 0;
    if (p->main_start >= p->count) return 0;
    for (unsigned i = 0; i < p->func_count; i++) {
        unsigned limit = i + 1 < p->func_count ? p->funcs[i + 1].entry : p->main_start;
        if (p->funcs[i].entry >= limit) return 0;
        p->funcs[i].end = limit;
    }
    /* Function arity from the prologue: STOREs count down from arity-1 to 0. */
    for (unsigned i = 0; i < p->func_count; i++) {
        LirFunc *f = &p->funcs[i];
        unsigned pc = f->entry;
        unsigned arity = 0;
        if (pc < f->end && lir_op(p->code[pc]) == LISP_OP_STORE) {
            unsigned top = lir_payload(p->code[pc]);
            if (top >= LISP_FRAME_SLOTS) return 0;
            arity = top + 1;
            if (pc + arity > f->end) return 0;
            for (unsigned k = 0; k < arity; k++) {
                if (lir_op(p->code[pc + k]) != LISP_OP_STORE ||
                    lir_payload(p->code[pc + k]) != arity - 1 - k)
                    return 0;
            }
        }
        f->arity = arity;
    }
    return 1;
}

/* Does the call graph among the compiled functions contain a cycle? The HLS
 * backend cannot synthesize a recursive call (a Verilog module cannot contain
 * itself), so recursive programs keep the bytecode VM on RTL while native and
 * object targets use the directly lowered cores. */
static int lir_reaches(LirProgram *p, unsigned from, unsigned to, uint8_t *seen) {
    if (from == to) return 1;
    if (seen[from]) return 0;
    seen[from] = 1;
    LirFunc *f = &p->funcs[from];
    for (unsigned pc = f->entry; pc < f->end; pc++) {
        if (lir_op(p->code[pc]) != LISP_OP_CALL &&
            lir_op(p->code[pc]) != LISP_OP_TAILCALL) continue;
        unsigned target = lir_payload(p->code[pc]);
        for (unsigned i = 0; i < p->func_count; i++)
            if (p->funcs[i].entry == target && lir_reaches(p, i, to, seen)) return 1;
    }
    return 0;
}

static int lir_recursive(LirProgram *p) {
    for (unsigned i = 0; i < p->func_count; i++) {
        uint8_t seen[LIR_MAX_FUNCS];
        memset(seen, 0, sizeof(seen));
        LirFunc *f = &p->funcs[i];
        for (unsigned pc = f->entry; pc < f->end; pc++) {
            if (lir_op(p->code[pc]) != LISP_OP_CALL &&
                lir_op(p->code[pc]) != LISP_OP_TAILCALL) continue;
            unsigned target = lir_payload(p->code[pc]);
            for (unsigned j = 0; j < p->func_count; j++)
                if (p->funcs[j].entry == target && lir_reaches(p, j, i, seen)) return 1;
        }
    }
    return 0;
}

static int lir_supported(unsigned word) {
    unsigned op = lir_op(word);
    return op <= LISP_OP_MOD || op == LISP_OP_POP || op == LISP_OP_HALT ||
           op == LISP_OP_TAILCALL ||
           (op >= LISP_OP_AND && op <= LISP_OP_VSET);
}

/* Walk one region [start, end) and compute the bytecode-stack depth at every
 * reachable instruction, in absolute pc indices. Returns 0 on an unsupported
 * opcode, a malformed branch, an underflow, overflow of the value stack, or two
 * predecessors that disagree about the depth. */
static int lir_depths(LirProgram *p, unsigned start, unsigned end,
                      unsigned start_pc, unsigned start_depth, unsigned *depth) {
    unsigned *queue = malloc((size_t)(end - start + 1) * sizeof(unsigned));
    unsigned head = 0, tail = 0;
    if (!queue) return 0;
    for (unsigned i = start; i < end; i++) depth[i] = LIR_NOT_REACHED;

    depth[start_pc] = start_depth;
    queue[tail++] = start_pc;
    while (head < tail) {
        unsigned pc = queue[head++];
        unsigned d = depth[pc];
        if (pc < start || pc >= end) { free(queue); return 0; }
        unsigned word = p->code[pc];
        if (!lir_supported(word)) { free(queue); return 0; }
        unsigned op = lir_op(word);
        unsigned payload = lir_payload(word);
        unsigned out = LIR_NOT_REACHED;
        int fallthrough = 1, has_target = 0;
        unsigned target = 0;
        if (d > LISP_VALUE_DEPTH) { free(queue); return 0; }
        switch (op) {
        case LISP_OP_NUM:
        case LISP_OP_LOAD:
            out = d + 1;
            if (out > LISP_VALUE_DEPTH) { free(queue); return 0; }
            break;
        case LISP_OP_ADD: case LISP_OP_SUB: case LISP_OP_MUL:
        case LISP_OP_LT: case LISP_OP_DIV: case LISP_OP_MOD:
        case LISP_OP_AND: case LISP_OP_OR: case LISP_OP_XOR:
        case LISP_OP_SHL: case LISP_OP_SHR: case LISP_OP_VGET:
            if (d < 2) { free(queue); return 0; }
            out = d - 1;
            break;
        case LISP_OP_VNEW:
            if (d < 1) { free(queue); return 0; }
            out = d;
            break;
        case LISP_OP_VSET:
            if (d < 3) { free(queue); return 0; }
            out = d - 2;
            break;
        case LISP_OP_JZ:
            if (d < 1) { free(queue); return 0; }
            out = d - 1;
            has_target = 1;
            target = payload;
            break;
        case LISP_OP_JMP:
            out = d;
            fallthrough = 0;
            has_target = 1;
            target = payload;
            break;
        case LISP_OP_STORE:
        case LISP_OP_POP:
            if (d < 1) { free(queue); return 0; }
            out = d - 1;
            break;
        case LISP_OP_CALL: {
            LirFunc *f = lir_find_func(p, payload);
            if (!f) { free(queue); return 0; }
            if (d < f->arity) { free(queue); return 0; }
            out = d - f->arity + 1;
            if (out > LISP_VALUE_DEPTH) { free(queue); return 0; }
            break;
        }
        case LISP_OP_TAILCALL: {
            LirFunc *f = lir_find_func(p, payload);
            if (!f) { free(queue); return 0; }
            if (d < f->arity) { free(queue); return 0; }
            fallthrough = 0;
            break;
        }
        case LISP_OP_RET:
        case LISP_OP_HALT:
            if (d < 1) { free(queue); return 0; }
            fallthrough = 0;
            break;
        default:
            free(queue);
            return 0;
        }
        if (has_target) {
            if (target < start || target >= end) { free(queue); return 0; }
            if (depth[target] == LIR_NOT_REACHED) {
                depth[target] = out;
                queue[tail++] = target;
            } else if (depth[target] != out) {
                free(queue);
                return 0;
            }
        }
        if (fallthrough) {
            unsigned next = pc + 1;
            if (next >= end) { free(queue); return 0; }
            if (depth[next] == LIR_NOT_REACHED) {
                depth[next] = out;
                queue[tail++] = next;
            } else if (depth[next] != out) {
                free(queue);
                return 0;
            }
        }
    }
    free(queue);
    return 1;
}

/* --- emission helpers ---------------------------------------------------- */

static uint16_t lir_node(uint8_t op, uint8_t flags, uint8_t aux,
                         uint16_t a, uint16_t b, uint16_t c, int32_t imm) {
    if (g_cf.node_count >= MAX_NODES) lisp_die(0, "netlist node limit exceeded");
    return cf_ir_append(op, flags, aux, a, b, c, imm);
}

static uint16_t lir_const32(int32_t value) {
    return lir_node(OP_CONST, FLAG_PURE | (value >= 0 ? FLAG_NONNEG : 0), 0,
                    WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)cf_add_const(value));
}

static uint16_t lir_sxtw(uint16_t wire) {
    return lir_node(OP_SXTW, FLAG_PURE, 0, wire, WIRE_NONE, WIRE_NONE, 0);
}

static unsigned lir_new_slot(IPCore *core) {
    if (core->num_locals >= MAX_LOCALS)
        lisp_die(0, "too many local slots in one function");
    cf_flop_count(core, 0);
    return cf_add_core_slot(core, (FlopSlot){0});
}

static void lir_ensure_slots(IPCore *core, unsigned count) {
    while (core->num_locals < count) (void)lir_new_slot(core);
}

#define LIR_HEAP_USED_OFF(p) ((p)->globals_off + LISP_GLOBAL_SLOTS * 4u + LISP_HEAP_WORDS * 4u)
#define LIR_HEAP_OFF(p)      ((p)->globals_off + LISP_GLOBAL_SLOTS * 4u)

static uint32_t lir_globals(LirProgram *p) {
    unsigned size = LISP_GLOBAL_SLOTS * 4u + LISP_HEAP_WORDS * 4u + 4u;
    g_cf.data_used = (g_cf.data_used + 3u) & ~3u;
    if (g_cf.global_count == MAX_GLOBALS || size > DATA_ARENA_SIZE - g_cf.data_used)
        lisp_die(0, "global storage limit exceeded");
    uint32_t offset = g_cf.data_used;
    GlobalVar *g = &g_cf.globals[g_cf.global_count++];
    *g = (GlobalVar){.type = (CType){.base = TY_I32}, .data_off = offset,
                     .byte_size = size, .is_static = true, .alignment = 4,
                     .has_init = true};
    snprintf(g->name, sizeof(g->name), "__cf_lisp_globals_%u", g_cf.global_count);
    g_cf.data_used += size;
    (void)p;
    return offset;
}

static uint16_t lir_global_addr(LirProgram *p, unsigned slot) {
    return lir_node(OP_GLOB_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                    (int32_t)(p->globals_off + slot * 4u));
}

static void lir_global_store(LirProgram *p, unsigned slot, uint16_t value) {
    uint16_t address = lir_global_addr(p, slot);
    lir_node(OP_MEM_ST, 0, MEM_I32, address, WIRE_NONE, value, 0);
}

static uint16_t lir_global_load(LirProgram *p, unsigned slot) {
    uint16_t address = lir_global_addr(p, slot);
    uint16_t value = lir_node(OP_MEM_LD, FLAG_PURE, MEM_I32, address, WIRE_NONE,
                              WIRE_NONE, 0);
    return lir_sxtw(value);
}

/* printf("%d\n", value): the result is both printed and returned, so the host
 * prints it and the testbench reports RESULT from the same core. */
static int lir_printf(void) {
    for (unsigned i = 0; i < g_cf.extern_count; i++)
        if (strcmp(g_cf.externs[i].name, "printf") == 0) return (int)i;
    if (g_cf.extern_count == MAX_EXTERNS)
        lisp_die(0, "too many native symbols");
    unsigned id = g_cf.extern_count++;
    CType params[2] = {{.base = TY_I8, .ptr_depth = 1}, {.base = TY_I32}};
    ExternFn *e = &g_cf.externs[id];
    *e = (ExternFn){.ret_type = (CType){.base = TY_I32}, .num_params = 2,
                    .is_variadic = 1,
                    .param_offset = cf_reserve_param_types(2)};
    cf_str_terminate(e->name, CF_STR_LIT("printf"));
    memcpy(g_cf.param_types + e->param_offset, params, sizeof(params));
    return (int)id;
}

static void lir_print_result(IPCore *core, uint16_t value) {
    int id = lir_printf();
    uint32_t format = cf_store_literal("%d\n", 4);
    uint16_t address = lir_node(OP_STR_ADDR, FLAG_PURE, 0, WIRE_NONE,
                                WIRE_NONE, WIRE_NONE, (int32_t)format);
    uint16_t a0 = lir_node(OP_ARG, 0, 0, address, WIRE_NONE, WIRE_NONE, 4);
    g_cf.nodes[a0].next = UINT16_MAX;          /* the fixed format argument */
    uint16_t a1 = lir_node(OP_ARG, 0, 1, value, WIRE_NONE, WIRE_NONE, 4);
    g_cf.nodes[a1].next = 0;                   /* first variadic argument */
    uint16_t call = lir_node(OP_EXTERN_CALL, 0, 2, WIRE_NONE, WIRE_NONE, WIRE_NONE, id);
    g_cf.nodes[call].next = 1;                 /* one variadic argument */
    core->has_calls = true;
}

static uint16_t lir_global_word_load(LirProgram *p, uint32_t address) {
    (void)p;
    uint16_t addr = lir_node(OP_GLOB_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE,
                             WIRE_NONE, (int32_t)address);
    return lir_node(OP_MEM_LD, FLAG_PURE, MEM_I32, addr, WIRE_NONE, WIRE_NONE, 0);
}

static void lir_global_word_store(LirProgram *p, uint32_t address, uint16_t value) {
    uint16_t addr = lir_node(OP_GLOB_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE,
                             WIRE_NONE, (int32_t)address);
    lir_node(OP_MEM_ST, 0, MEM_I32, addr, WIRE_NONE, value, 0);
    (void)p;
}

/* make-vector: bump-allocate words from the fixed heap; returns the base. */
static uint16_t lir_vnew(IPCore *core, LirProgram *p, uint16_t n) {
    uint32_t used_off = LIR_HEAP_USED_OFF(p);
    uint16_t base = lir_sxtw(lir_global_word_load(p, used_off));
    uint16_t sum = lir_node(OP_ADD, FLAG_PURE, 0, base, n, WIRE_NONE, 0);
    uint16_t limit = lir_const32(LISP_HEAP_WORDS);
    uint16_t over = lir_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_HI, sum, limit,
                             WIRE_NONE, 0);
    uint16_t clamped = lir_node(OP_MUX, FLAG_PURE, 0, limit, sum, over, 0);
    lir_global_word_store(p, used_off, clamped);
    (void)core;
    return base;
}

/* Match the VM: only words allocated by make-vector are accessible. */
static uint16_t lir_vget(IPCore *core, LirProgram *p, uint16_t base, uint16_t index) {
    uint16_t offset = lir_node(OP_ADD, FLAG_PURE, 0, base, index, WIRE_NONE, 0);
    uint16_t limit = lir_global_word_load(p, LIR_HEAP_USED_OFF(p));
    uint16_t out = lir_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_HS, offset, limit,
                            WIRE_NONE, 0);
    uint16_t zero = lir_const32(0);
    uint16_t slot = lir_new_slot(core);
    lir_node(OP_FFLOP_WR, 0, 0, zero, WIRE_NONE, WIRE_NONE, slot);
    uint32_t done = cf_new_label(0);
    lir_node(OP_BRNZ, 0, 0, out, WIRE_NONE, WIRE_NONE, (int32_t)done);
    uint16_t bytes = lir_node(OP_SHL, FLAG_PURE, 0, offset, lir_const32(2),
                              WIRE_NONE, 0);
    uint16_t addr = lir_node(OP_GLOB_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE,
                             WIRE_NONE, (int32_t)LIR_HEAP_OFF(p));
    addr = lir_node(OP_ADD, FLAG_PURE, 0, addr, bytes, WIRE_NONE, 0);
    uint16_t value = lir_node(OP_MEM_LD, FLAG_PURE, MEM_I32, addr, WIRE_NONE,
                              WIRE_NONE, 0);
    lir_node(OP_FFLOP_WR, 0, 0, lir_sxtw(value), WIRE_NONE, WIRE_NONE, slot);
    lir_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)done);
    return lir_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, slot);
}

static uint16_t lir_vset(LirProgram *p, uint16_t base, uint16_t index, uint16_t value) {
    uint16_t offset = lir_node(OP_ADD, FLAG_PURE, 0, base, index, WIRE_NONE, 0);
    uint16_t limit = lir_global_word_load(p, LIR_HEAP_USED_OFF(p));
    uint16_t out = lir_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_HS, offset, limit,
                            WIRE_NONE, 0);
    uint32_t done = cf_new_label(0);
    lir_node(OP_BRNZ, 0, 0, out, WIRE_NONE, WIRE_NONE, (int32_t)done);
    uint16_t bytes = lir_node(OP_SHL, FLAG_PURE, 0, offset, lir_const32(2),
                              WIRE_NONE, 0);
    uint16_t addr = lir_node(OP_GLOB_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE,
                             WIRE_NONE, (int32_t)LIR_HEAP_OFF(p));
    addr = lir_node(OP_ADD, FLAG_PURE, 0, addr, bytes, WIRE_NONE, 0);
    lir_node(OP_MEM_ST, 0, MEM_I32, addr, WIRE_NONE, value, 0);
    lir_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)done);
    return value;
}

/* Signed 32-bit divide/remainder with the VM's zero-divisor rule. The divisor
 * branch keeps the hardware divide away from a zero divisor (x86 traps on it). */
static uint16_t lir_divide(IPCore *core, uint16_t left, uint16_t right, int is_mod) {
    uint16_t zero = lir_const32(0);
    uint16_t is_zero = lir_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, right, zero,
                                WIRE_NONE, 0);
    uint16_t slot = lir_new_slot(core);
    lir_node(OP_FFLOP_WR, 0, 0, zero, WIRE_NONE, WIRE_NONE, slot);
    uint32_t done = cf_new_label(0);
    lir_node(OP_BRNZ, 0, 0, is_zero, WIRE_NONE, WIRE_NONE, (int32_t)done);
    uint16_t quotient = lir_node(OP_SDIV, FLAG_PURE, 0, left, right, WIRE_NONE, 0);
    uint16_t result;
    if (!is_mod) {
        result = lir_sxtw(quotient);
    } else {
        uint16_t product = lir_node(OP_MUL, FLAG_PURE, 0, quotient, right,
                                    WIRE_NONE, 0);
        uint16_t remainder = lir_node(OP_SUB, FLAG_PURE, 0, left, product,
                                      WIRE_NONE, 0);
        result = lir_sxtw(remainder);
    }
    lir_node(OP_FFLOP_WR, 0, 0, result, WIRE_NONE, WIRE_NONE, slot);
    lir_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)done);
    return lir_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, slot);
}

/* --- explicit-stack (recursive) lowering -------------------------------- */

/* A recursive function cannot become a self-instantiating Verilog module. The
 * RTL backend instead lowers the whole program into one core with an explicit
 * activation-record stack in core-local memory: `fp` is a flop slot, each
 * activation holds the function's 8 frame slots, its statically-sized value
 * stack, and a return-point id. Calls advance fp and jump to the callee's
 * entry label; RET decrements fp and dispatches on the return id. Tail calls
 * copy their arguments down and reuse the current record. Stack memory ops are
 * volatile so the optimizer preserves their ordering around branches and the
 * backend maps them to synchronous local BRAM. */
static uint16_t lir_sm_fp_read(unsigned slot) {
    return lir_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                    (int32_t)slot);
}
static void lir_sm_fp_write(unsigned slot, uint16_t value) {
    lir_node(OP_FFLOP_WR, 0, 0, value, WIRE_NONE, WIRE_NONE, (int32_t)slot);
}
static uint16_t lir_sm_ld(uint16_t fp, unsigned word) {
    uint16_t base = lir_node(OP_STACK_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE,
                             WIRE_NONE, 0);
    uint16_t off = fp;
    if (word)
        off = lir_node(OP_ADD_IMM, FLAG_PURE, 0, fp, WIRE_NONE, WIRE_NONE,
                       (int32_t)(word * 4u));
    uint8_t aux = (uint8_t)(MEM_AUX(MEM_I32, 0) | MEM_AUX_VOLATILE);
    uint16_t v = lir_node(OP_MEM_LD, FLAG_PURE, aux, base, off, WIRE_NONE, 0);
    return lir_sxtw(v);
}
static void lir_sm_st(uint16_t fp, unsigned word, uint16_t value) {
    uint16_t base = lir_node(OP_STACK_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE,
                             WIRE_NONE, 0);
    uint16_t off = fp;
    if (word)
        off = lir_node(OP_ADD_IMM, FLAG_PURE, 0, fp, WIRE_NONE, WIRE_NONE,
                       (int32_t)(word * 4u));
    uint8_t aux = (uint8_t)(MEM_AUX(MEM_I32, 0) | MEM_AUX_VOLATILE);
    lir_node(OP_MEM_ST, 0, aux, base, off, value, 0);
}

static void lir_emit_stack_program(LirProgram *p, unsigned *depth,
                                   unsigned max_depth) {
    IPCore *core = &g_cf.cores[p->main_core];
    unsigned record_words = LISP_FRAME_SLOTS + max_depth + 1u;
    unsigned record_bytes = record_words * 4u;
    unsigned ret_word = LISP_FRAME_SLOTS + max_depth;
    core->local_mem_bytes = LIR_STACK_FRAMES * record_bytes;
    core->start_node = g_cf.node_count;

    unsigned fp_slot = lir_new_slot(core);
    unsigned retval_slot = lir_new_slot(core);
    unsigned retid_slot = lir_new_slot(core);

    uint32_t *pc_label = malloc(p->count * sizeof(uint32_t));
    uint32_t *ret_id = malloc(p->count * sizeof(uint32_t));
    uint32_t *call_ret = malloc(p->count * sizeof(uint32_t));
    uint32_t *ret_store = malloc(p->count * sizeof(uint32_t));
    uint32_t *ret_slot = malloc(p->count * sizeof(uint32_t));
    if (!pc_label || !ret_id || !call_ret || !ret_store || !ret_slot)
        lisp_die(0, "cannot allocate the explicit stack lowering");
    for (unsigned i = 0; i < p->count; i++) {
        pc_label[i] = depth[i] != LIR_NOT_REACHED ? cf_new_label(0) : UINT32_MAX;
        ret_id[i] = UINT32_MAX;
        call_ret[i] = UINT32_MAX;
        ret_store[i] = ret_id[i];
        ret_slot[i] = 0;
    }
    unsigned ret_count = 0;
    for (unsigned pc = 0; pc < p->count; pc++) {
        if (depth[pc] == LIR_NOT_REACHED) continue;
        if (lir_op(p->code[pc]) != LISP_OP_CALL) continue;
        LirFunc *callee = lir_find_func(p, lir_payload(p->code[pc]));
        if (!callee) lisp_die(0, "call to an unknown function");
        if (depth[pc] < callee->arity)
            lisp_die(0, "malformed call stack in explicit-stack lowering");
        unsigned rid = ret_count++;
        ret_id[pc] = rid;
        call_ret[pc] = rid;
        ret_store[rid] = cf_new_label(0);
        ret_slot[rid] = depth[pc] - callee->arity;
    }
    uint32_t ret_dispatch = cf_new_label(0);

    /* The 32-bit SXTW pins fp's flop width even when the first frame is 0;
     * otherwise width inference sees only small constants and wraps the stack
     * at 8 bits after a few frames. */
    lir_sm_fp_write(fp_slot, lir_sxtw(lir_const32(0)));
    lir_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
             (int32_t)pc_label[p->main_start]);

    for (unsigned pc = 0; pc < p->count; pc++) {
        if (depth[pc] == LIR_NOT_REACHED) continue;
        unsigned d = depth[pc];
        /* Returning from a CALL: the dispatcher jumps here with the result in
         * the return-value slot and fp already back at the caller. */
        if (pc > 0 && call_ret[pc - 1] != UINT32_MAX) {
            unsigned rid = call_ret[pc - 1];
            lir_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                     (int32_t)ret_store[rid]);
            uint16_t rv = lir_sm_fp_read(retval_slot);
            uint16_t fp = lir_sm_fp_read(fp_slot);
            lir_sm_st(fp, LISP_FRAME_SLOTS + ret_slot[rid], rv);
        }
        lir_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                 (int32_t)pc_label[pc]);
        unsigned word = p->code[pc];
        unsigned op = lir_op(word);
        unsigned payload = lir_payload(word);
        int in_main = pc >= p->main_start;
        switch (op) {
        case LISP_OP_NUM: {
            uint16_t fp = lir_sm_fp_read(fp_slot);
            lir_sm_st(fp, LISP_FRAME_SLOTS + d, lir_const32(lir_signed_num(word)));
            break;
        }
        case LISP_OP_LOAD: {
            uint16_t fp = lir_sm_fp_read(fp_slot);
            uint16_t value;
            if (payload < LISP_FRAME_SLOTS)
                value = lir_sm_ld(fp, payload);
            else {
                if (payload - LISP_FRAME_SLOTS >= LISP_GLOBAL_SLOTS)
                    lisp_die(0, "bad global slot");
                value = lir_global_load(p, payload - LISP_FRAME_SLOTS);
            }
            lir_sm_st(fp, LISP_FRAME_SLOTS + d, value);
            break;
        }
        case LISP_OP_STORE: {
            uint16_t fp = lir_sm_fp_read(fp_slot);
            uint16_t value = lir_sm_ld(fp, LISP_FRAME_SLOTS + d - 1u);
            if (payload < LISP_FRAME_SLOTS)
                lir_sm_st(fp, payload, value);
            else {
                if (payload - LISP_FRAME_SLOTS >= LISP_GLOBAL_SLOTS)
                    lisp_die(0, "bad global slot");
                lir_global_store(p, payload - LISP_FRAME_SLOTS, value);
            }
            break;
        }
        case LISP_OP_ADD: case LISP_OP_SUB: case LISP_OP_MUL: {
            uint16_t fp = lir_sm_fp_read(fp_slot);
            uint16_t b = lir_sm_ld(fp, LISP_FRAME_SLOTS + d - 1u);
            uint16_t a = lir_sm_ld(fp, LISP_FRAME_SLOTS + d - 2u);
            uint8_t irop = op == LISP_OP_ADD ? OP_ADD : op == LISP_OP_SUB ? OP_SUB : OP_MUL;
            uint16_t r = lir_sxtw(lir_node(irop, FLAG_PURE, 0, a, b, WIRE_NONE, 0));
            lir_sm_st(fp, LISP_FRAME_SLOTS + d - 2u, r);
            break;
        }
        case LISP_OP_LT: {
            uint16_t fp = lir_sm_fp_read(fp_slot);
            uint16_t b = lir_sm_ld(fp, LISP_FRAME_SLOTS + d - 1u);
            uint16_t a = lir_sm_ld(fp, LISP_FRAME_SLOTS + d - 2u);
            uint16_t r = lir_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, a, b,
                                  WIRE_NONE, 0);
            lir_sm_st(fp, LISP_FRAME_SLOTS + d - 2u, r);
            break;
        }
        case LISP_OP_AND: case LISP_OP_OR: case LISP_OP_XOR: {
            uint16_t fp = lir_sm_fp_read(fp_slot);
            uint16_t b = lir_sm_ld(fp, LISP_FRAME_SLOTS + d - 1u);
            uint16_t a = lir_sm_ld(fp, LISP_FRAME_SLOTS + d - 2u);
            uint8_t irop = op == LISP_OP_AND ? OP_AND : op == LISP_OP_OR ? OP_OR : OP_XOR;
            uint16_t r = lir_sxtw(lir_node(irop, FLAG_PURE, 0, a, b, WIRE_NONE, 0));
            lir_sm_st(fp, LISP_FRAME_SLOTS + d - 2u, r);
            break;
        }
        case LISP_OP_SHL: case LISP_OP_SHR: {
            uint16_t fp = lir_sm_fp_read(fp_slot);
            uint16_t b = lir_sm_ld(fp, LISP_FRAME_SLOTS + d - 1u);
            uint16_t a = lir_sm_ld(fp, LISP_FRAME_SLOTS + d - 2u);
            uint16_t mask = lir_const32(31);
            uint16_t count = lir_node(OP_AND, FLAG_PURE, 0, b, mask, WIRE_NONE, 0);
            uint16_t left = a;
            if (op == LISP_OP_SHR)
                left = lir_node(OP_UXTW, FLAG_PURE | FLAG_NONNEG, 0, a, WIRE_NONE,
                                WIRE_NONE, 0);
            uint16_t r = lir_sxtw(lir_node(op == LISP_OP_SHL ? OP_SHL : OP_LSR,
                                           FLAG_PURE, 0, left, count, WIRE_NONE, 0));
            lir_sm_st(fp, LISP_FRAME_SLOTS + d - 2u, r);
            break;
        }
        case LISP_OP_DIV: case LISP_OP_MOD: {
            uint16_t fp = lir_sm_fp_read(fp_slot);
            uint16_t b = lir_sm_ld(fp, LISP_FRAME_SLOTS + d - 1u);
            uint16_t a = lir_sm_ld(fp, LISP_FRAME_SLOTS + d - 2u);
            uint16_t r = lir_divide(core, a, b, op == LISP_OP_MOD);
            lir_sm_st(fp, LISP_FRAME_SLOTS + d - 2u, r);
            break;
        }
        case LISP_OP_VNEW: {
            uint16_t fp = lir_sm_fp_read(fp_slot);
            uint16_t n = lir_sm_ld(fp, LISP_FRAME_SLOTS + d - 1u);
            uint16_t r = lir_vnew(core, p, n);
            lir_sm_st(fp, LISP_FRAME_SLOTS + d - 1u, r);
            break;
        }
        case LISP_OP_VGET: {
            uint16_t fp = lir_sm_fp_read(fp_slot);
            uint16_t index = lir_sm_ld(fp, LISP_FRAME_SLOTS + d - 1u);
            uint16_t base = lir_sm_ld(fp, LISP_FRAME_SLOTS + d - 2u);
            uint16_t r = lir_vget(core, p, base, index);
            lir_sm_st(fp, LISP_FRAME_SLOTS + d - 2u, r);
            break;
        }
        case LISP_OP_VSET: {
            uint16_t fp = lir_sm_fp_read(fp_slot);
            uint16_t value = lir_sm_ld(fp, LISP_FRAME_SLOTS + d - 1u);
            uint16_t index = lir_sm_ld(fp, LISP_FRAME_SLOTS + d - 2u);
            uint16_t base = lir_sm_ld(fp, LISP_FRAME_SLOTS + d - 3u);
            uint16_t r = lir_vset(p, base, index, value);
            lir_sm_st(fp, LISP_FRAME_SLOTS + d - 3u, r);
            break;
        }
        case LISP_OP_POP:
            break;
        case LISP_OP_JZ: {
            uint16_t fp = lir_sm_fp_read(fp_slot);
            uint16_t cond = lir_sm_ld(fp, LISP_FRAME_SLOTS + d - 1u);
            lir_node(OP_BRZ, 0, 0, cond, WIRE_NONE, WIRE_NONE,
                     (int32_t)pc_label[payload]);
            break;
        }
        case LISP_OP_JMP:
            lir_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                     (int32_t)pc_label[payload]);
            break;
        case LISP_OP_CALL: {
            LirFunc *callee = lir_find_func(p, payload);
            if (!callee) lisp_die(0, "call to an unknown function");
            uint16_t old_fp = lir_sm_fp_read(fp_slot);
            uint16_t new_fp = lir_node(OP_ADD_IMM, FLAG_PURE, 0, old_fp,
                                       WIRE_NONE, WIRE_NONE, (int32_t)record_bytes);
            for (unsigned i = 0; i < callee->arity; i++) {
                uint16_t arg = lir_sm_ld(old_fp, LISP_FRAME_SLOTS + d - callee->arity + i);
                lir_sm_st(new_fp, LISP_FRAME_SLOTS + i, arg);
            }
            lir_sm_st(new_fp, ret_word, lir_const32((int32_t)ret_id[pc]));
            lir_sm_fp_write(fp_slot, new_fp);
            lir_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                     (int32_t)pc_label[callee->entry]);
            break;
        }
        case LISP_OP_TAILCALL: {
            LirFunc *callee = lir_find_func(p, payload);
            if (!callee) lisp_die(0, "tail call to an unknown function");
            if (in_main) {
                /* Top-level tail position: do not inherit a return record. */
                uint16_t old_fp = lir_sm_fp_read(fp_slot);
                uint16_t new_fp = lir_node(OP_ADD_IMM, FLAG_PURE, 0, old_fp,
                                           WIRE_NONE, WIRE_NONE, (int32_t)record_bytes);
                for (unsigned i = 0; i < callee->arity; i++) {
                    uint16_t arg = lir_sm_ld(old_fp, LISP_FRAME_SLOTS + d - callee->arity + i);
                    lir_sm_st(new_fp, LISP_FRAME_SLOTS + i, arg);
                }
                unsigned rid = ret_count++;
                if (rid >= p->count) lisp_die(0, "too many call sites");
                ret_store[rid] = cf_new_label(0);
                ret_slot[rid] = d - callee->arity;
                call_ret[pc] = rid;
                lir_sm_st(new_fp, ret_word, lir_const32((int32_t)rid));
                lir_sm_fp_write(fp_slot, new_fp);
                lir_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                         (int32_t)pc_label[callee->entry]);
                break;
            }
            uint16_t fp = lir_sm_fp_read(fp_slot);
            for (unsigned i = 0; i < callee->arity; i++) {
                uint16_t arg = lir_sm_ld(fp, LISP_FRAME_SLOTS + d - callee->arity + i);
                lir_sm_st(fp, LISP_FRAME_SLOTS + i, arg);
            }
            lir_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                     (int32_t)pc_label[callee->entry]);
            break;
        }
        case LISP_OP_RET: case LISP_OP_HALT: {
            uint16_t fp = lir_sm_fp_read(fp_slot);
            uint16_t res = lir_sm_ld(fp, LISP_FRAME_SLOTS + d - 1u);
            if (op == LISP_OP_HALT || in_main) {
                lir_print_result(core, res);
                lir_node(OP_RET, 0, 0, res, WIRE_NONE, WIRE_NONE, 0);
                break;
            }
            lir_sm_fp_write(retval_slot, res);
            uint16_t rid = lir_sm_ld(fp, ret_word);
            lir_sm_fp_write(retid_slot, rid);
            uint16_t new_fp = lir_node(OP_SUB_IMM, FLAG_PURE, 0, fp, WIRE_NONE,
                                       WIRE_NONE, (int32_t)record_bytes);
            lir_sm_fp_write(fp_slot, new_fp);
            lir_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                     (int32_t)ret_dispatch);
            break;
        }
        default:
            lisp_die(0, "opcode not supported by the explicit-stack lowering");
        }
    }

    lir_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
             (int32_t)ret_dispatch);
    uint16_t rid = lir_sm_fp_read(retid_slot);
    for (unsigned r = 0; r < ret_count; r++) {
        if (!ret_store[r]) continue;
        uint16_t br = lir_node(OP_BR_CMP_IMM, 0, CC_EQ, rid, WIRE_NONE, WIRE_NONE,
                               (int32_t)ret_store[r]);
        g_cf.nodes[br].next = (uint16_t)r;
    }
    lir_node(OP_RET, 0, 0, lir_const32(0), WIRE_NONE, WIRE_NONE, 0);

    free(pc_label);
    free(ret_id);
    free(call_ret);
    free(ret_store);
    free(ret_slot);
    core->end_node = g_cf.node_count;
}

static uint16_t lir_call(IPCore *core, LirFunc *callee, const uint16_t *args) {
    for (unsigned i = 0; i < callee->arity; i++) {
        uint16_t arg = lir_node(OP_ARG, 0, (uint8_t)i, args[i], WIRE_NONE,
                                WIRE_NONE, 4);
        g_cf.nodes[arg].next = UINT16_MAX;
    }
    uint16_t call = lir_node(OP_CORE_CALL, 0, (uint8_t)callee->arity,
                             WIRE_NONE, WIRE_NONE, WIRE_NONE,
                             (int32_t)callee->core);
    core->has_calls = true;
    return lir_sxtw(call);
}

/* Lower one region (a function body or the top-level program) into its core. */
static void lir_emit_region(LirProgram *p, unsigned start, unsigned end,
                            unsigned start_pc, unsigned core_id,
                            const unsigned *depth, const uint16_t *labels,
                            unsigned max_depth) {
    IPCore *core = &g_cf.cores[core_id];
    uint16_t stk[LISP_VALUE_DEPTH];
    uint8_t dirty[LISP_VALUE_DEPTH];
    unsigned sp = 0;
    int in_block = 0;

    memset(stk, 0xff, sizeof(stk));
    memset(dirty, 0, sizeof(dirty));
    lir_ensure_slots(core, LISP_FRAME_SLOTS + max_depth);
    core->start_node = g_cf.node_count;

    for (unsigned pc = start; pc < end; pc++) {
        if (CF_DEBUG) cf_debug_at(pc, 1);
        if (depth[pc] == LIR_NOT_REACHED) continue;
        unsigned word = p->code[pc];
        unsigned op = lir_op(word);
        unsigned payload = lir_payload(word);
        int is_target = labels[pc] != UINT16_MAX;

        if (!in_block || is_target) {
            if (in_block && is_target) {
                /* Fallthrough into a labelled block: hand the live stack over
                 * through the slots before the label. */
                for (unsigned i = 0; i < depth[pc]; i++)
                    if (dirty[i])
                        lir_node(OP_FFLOP_WR, 0, 0, stk[i], WIRE_NONE, WIRE_NONE,
                                 LIR_STACK_BASE + i);
            }
            if (is_target)
                lir_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                         (int32_t)labels[pc]);
            sp = depth[pc];
            memset(dirty, 0, sizeof(dirty));
            if (pc != start_pc) {
                for (unsigned i = 0; i < sp; i++)
                    stk[i] = lir_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE,
                                      WIRE_NONE, WIRE_NONE, LIR_STACK_BASE + i);
            }
            in_block = 1;
        }

        switch (op) {
        case LISP_OP_NUM:
            stk[sp] = lir_const32(lir_signed_num(word));
            dirty[sp] = 1;
            sp++;
            break;
        case LISP_OP_ADD: case LISP_OP_SUB: case LISP_OP_MUL: {
            uint16_t b = stk[--sp], a = stk[--sp];
            uint8_t irop = op == LISP_OP_ADD ? OP_ADD : op == LISP_OP_SUB ? OP_SUB : OP_MUL;
            uint16_t r = lir_node(irop, FLAG_PURE, 0, a, b, WIRE_NONE, 0);
            stk[sp] = lir_sxtw(r);
            dirty[sp] = 1;
            sp++;
            break;
        }
        case LISP_OP_LT: {
            uint16_t b = stk[--sp], a = stk[--sp];
            stk[sp] = lir_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, a, b,
                               WIRE_NONE, 0);
            dirty[sp] = 1;
            sp++;
            break;
        }
        case LISP_OP_AND: case LISP_OP_OR: case LISP_OP_XOR: {
            uint16_t b = stk[--sp], a = stk[--sp];
            uint8_t irop = op == LISP_OP_AND ? OP_AND : op == LISP_OP_OR ? OP_OR : OP_XOR;
            uint16_t r = lir_node(irop, FLAG_PURE, 0, a, b, WIRE_NONE, 0);
            stk[sp] = lir_sxtw(r);
            dirty[sp] = 1;
            sp++;
            break;
        }
        case LISP_OP_SHL: case LISP_OP_SHR: {
            uint16_t b = stk[--sp], a = stk[--sp];
            uint16_t mask = lir_const32(31);
            uint16_t count = lir_node(OP_AND, FLAG_PURE, 0, b, mask, WIRE_NONE, 0);
            uint16_t left = a;
            if (op == LISP_OP_SHR)
                left = lir_node(OP_UXTW, FLAG_PURE | FLAG_NONNEG, 0, a, WIRE_NONE,
                                WIRE_NONE, 0);
            uint16_t r = lir_node(op == LISP_OP_SHL ? OP_SHL : OP_LSR, FLAG_PURE, 0,
                                  left, count, WIRE_NONE, 0);
            stk[sp] = lir_sxtw(r);
            dirty[sp] = 1;
            sp++;
            break;
        }
        case LISP_OP_VNEW: {
            uint16_t n = stk[--sp];
            stk[sp] = lir_vnew(core, p, n);
            dirty[sp] = 1;
            sp++;
            break;
        }
        case LISP_OP_VGET: {
            uint16_t index = stk[--sp], base = stk[--sp];
            stk[sp] = lir_vget(core, p, base, index);
            dirty[sp] = 1;
            sp++;
            break;
        }
        case LISP_OP_VSET: {
            uint16_t value = stk[--sp], index = stk[--sp], base = stk[--sp];
            stk[sp] = lir_vset(p, base, index, value);
            dirty[sp] = 1;
            sp++;
            break;
        }
        case LISP_OP_DIV: case LISP_OP_MOD: {
            uint16_t b = stk[--sp], a = stk[--sp];
            stk[sp] = lir_divide(core, a, b, op == LISP_OP_MOD);
            dirty[sp] = 1;
            sp++;
            break;
        }
        case LISP_OP_LOAD:
            if (payload < LISP_FRAME_SLOTS) {
                stk[sp] = lir_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE,
                                   WIRE_NONE, WIRE_NONE, payload);
            } else {
                if (payload - LISP_FRAME_SLOTS >= LISP_GLOBAL_SLOTS)
                    lisp_die(0, "bad global slot");
                stk[sp] = lir_global_load(p, payload - LISP_FRAME_SLOTS);
            }
            dirty[sp] = 1;
            sp++;
            break;
        case LISP_OP_STORE: {
            uint16_t value = stk[--sp];
            if (payload < LISP_FRAME_SLOTS) {
                lir_node(OP_FFLOP_WR, 0, 0, value, WIRE_NONE, WIRE_NONE, payload);
            } else {
                if (payload - LISP_FRAME_SLOTS >= LISP_GLOBAL_SLOTS)
                    lisp_die(0, "bad global slot");
                lir_global_store(p, payload - LISP_FRAME_SLOTS, value);
            }
            break;
        }
        case LISP_OP_POP:
            sp--;
            break;
        case LISP_OP_CALL: {
            LirFunc *callee = lir_find_func(p, payload);
            uint16_t args[LISP_FRAME_SLOTS];
            if (!callee) lisp_die(0, "call to an unknown function");
            sp -= callee->arity;
            memcpy(args, stk + sp, callee->arity * sizeof(uint16_t));
            stk[sp] = lir_call(core, callee, args);
            dirty[sp] = 1;
            sp++;
            break;
        }
        case LISP_OP_TAILCALL: {
            LirFunc *callee = lir_find_func(p, payload);
            uint16_t args[LISP_FRAME_SLOTS];
            if (!callee) lisp_die(0, "tail call to an unknown function");
            sp -= callee->arity;
            memcpy(args, stk + sp, callee->arity * sizeof(uint16_t));
            for (unsigned i = 0; i < callee->arity; i++) {
                uint16_t arg = lir_node(OP_ARG, 0, (uint8_t)i, args[i], WIRE_NONE,
                                        WIRE_NONE, 4);
                g_cf.nodes[arg].next = UINT16_MAX;
            }
            (void)lir_node(OP_CORE_TAIL, 0, (uint8_t)callee->arity, WIRE_NONE,
                           WIRE_NONE, WIRE_NONE, (int32_t)callee->core);
            core->has_calls = true;
            core->has_tail_call = 1;
            g_cf.stat_tail_calls++;
            in_block = 0;
            break;
        }
        case LISP_OP_JZ: {
            uint16_t cond = stk[--sp];
            for (unsigned i = 0; i < sp; i++)
                if (dirty[i])
                    lir_node(OP_FFLOP_WR, 0, 0, stk[i], WIRE_NONE, WIRE_NONE, LIR_STACK_BASE + i);
            lir_node(OP_BRZ, 0, 0, cond, WIRE_NONE, WIRE_NONE, (int32_t)labels[payload]);
            in_block = 0;
            break;
        }
        case LISP_OP_JMP:
            for (unsigned i = 0; i < sp; i++)
                if (dirty[i])
                    lir_node(OP_FFLOP_WR, 0, 0, stk[i], WIRE_NONE, WIRE_NONE, LIR_STACK_BASE + i);
            lir_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                     (int32_t)labels[payload]);
            in_block = 0;
            break;
        case LISP_OP_RET: {
            uint16_t result = stk[sp - 1];
            lir_node(OP_RET, 0, 0, result, WIRE_NONE, WIRE_NONE, 0);
            in_block = 0;
            break;
        }
        case LISP_OP_HALT: {
            uint16_t result = stk[sp - 1];
            if (core_id == p->main_core) lir_print_result(core, result);
            lir_node(OP_RET, 0, 0, result, WIRE_NONE, WIRE_NONE, 0);
            in_block = 0;
            break;
        }
        default:
            lisp_die(0, "opcode not supported by the direct IR lowering");
        }
    }
    core->end_node = g_cf.node_count;
}

static void lir_setup_core(LirProgram *p, unsigned core_id, const char *name,
                           unsigned arity, int is_main) {
    IPCore *core = &g_cf.cores[core_id];
    cf_reset_core(core);
    snprintf(core->name, sizeof(core->name), "%s", name);
    core->is_defined = true;
    core->is_static = !is_main;
    core->ret_type = (CType){.base = TY_I32};
    core->num_params = (uint8_t)arity;
    core->param_offset = cf_reserve_param_types((uint8_t)arity);
    for (unsigned i = 0; i < arity; i++) {
        g_cf.param_types[core->param_offset + i] = (CType){.base = TY_I32};
        (void)lir_new_slot(core);   /* parameter slots are the first arity slots */
    }
    if (is_main) g_cf.main_core_id = (int32_t)core_id;
    (void)p;
}

/* Try to lower the compiled words to IR. Returns 1 after running codegen, 0
 * when the program is outside the directly lowered subset (the caller then
 * keeps the bytecode VM path). */
int lisp_ir_compile(const unsigned *code, unsigned count, int capture,
                    const char *path) {
    int64_t start_ns = cf_now_ns();
    LirProgram prog;
    unsigned *depth = NULL;
    uint8_t *needs_label = NULL;
    uint16_t *labels = NULL;
    unsigned max_depth = 0;
    int handled = 0;

    if (capture || getenv("CF_LISP_VM")) return 0;
    if (count == 0) return 0;

    memset(&prog, 0, sizeof(prog));
    prog.code = code;
    prog.count = count;
    if (!lir_layout(&prog)) return 0;
    int stack_mode = (g_cf.cli_flags & CLI_VERILOG) && lir_recursive(&prog);

    /* Validate every region before touching the IR, so a refused lowering
     * leaves the compiler state exactly as it was. */
    depth = malloc(count * sizeof(unsigned));
    needs_label = calloc(count, sizeof(uint8_t));
    labels = malloc(count * sizeof(uint16_t));
    if (!depth || !needs_label || !labels) goto done;
    for (unsigned i = 0; i < count; i++) labels[i] = UINT16_MAX;
    for (unsigned i = 0; i < prog.func_count; i++) {
        LirFunc *f = &prog.funcs[i];
        unsigned fstart = stack_mode ? f->entry : f->entry + f->arity;
        unsigned fdepth = stack_mode ? f->arity : 0;
        if (!lir_depths(&prog, f->entry, f->end, fstart, fdepth, depth))
            goto done;
        for (unsigned pc = fstart; pc < f->end; pc++) {
            if (depth[pc] == LIR_NOT_REACHED) continue;
            if (depth[pc] > max_depth) max_depth = depth[pc];
            unsigned op = lir_op(code[pc]);
            if (op == LISP_OP_JZ || op == LISP_OP_JMP)
                needs_label[lir_payload(code[pc])] = 1;
        }
    }
    if (!lir_depths(&prog, prog.main_start, count, prog.main_start, 0, depth))
        goto done;
    for (unsigned pc = prog.main_start; pc < count; pc++) {
        if (depth[pc] == LIR_NOT_REACHED) continue;
        if (depth[pc] > max_depth) max_depth = depth[pc];
        unsigned op = lir_op(code[pc]);
        if (op == LISP_OP_JZ || op == LISP_OP_JMP)
            needs_label[lir_payload(code[pc])] = 1;
    }

    cf_reset_ir();
    g_cf.str_used = 0;
    g_cf.diagnostic_file = path;
    for (unsigned i = 0; i < count; i++)
        if (needs_label[i]) labels[i] = (uint16_t)cf_new_label(0);
    prog.globals_off = lir_globals(&prog);

    if (stack_mode) {
        prog.main_core = g_cf.core_count++;
        lir_setup_core(&prog, prog.main_core, "main", 0, 1);
        lir_emit_stack_program(&prog, depth, max_depth);
        handled = 1;
    } else {
        for (unsigned i = 0; i < prog.func_count; i++) {
            char name[32];
            snprintf(name, sizeof(name), "__cf_lisp_fn_%u", i);
            prog.funcs[i].core = g_cf.core_count++;
            lir_setup_core(&prog, prog.funcs[i].core, name, prog.funcs[i].arity, 0);
        }
        prog.main_core = g_cf.core_count++;
        lir_setup_core(&prog, prog.main_core, "main", 0, 1);

        for (unsigned i = 0; i < prog.func_count; i++) {
            LirFunc *f = &prog.funcs[i];
            lir_emit_region(&prog, f->entry, f->end, f->entry + f->arity, f->core,
                            depth, labels, max_depth);
        }
        lir_emit_region(&prog, prog.main_start, count, prog.main_start,
                        prog.main_core, depth, labels, max_depth);
        handled = 1;
    }

done:
    free(depth);
    free(needs_label);
    free(labels);
    if (!handled) return 0;
    {
        int64_t parsed = cf_now_ns();
        cf_codegen(start_ns, parsed, cf_now_ns());
    }
    return 1;
}
