#include "cfabric_ir.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>

static uint32_t     s_param_type_count, s_body_param_count;
static size_t       s_param_type_capacity, s_body_param_capacity;

void cf_ir_copy_bytes(uint16_t dst, uint16_t src, uint32_t size, uint32_t width,
                      uint32_t block_min, uint8_t dst_aux, uint8_t src_aux) {
    bool plain = !(dst_aux | src_aux);
    if (!size || (plain && dst == src)) return;
    if (g_cf.node_count >= MAX_NODES) cf_die(0, "netlist node limit exceeded");
    /* Bare-metal ARM64 starts with the MMU off, so memory is Device and
     * unaligned multi-byte accesses fault.  Use the byte-safe MEM_BLOCK path
     * for every plain copy/zero instead of unrolling wide loads/stores. */
    bool bm_arm64_unalg = (g_cf.cli_flags & CLI_BARE_METAL) && g_cf.target_arch == ARCH_ARM64;
    if (plain && (size >= block_min || bm_arm64_unalg) && (cf_bulk_mem_ok() || cf_batches_object_ir())) {
        cf_ir_append(OP_MEM_BLOCK, 0, 0, dst, src, WIRE_NONE, (int32_t)size);
        return;
    }
    uint16_t value = WIRE_NONE;
    if (src == WIRE_NONE)
        value = cf_ir_append(OP_CONST, FLAG_PURE | FLAG_NONNEG, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, cf_add_const(0));
    for (uint32_t off = 0; off < size;) {
        if (g_cf.node_count > MAX_NODES - 1u - (src != WIRE_NONE)) cf_die(0, "netlist node limit exceeded");
        uint32_t left = size - off < width ? size - off : width;
        uint8_t kind = left >= 8 ? MEM_I64 : left >= 4 ? MEM_U32 : left >= 2 ? MEM_U16 : MEM_U8;
        if (src != WIRE_NONE) {
            value = cf_ir_append(OP_MEM_LD, src_aux ? 0 : FLAG_PURE, kind | src_aux,
                                 src, WIRE_NONE, WIRE_NONE, (int32_t)off);
            cf_ir_set_node_bits(value, cf_mem_width(kind) * 8, true);
        }
        cf_ir_append(OP_MEM_ST, 0, kind | dst_aux, dst, WIRE_NONE, value, (int32_t)off);
        off += cf_mem_width(kind);
    }
}

uint16_t cf_ir_update_refcount(uint16_t address, int32_t offset, bool retain, uint32_t overflow) {
    bool guard = retain && overflow != UINT32_MAX;
    if (g_cf.node_count > MAX_NODES - 4u - guard) cf_die(0, "netlist node limit exceeded");
    uint16_t count = cf_ir_append(OP_MEM_LD, FLAG_PURE, MEM_I64, address, WIRE_NONE, WIRE_NONE, offset);
    uint16_t one = cf_ir_append(OP_CONST, FLAG_PURE | FLAG_NONNEG, 0,
                                WIRE_NONE, WIRE_NONE, WIRE_NONE, cf_add_const(1));
    count = cf_ir_append(retain ? OP_ADD : OP_SUB, FLAG_PURE, 0, count, one, WIRE_NONE, 0);
    if (guard) cf_ir_append(OP_BRZ, 0, 0, count, WIRE_NONE, WIRE_NONE, overflow);
    cf_ir_append(OP_MEM_ST, 0, MEM_I64, address, WIRE_NONE, count, offset);
    return count;
}

uint16_t cf_ir_i64_overflow(uint8_t op, uint16_t left, uint16_t right, uint16_t result) {
    if (g_cf.node_count > MAX_NODES - 5u) cf_die(0, "netlist node limit exceeded");
    if (op == OP_MUL) {
        /* The signed high half of the product must extend the low half's sign. */
        uint16_t high = cf_ir_append(OP_SMULH, FLAG_PURE, 0, left, right, WIRE_NONE, 0);
        uint16_t sign = cf_ir_append(OP_ASR_IMM, FLAG_PURE, 63, result, WIRE_NONE, WIRE_NONE, 0);
        return cf_ir_append(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE, high, sign, WIRE_NONE, 0);
    }
    uint16_t x = cf_ir_append(OP_XOR, FLAG_PURE, 0, left, op == OP_ADD ? result : right, WIRE_NONE, 0);
    uint16_t y = cf_ir_append(OP_XOR, FLAG_PURE, 0, op == OP_ADD ? right : left, result, WIRE_NONE, 0);
    uint16_t signs = cf_ir_append(OP_AND, FLAG_PURE, 0, x, y, WIRE_NONE, 0);
    uint16_t zero = cf_ir_append(OP_CONST, FLAG_PURE | FLAG_NONNEG, 0,
                                 WIRE_NONE, WIRE_NONE, WIRE_NONE, cf_add_const(0));
    return cf_ir_append(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, signs, zero, WIRE_NONE, 0);
}

uint16_t cf_ir_div_overflow(uint16_t left, uint16_t right, int64_t minimum) {
    if (g_cf.node_count > MAX_NODES - 5u) cf_die(0, "netlist node limit exceeded");
    uint16_t min = cf_ir_append(OP_CONST, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, cf_add_const(minimum));
    uint16_t neg1 = cf_ir_append(OP_CONST, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, cf_add_const(-1));
    uint16_t is_min = cf_ir_append(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, left, min, WIRE_NONE, 0);
    uint16_t is_neg1 = cf_ir_append(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, right, neg1, WIRE_NONE, 0);
    return cf_ir_append(OP_AND, FLAG_PURE | FLAG_BOOL, 0, is_min, is_neg1, WIRE_NONE, 0);
}

/* Sum count consecutive integers starting at first, modulo 2^64.
 * For n*(n-1)/2 halve the even factor before multiplying. The two
 * factors are then n >> 1 and (n-1) | 1 for either parity of n. */
uint16_t cf_ir_integer_series(uint16_t first, uint16_t count) {
    if (g_cf.node_count > MAX_NODES - 7u) cf_die(0, "netlist node limit exceeded");
    uint16_t base = cf_ir_append(OP_MUL, FLAG_PURE, 0, count, first, WIRE_NONE, 0);
    uint16_t half = cf_ir_append(OP_LSR_IMM, FLAG_PURE, 1, count, WIRE_NONE, WIRE_NONE, 0);
    uint16_t one = cf_ir_append(OP_CONST, FLAG_PURE | FLAG_NONNEG, 0,
                                WIRE_NONE, WIRE_NONE, WIRE_NONE, cf_add_const(1));
    uint16_t prev = cf_ir_append(OP_SUB, FLAG_PURE, 0, count, one, WIRE_NONE, 0);
    uint16_t odd = cf_ir_append(OP_OR, FLAG_PURE, 0, prev, one, WIRE_NONE, 0);
    uint16_t triangle = cf_ir_append(OP_MUL, FLAG_PURE, 0, half, odd, WIRE_NONE, 0);
    return cf_ir_append(OP_ADD, FLAG_PURE, 0, base, triangle, WIRE_NONE, 0);
}

uint16_t cf_ir_integer_range_delta(uint16_t first, uint16_t stop, uint16_t term) {
    if (g_cf.node_count > MAX_NODES - 2u) cf_die(0, "netlist node limit exceeded");
    uint16_t count = cf_ir_append(OP_SUB, FLAG_PURE, 0, stop, first, WIRE_NONE, 0);
    if (term == WIRE_NONE) return cf_ir_integer_series(first, count);
    return cf_ir_append(OP_MUL, FLAG_PURE, 0, count, term, WIRE_NONE, 0);
}

/* Replace double += counter over [first, stop) only when every partial
 * sum is exact. Unsigned guards also reject negative endpoints. The
 * largest series is 2^53 - 2^26, leaving 2^26 for an integral seed.
 * Keep the one-element [0,1) case scalar to preserve signed zero. */
uint16_t cf_ir_f64_series(uint16_t first, uint16_t stop, uint16_t seed, uint32_t scalar) {
    if (g_cf.node_count > MAX_NODES - 24u) cf_die(0, "netlist node limit exceeded");
    const uint8_t fp = FLAG_PURE | FLAG_FLOAT;
    uint16_t max = cf_ir_append(OP_CONST, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                                cf_add_const(1LL << 27));
    cf_ir_append(OP_BR_CMP, 0, CC_HI, stop, max, WIRE_NONE, scalar);
    cf_ir_append(OP_BR_CMP, 0, CC_HS, first, stop, WIRE_NONE, scalar);
    uint16_t small = cf_ir_append(OP_CMP_IMM, FLAG_PURE | FLAG_BOOL, CC_LT, stop, WIRE_NONE, WIRE_NONE, 2);
    cf_ir_append(OP_BRNZ, 0, 0, small, WIRE_NONE, WIRE_NONE, scalar);
    uint16_t limit = cf_ir_append(OP_CONST, fp, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                                  cf_add_const(INT64_C(0x4190000000000000))); /* 2^26 */
    uint16_t magnitude = cf_ir_append(OP_FABS, fp, 0, seed, WIRE_NONE, WIRE_NONE, 0);
    uint16_t fits = cf_ir_append(OP_FCMP, FLAG_PURE | FLAG_BOOL, CC_LE, magnitude, limit, WIRE_NONE, 0);
    cf_ir_append(OP_BRZ, 0, 0, fits, WIRE_NONE, WIRE_NONE, scalar);
    uint16_t whole = cf_ir_append(OP_FFLOOR, fp, 0, seed, WIRE_NONE, WIRE_NONE, 0);
    uint16_t exact = cf_ir_append(OP_FCMP, FLAG_PURE | FLAG_BOOL, CC_EQ, whole, seed, WIRE_NONE, 0);
    cf_ir_append(OP_BRZ, 0, 0, exact, WIRE_NONE, WIRE_NONE, scalar);
    uint16_t delta = cf_ir_integer_range_delta(first, stop, WIRE_NONE);
    uint16_t value = cf_ir_append(OP_ITOF, fp, 0, delta, WIRE_NONE, WIRE_NONE, 0);
    return cf_ir_append(OP_FADD, fp, 0, seed, value, WIRE_NONE, 0);
}

bool cf_ir_uses_arm_va_record(void) {
    return cf_abi_arch() == ARCH_ARM64 && !cf_target_darwin() && !cf_target_windows();
}

static uint32_t va_record_size(void) {
    if (g_cf.target_arch == ARCH_S390X) return 32;
    if (cf_abi_arch() == ARCH_X64 && !cf_target_windows()) return 24;
    return cf_ir_uses_arm_va_record() ? sizeof(ArmVaList) : 0;
}

static void check_va_space(uint32_t count, int line) {
    if (g_cf.node_count > MAX_NODES - count) cf_die(line, "netlist node limit exceeded");
}

static uint16_t va_int(int64_t value) {
    return cf_ir_append(OP_CONST, FLAG_PURE | (value >= 0 ? FLAG_NONNEG : 0), 0,
                        WIRE_NONE, WIRE_NONE, WIRE_NONE, cf_add_const(value));
}

static uint16_t va_base(enum VaArea area, uint32_t offset) {
    return cf_ir_append(OP_VA_BASE, FLAG_PURE, area, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)offset);
}

static uint16_t va_load(uint16_t list, uint32_t offset, uint8_t kind) {
    return cf_ir_append(OP_MEM_LD, FLAG_PURE | (kind == MEM_U32 ? FLAG_NONNEG : 0), kind,
                        list, WIRE_NONE, WIRE_NONE, (int32_t)offset);
}

static void va_store(uint16_t list, uint32_t offset, uint8_t kind, uint16_t value) {
    cf_ir_append(OP_MEM_ST, 0, kind, list, WIRE_NONE, value, (int32_t)offset);
}

static uint16_t va_add(uint16_t left, uint16_t right) {
    return cf_ir_append(OP_ADD, FLAG_PURE, 0, left, right, WIRE_NONE, 0);
}

static uint16_t va_mux(uint16_t a, uint16_t b, uint16_t condition) {
    return cf_ir_append(OP_MUX, FLAG_PURE, 0, a, b, condition, 0);
}

static uint16_t va_storage(IPCore *core, uint16_t storage, uint32_t size, int line) {
    if (storage != WIRE_NONE) return storage;
    uint32_t offset = (core->local_mem_bytes + 7u) & ~7u;
    if ((uint64_t)offset + size > INT32_MAX - 16u) cf_die(line, "local frame too large for va_list");
    core->local_mem_bytes = offset + size;
    return cf_ir_append(OP_STACK_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)offset);
}

/* Stack words an IA-32 argument occupies: cdecl pushes everything, floating
 * point included, and the emitter counts 64-bit integers and fp64 as two
 * words.  Struct arguments are copied by value. */
static unsigned x86_arg_words(CType type) {
    if (ty_is_quad(type)) return 3;
    if (ty_is_struct(type)) return (cf_type_size(type) + 3u) / 4u;
    if (ty_is_float(type)) return ty_is_f32(type) ? 1u : 2u;
    if (ty_is_wide_int(type)) return 2;
    return 1;
}

uint16_t cf_ir_va_start(IPCore *core, uint16_t storage, int line) {
    check_va_space(13, line);
    if (g_cf.target_arch == ARCH_LLVM) {
        /* LLVM supplies the initial native va_list in the entry block.
         * Each va_start gets an independent cursor or register-save record. */
        core->uses_va_start = true;
        uint16_t list = va_base(VA_VARARGS, 0);
        if (!va_record_size()) return va_load(list, 0, MEM_I64);
        return cf_ir_va_copy(core, storage, list, line);
    }
    if (g_cf.target_arch == ARCH_JVM) {
        /* The JVM ABI passes variadic cores a hidden pointer to an area in
         * which the caller stored every argument in an 8-byte slot, named
         * parameters included.  va_list is a cursor into it; the variadic
         * arguments begin after the named ones.  The area is reachable from
         * the callee through the hidden parameter (see st_lower_core). */
        core->uses_va_start = true;
        return va_base(VA_VARARGS, 8u * core->num_params);
    }
    if (g_cf.target_arch == ARCH_X86) {
        /* Every named argument is a stack word (no register bank): the first
         * variadic argument starts right after them.  va_list is a plain
         * pointer into the argument area. */
        unsigned words = 0;
        for (uint8_t i = 0; i < core->num_params; i++)
            words += x86_arg_words(g_cf.param_types[core->param_offset + i]);
        return va_base(VA_STACK, words * 4u);
    }
    if (cf_target_8086()) {
        /* cdecl-like 16-bit stack arguments (two words for a wide long, two
         * for float, four for double): va_list is a plain pointer into the
         * argument area. */
        unsigned words = 0;
        for (uint8_t i = 0; i < core->num_params; i++) {
            CType pt = g_cf.param_types[core->param_offset + i];
            words += ty_is_float(pt) ? (ty_is_f32(pt) ? 2u : 4u)
                   : ty_is_wide_int(pt) ? 2u : 1u;
        }
        return va_base(VA_STACK, words * 2u);
    }
    if (g_cf.target_arch == ARCH_LOONGARCH64 || g_cf.target_arch == ARCH_RV64) {
        /* The emitter saves unused integer argument registers immediately
         * below the incoming stack, after any named FP register arguments. */
        core->uses_va_start = true;
        return va_base(VA_STACK, 0);
    }
    if (g_cf.target_arch == ARCH_S390X) {
        /* SysV saves r2-r6 at 16 and f0/f2/f4/f6 at 128 in the caller's
         * save area. Both argument classes share a single overflow cursor. */
        core->uses_va_start = true;
        unsigned gp = 0, fp = 0, stack = 0;
        for (unsigned i = 0; i < core->num_params; i++) {
            if (ty_is_float(g_cf.param_types[core->param_offset + i])) {
                if (fp < 4) fp++; else stack++;
            } else if (gp < 5) gp++; else stack++;
        }
        uint16_t list = va_storage(core, storage, 32, line);
        va_store(list, 0, MEM_I64, va_int(gp));
        va_store(list, 8, MEM_I64, va_int(fp));
        va_store(list, 16, MEM_I64, va_base(VA_STACK, stack * 8));
        va_store(list, 24, MEM_I64, va_base(VA_GR_TOP, 0));
        return list;
    }
    if (cf_target_windows()) {
        core->uses_va_start = true;
        return va_base(VA_STACK, 8u * core->num_params);
    }
    if (g_cf.target_arch == ARCH_ARM32 || g_cf.target_arch == ARCH_MIPS32 ||
        g_cf.target_arch == ARCH_RV32 || g_cf.target_arch == ARCH_PPC32 ||
        g_cf.target_arch == ARCH_OR1K) {
        /* AAPCS32 / MIPS o32 / ILP32 psABI / PowerPC32 / OpenRISC: the callee
         * saves the argument registers
         * contiguously with the caller's stack arguments (o32 reserves the
         * 16-byte home), so the first variadic argument follows them.
         * stack arguments, so the first variadic argument is at that save
         * area plus the words the named parameters consumed.  The layout
         * mirrors the ARM32 emitter's parameter loop and argument staging. */
        core->uses_va_start = true;
        uint32_t n_reg = g_cf.target_arch == ARCH_ARM32 || g_cf.target_arch == ARCH_MIPS32 ? 4u
                       : g_cf.target_arch == ARCH_OR1K ? 6u : 8u;
        uint32_t reg = 0, stack_off = 0, fp_reg = 0;
        for (uint8_t i = 0; i < core->num_params; i++) {
            CType type = g_cf.param_types[core->param_offset + i];
            uint32_t need = ty_is_float(type) ? (ty_is_f32(type) ? 1u : 2u)
                          : ty_is_wide_int(type) ? 2u : 1u;
            if (g_cf.target_arch == ARCH_PPC32 && ty_is_float(type)) {
                /* PPC32 passes a named floating-point parameter in the FP
                 * bank (it is not coerced), so it takes no integer home. */
                if (fp_reg < 8u) { fp_reg++; continue; }
                if (need == 2u && (stack_off & 4u)) stack_off += 4u;
                stack_off += need * 4u;
                continue;
            }
            if (need == 2u && (reg & 1u)) reg++;
            if (reg + need <= n_reg) {
                reg += need;
            } else {
                reg = n_reg;
                if (need == 2u && (stack_off & 4u)) stack_off += 4u;
                stack_off += need * 4u;
            }
        }
        return va_base(VA_STACK, 4u * reg + stack_off);
    }
    unsigned gp = 0, fp = 0, on_stack = 0;
    bool x64 = g_cf.target_arch == ARCH_X64;
    unsigned gp_limit = x64 ? 6 : 8;
    for (uint8_t i = 0; i < core->num_params; i++) {
        CType type = g_cf.param_types[core->param_offset + i];
        /* Walk x86-64 named arguments in order, as in the prologue. The
         * x87 memory class consumes stack space and leaves both banks alone. */
        if (x64 && ty_is_quad(type)) {
            on_stack = ((on_stack + 15u) & ~15u) + 16;
        } else if (ty_is_float(type) || ty_is_quad(type)) {
            if (fp < 8) fp++;
            else if (x64) on_stack += 8;
        } else {
            if (gp < gp_limit) gp++;
            else if (x64) on_stack += 8;
        }
    }
    /* ARM64 derives the stack cursor from the incoming parameter layout. */
    uint16_t stack = va_base(VA_STACK, on_stack);
    uint32_t size = va_record_size();
    if (!size) return stack;
    core->uses_va_start = true;
    uint16_t list = va_storage(core, storage, size, line);
    if (x64) {
        va_store(list, 0, MEM_U32, va_int((int)gp * 8));
        va_store(list, 4, MEM_U32, va_int(48 + (int)fp * 16));
        va_store(list, 8, MEM_I64, stack);
        va_store(list, 16, MEM_I64, va_base(VA_GR_TOP, 0));
    } else {
        va_store(list, offsetof(ArmVaList, stack), MEM_I64, stack);
        va_store(list, offsetof(ArmVaList, gr_top), MEM_I64, va_base(VA_GR_TOP, 0));
        va_store(list, offsetof(ArmVaList, vr_top), MEM_I64, va_base(VA_VR_TOP, 0));
        va_store(list, offsetof(ArmVaList, gr_offs), MEM_I32, va_int(((int)gp - 8) * 8));
        va_store(list, offsetof(ArmVaList, vr_offs), MEM_I32, va_int(((int)fp - 8) * 16));
    }
    return list;
}

uint16_t cf_ir_va_copy(IPCore *core, uint16_t storage, uint16_t source, int line) {
    uint32_t size = va_record_size();
    if (!size) return source;
    check_va_space(1 + size / 4, line);
    uint16_t list = va_storage(core, storage, size, line);
    for (uint32_t off = 0; off < size; off += 8)
        va_store(list, off, MEM_I64, va_load(source, off, MEM_I64));
    return list;
}

uint16_t cf_ir_va_arg(uint16_t list, CType type, uint16_t *next_list, int line) {
    check_va_space(22, line);
    *next_list = WIRE_NONE;
    if (g_cf.target_arch == ARCH_S390X) {
        bool fp = ty_is_float(type);
        uint16_t count = va_load(list, fp ? 8 : 0, MEM_I64);
        uint16_t in_reg = cf_ir_append(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT,
                                       count, va_int(fp ? 4 : 5), WIRE_NONE, 0);
        uint16_t offset = cf_ir_append(OP_SHL, FLAG_PURE, 0, count, va_int(3), WIRE_NONE, 0);
        uint16_t reg = va_add(va_load(list, 24, MEM_I64), va_add(offset, va_int(fp ? 128 : 16)));
        uint16_t stack = va_load(list, 16, MEM_I64);
        va_store(list, fp ? 8 : 0, MEM_I64, va_add(count, in_reg));
        va_store(list, 16, MEM_I64, va_mux(stack, va_add(stack, va_int(8)), in_reg));
        uint16_t addr = va_mux(reg, stack, in_reg);
        return cf_type_size(type) <= 4u ? va_add(addr, va_int(4)) : addr;
    }
    if (g_cf.target_arch == ARCH_ARM32 || g_cf.target_arch == ARCH_MIPS32 ||
        g_cf.target_arch == ARCH_RV32 || g_cf.target_arch == ARCH_PPC32 ||
        g_cf.target_arch == ARCH_OR1K) {
        /* The cursor is a plain pointer into the saved argument area; a
         * double or 64-bit integer is 8-byte aligned, as the caller staged
         * it. */
        if (ty_is_float(type) || ty_is_wide_int(type)) {
            uint16_t aligned = cf_ir_append(OP_AND, FLAG_PURE, 0, va_add(list, va_int(7)),
                                            va_int(-8), WIRE_NONE, 0);
            *next_list = va_add(aligned, va_int(8));
            return aligned;
        }
        *next_list = va_add(list, va_int(4));
        return list;
    }
    if (!va_record_size()) {
        if (cf_target_8086()) {
            uint32_t size = ty_is_float(type) ? (ty_is_f32(type) ? 4u : 8u)
                          : ty_is_wide_int(type) ? cf_wide_bytes() : 2u;
            *next_list = va_add(list, va_int(size));
            return list;
        }
        *next_list = va_add(list, va_int(g_cf.target_arch == ARCH_X86 ? x86_arg_words(type) * 4u : 8u));
        return list;
    }
    bool arm = cf_ir_uses_arm_va_record();
    /* AAPCS64 passes binary128 in the vector registers, and 16-aligned on
     * the stack. */
    bool quad = arm && ty_is_quad(type);
    bool fp = ty_is_float(type) || quad;
    uint32_t stack_at = arm ? offsetof(ArmVaList, stack) : 8;
    if (g_cf.target_arch == ARCH_X64 && ty_is_quad(type)) {
        /* SysV x87 arguments always occupy an aligned overflow slot. */
        uint16_t stack = va_load(list, stack_at, MEM_I64);
        uint16_t unaligned = va_add(stack, va_int(15));
        uint16_t aligned = cf_ir_append(OP_AND, FLAG_PURE, 0, unaligned, va_int(-16), WIRE_NONE, 0);
        va_store(list, stack_at, MEM_I64, va_add(aligned, va_int(16)));
        return aligned;
    }
    uint32_t offset_at = arm ? (fp ? offsetof(ArmVaList, vr_offs) : offsetof(ArmVaList, gr_offs)) : fp ? 4 : 0;
    uint32_t reg_at = arm ? (fp ? offsetof(ArmVaList, vr_top) : offsetof(ArmVaList, gr_top)) : 16;
    uint8_t offset_type = arm ? MEM_I32 : MEM_U32;
    uint16_t offset = va_load(list, offset_at, offset_type);
    uint16_t next = va_add(offset, va_int(fp ? 16 : 8));
    uint16_t bound = va_int(arm ? 0 : fp ? 160 : 40);
    uint16_t from_reg = cf_ir_append(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LE,
                                    arm ? next : offset, bound, WIRE_NONE, 0);
    uint16_t cursor = va_load(list, stack_at, MEM_I64);
    uint16_t stack = cursor;
    if (quad)
        stack = cf_ir_append(OP_AND, FLAG_PURE, 0, va_add(cursor, va_int(15)), va_int(-16), WIRE_NONE, 0);
    uint32_t stride = quad ? 16 : arm ? 8 : ((cf_type_size(type) + 7u) & ~7u);
    uint16_t advanced = va_add(stack, va_int(stride));
    va_store(list, offset_at, offset_type, va_mux(next, offset, from_reg));
    va_store(list, stack_at, MEM_I64, va_mux(cursor, advanced, from_reg));
    uint16_t reg = va_add(va_load(list, reg_at, MEM_I64), offset);
    return va_mux(reg, stack, from_reg);
}

typedef struct {
    uint32_t length, next;
} ArrayDimension;

static ArrayDimension *s_array_shape;
static uint32_t s_array_shapes;
static size_t s_array_capacity;

static uint32_t s_local_object_count;
static size_t   s_local_object_capacity;

void cf_reset_ir(void) {
    g_cf.meta_used = 0;
    g_cf.console_only = false;
    g_cf.console_code_len = 0;
    g_cf.node_count = 0;
    g_cf.const_count = 0;
    g_cf.label_count = 0;
    g_cf.switch_tbl_count = 0;
    g_cf.switch_lbl_count = 0;
    g_cf.struct_count = 0;
    g_cf.global_count = 0;
    g_cf.global_init_count = 0;
    g_cf.data_used = 0;
    g_cf.static_bss_size = 0;
    g_cf.extern_count = 0;
    g_cf.required_libraries = 0;
    g_cf.core_count = 0;
    g_cf.init_core_id = -1;
    g_cf.main_core_id = -1;
    g_cf.fn_sig_count = 0;
    g_cf.stat_mux_gates = 0;
    g_cf.stat_tail_calls = 0;
    g_cf.object_ir_batched = false;
    g_cf.function_gc_prepared = false;
    g_cf.partial_object_ir = false;
    cf_unit_transition(CF_UNIT_RESET);
    g_cf.asmsec_chunk_count = 0;
    g_cf.asmsec_reloc_count = 0;
    g_cf.asmsec_emitted_count = 0;
    g_cf.fs_alias_count = 0;
    g_cf.asm_label_sym_count = 0;
    g_cf.param_const_count = 0;
    g_cf.inl_result_const_count = 0;
    s_param_type_count = 0;
    s_local_object_count = 0;
    s_body_param_count = 0;
    s_array_shapes = 0;
}

void cf_reset_core(IPCore *core) {
    *core = (IPCore){
        .slots = core->slots,
        .slot_capacity = core->slot_capacity,
        .state = CF_CORE_DECLARED
    };
}

/* Label a core for --size-report. The file must outlive code generation.
 * Labels are never freed: cores are copied by value, and this is a one-shot
 * diagnostic. */
void cf_core_origin(IPCore *core, const char *file, uint32_t line, const char *fmt, ...) {
    if (!g_cf.size_report) return;
    char text[CF_IDENT_SIZE];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(text, sizeof(text), fmt, ap);
    va_end(ap);
    size_t len = strlen(text) + 1;
    core->origin = malloc(len);
    if (core->origin) memcpy(core->origin, text, len);
    core->origin_file = file;
    core->origin_line = line;
}

void cf_hls_pragma_add(uint32_t line, uint8_t kind, uint16_t value) {
    if (kind == CF_HLS_PRAGMA_NONE) return;
    if (g_cf.hls_pragma_count < 256) {
        g_cf.hls_pragmas[g_cf.hls_pragma_count++] = (CfHlsPragmaEntry){
            .line = line, .kind = kind, .value = value, .used = 0
        };
    }
}

bool cf_hls_pragma_take(uint32_t max_line, uint8_t kind, uint16_t *out_value) {
    if (kind == CF_HLS_PRAGMA_NONE) {
        g_cf.hls_pragma_count = 0;
        return false;
    }
    for (uint32_t i = 0; i < g_cf.hls_pragma_count; i++) {
        CfHlsPragmaEntry *e = &g_cf.hls_pragmas[i];
        if (!e->used && e->kind == kind && e->line <= max_line && (max_line - e->line) <= 4u) {
            e->used = 1;
            if (out_value) *out_value = e->value;
            return true;
        }
    }
    return false;
}

const GlobalInit *cf_global_initializers(uint32_t *count) {
    *count = g_cf.global_init_count;
    return g_cf.global_inits;
}

void cf_record_global_initializer(GlobalInit init) {
    static size_t allocated;
    if (!g_cf.global_inits) allocated = 0;
    if (g_cf.global_init_count == allocated) {
        size_t capacity = allocated ? 2 * allocated : 1024;
        if (capacity > UINT32_MAX || capacity > SIZE_MAX / sizeof(*g_cf.global_inits))
            cf_die(0, "global initializer table overflow");
        GlobalInit *inits = realloc(g_cf.global_inits, capacity * sizeof(*inits));
        if (!inits) cf_die(0, "cannot grow global initializer table");
        g_cf.global_inits = inits;
        allocated = capacity;
    }
    g_cf.global_inits[g_cf.global_init_count++] = init;
}

uint32_t cf_add_const(int64_t value) {
    static size_t capacity;
    if (!g_cf.consts) capacity = 0;
    if (g_cf.const_count == capacity) {
        size_t next = capacity ? capacity * 2 : 1024;
        if (next > INT32_MAX || next > SIZE_MAX / sizeof(*g_cf.consts))
            cf_die(0, "constant pool overflow");
        int64_t *consts = realloc(g_cf.consts, next * sizeof(*consts));
        if (!consts) cf_die(0, "cannot grow constant pool");
        g_cf.consts = consts;
        capacity = next;
    }
    uint32_t id = g_cf.const_count++;
    g_cf.consts[id] = value;
    return id;
}

uint32_t cf_reserve_literal(size_t length) {
    static size_t capacity;
    if (!g_cf.str_pool) capacity = 0;
    uint32_t offset = g_cf.str_used;
    if (length > INT32_MAX - offset) cf_die(0, "literal pool overflow");
    size_t required = offset + length;
    if (required > capacity) {
        size_t next = capacity ? capacity * 2 : 4096;
        if (next < required || next > INT32_MAX) next = required;
        char *pool = realloc(g_cf.str_pool, next);
        if (!pool) cf_die(0, "cannot grow literal pool");
        g_cf.str_pool = pool;
        capacity = next;
    }
    g_cf.str_used = (uint32_t)required;
    return offset;
}

uint32_t cf_store_literal(const void *data, size_t length) {
    uint32_t offset = cf_reserve_literal(length);
    memcpy(g_cf.str_pool + offset, data, length);
    return offset;
}

static void *grow_param_pool(void *entries, size_t *capacity, size_t needed, size_t entry_size) {
    size_t next = *capacity ? *capacity * 2 : 256;
    if (next < needed) next = needed;
    if (next > SIZE_MAX / entry_size) cf_die(0, "function parameter table overflow");
    void *grown = realloc(entries, next * entry_size);
    if (!grown) cf_die(0, "cannot grow function parameter table");
    *capacity = next;
    return grown;
}

/* Local objects of the core being synthesized, appended to one translation
 * unit pool.  Recording is in core creation order; a frontend that appends to
 * an older core after starting another marks its extent list unusable so SROA
 * falls back to the whole-frame rule. */
void cf_record_local_object(IPCore *core, uint32_t off, uint32_t size) {
    if (!core || core->local_objs_lost) return;
    if (core->local_obj_count == 0) core->local_obj_offset = s_local_object_count;
    else if (core->local_obj_offset + core->local_obj_count != s_local_object_count) {
        core->local_objs_lost = 1;
        return;
    }
    if (s_local_object_count >= s_local_object_capacity) {
        g_cf.local_objects = grow_param_pool(g_cf.local_objects, &s_local_object_capacity,
                                             s_local_object_count + 1,
                                             sizeof(*g_cf.local_objects));
    }
    g_cf.local_objects[s_local_object_count].off = off;
    g_cf.local_objects[s_local_object_count].size = size;
    s_local_object_count++;
    g_cf.local_object_count = s_local_object_count;
    core->local_obj_count++;
}

/* Snapshot/restore for scope-exit stack-slot reuse: truncating
 * local_mem_bytes without truncating the recorded extents leaves
 * overlapping [off, off+size) ranges that break SROA's disjointness
 * assumption (miscompiles/crashes).  Valid only at the pool tail, which
 * holds throughout single-core synth (blocks and synth-inlining nest). */
uint32_t cf_local_object_snapshot(void) { return s_local_object_count; }

void cf_local_object_restore(IPCore *core, uint32_t snap) {
    if (!core || snap > s_local_object_count) return;
    if (core->local_obj_count && core->local_obj_offset + core->local_obj_count != s_local_object_count)
        return; /* extent not at pool tail: leave it (whole-frame fallback) */
    s_local_object_count = snap;
    g_cf.local_object_count = snap;
    core->local_obj_count = core->local_obj_offset <= snap ? snap - core->local_obj_offset : 0;
}

uint32_t cf_reserve_param_types(uint8_t count) {
    uint32_t offset = s_param_type_count;
    if (count > UINT32_MAX - offset) cf_die(0, "function parameter table overflow");
    uint32_t needed = offset + count;
    if (needed > s_param_type_capacity) {
        g_cf.param_types = grow_param_pool(g_cf.param_types, &s_param_type_capacity,
                                         needed, sizeof(*g_cf.param_types));
    }
    s_param_type_count = needed;
    return offset;
}

uint16_t cf_append_fn_sig(FnSig sig, int line) {
    static uint32_t capacity;
    if (!g_cf.fn_sigs) capacity = 0;
    if (g_cf.fn_sig_count == capacity) {
        if (capacity == UINT16_MAX) cf_die(line, "too many function pointer signatures");
        uint32_t next = capacity ? capacity * 2 : 64;
        if (next > UINT16_MAX) next = UINT16_MAX;
        FnSig *signatures = realloc(g_cf.fn_sigs, next * sizeof(*signatures));
        if (!signatures) cf_die(line, "cannot grow function signature table");
        g_cf.fn_sigs = signatures;
        capacity = next;
    }
    g_cf.fn_sigs[g_cf.fn_sig_count++] = sig;
    return (uint16_t)g_cf.fn_sig_count;
}

uint32_t cf_save_body_params(const CfStr *names, uint8_t count) {
    uint32_t offset = s_body_param_count;
    /* At most MAX_CORES functions with MAX_CALL_ARGS parameters per unit. */
    uint32_t needed = offset + count;
    if (needed > s_body_param_capacity) {
        g_cf.body_params = grow_param_pool(g_cf.body_params, &s_body_param_capacity,
                                         needed, sizeof(*g_cf.body_params));
    }
    for (uint8_t i = 0; i < count; i++) {
        g_cf.body_params[offset + i] = (FunctionParam){.name = names[i]};
    }
    s_body_param_count = needed;
    return offset;
}

uint32_t cf_array_dimension(uint32_t length, uint32_t next, int line) {
    for (uint32_t i = 0; i < s_array_shapes; i++) {
        if (s_array_shape[i].length == length && s_array_shape[i].next == next) return i + 1;
    }
    if (s_array_shapes == s_array_capacity) {
        size_t capacity = s_array_capacity ? 2 * s_array_capacity : 32;
        if (capacity > UINT32_MAX || capacity > SIZE_MAX / sizeof(*s_array_shape))
            cf_die(line, "array shape table overflow");
        ArrayDimension *shape = realloc(s_array_shape, capacity * sizeof(*shape));
        if (!shape) cf_die(line, "cannot grow array shape table");
        s_array_shape = shape;
        s_array_capacity = capacity;
    }
    s_array_shape[s_array_shapes++] = (ArrayDimension){length, next};
    return s_array_shapes;
}

CType cf_array_element(CType t) {
    if (t.inner_shape) {
        ArrayDimension dim = s_array_shape[t.inner_shape - 1];
        t.array_len = dim.length;
        t.inner_shape = dim.next;
    } else {
        t.is_array = 0;
        t.array_len = 0;
    }
    return t;
}

#ifdef CF_EMBED
/* Returns the IR pools; those in g_cf go with the compiler state. */
void cf_embed_builder_release(void) {
    free(s_array_shape);
    s_array_shape = NULL;
    s_array_shapes = 0;
    s_array_capacity = 0;
    s_param_type_count = s_body_param_count = 0;
    s_param_type_capacity = s_body_param_capacity = 0;
    s_local_object_count = 0;
    s_local_object_capacity = 0;
}
#endif
