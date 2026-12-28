/* Textual LLVM IR from the shared CFabric netlist. Wires become SSA values,
 * while mutable flip-flops become entry-block allocas for LLVM to promote.
 * Integer and address wires use the fabric's 64-bit word representation.
 * Convert to native widths and opaque pointers at memory and ABI boundaries. */
#define _POSIX_C_SOURCE 200809L
#include "cfabric_ir.h"

#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

typedef enum { VOID, I1, I8, I16, I32, I64, F32, F64, PTR } Type;
static const char *const types[] = {
    "void", "i1", "i8", "i16", "i32", "i64", "float", "double", "ptr"
};

typedef struct {
    Type type;
    char text[64];
} Value;

typedef struct {
    const IPCore *owner;
    bool taken;
} Label;

typedef struct {
    FILE *out;
    IPCore *core;
    Value *wires;
    Label *labels;
    unsigned next;
    bool open;
    const Node *args[MAX_CALL_ARGS];
    unsigned nargs;
    bool *imports;
    uint8_t used[OP_COUNT];
} Module;

static Type abi_type(CType t) {
    if (ty_is_ptr_or_arr(t) || ty_is_struct(t)) return PTR;
    switch (t.base) {
    case TY_VOID: return VOID;
    case TY_BOOL: return I1;
    case TY_I8: case TY_U8: return I8;
    case TY_I16: case TY_U16: return I16;
    case TY_I32: case TY_U32: return I32;
    case TY_I64: case TY_U64: return I64;
    case TY_F32: return F32;
    case TY_F64: return F64;
    default: cf_die(0, "llvm: unsupported aggregate or extended-precision function signature");
    }
}

static Type wire_type(const Node *n) {
    return n->flags & FLAG_FLOAT ? (n->flags & FLAG_F32 ? F32 : F64) : I64;
}

static Type mem_type(unsigned kind) {
    static const Type mem[] = {I8, I8, I16, I16, I32, I32, I64, F32, F64};
    if (kind > MEM_F64) cf_die(0, "llvm: invalid memory kind");
    return mem[kind];
}

static Value number(int64_t v) {
    Value r = {.type = I64};
    snprintf(r.text, sizeof(r.text), "%lld", (long long)v);
    return r;
}

static Value temp(Module *m, Type type) {
    Value r = {.type = type};
    snprintf(r.text, sizeof(r.text), "%%v%u", m->next++);
    return r;
}

static Value emit(Module *m, Type type, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
static Value emit(Module *m, Type type, const char *fmt, ...) {
    Value r = temp(m, type);
    fprintf(m->out, "  %s = ", r.text);
    va_list ap;
    va_start(ap, fmt);
    vfprintf(m->out, fmt, ap);
    va_end(ap);
    fputc('\n', m->out);
    return r;
}

static Value get(Module *m, uint16_t wire) {
    if (wire == WIRE_NONE || wire >= g_cf.node_count || !m->wires[wire].type)
        cf_die(0, "llvm: missing value for wire %u in '%s'", wire, m->core->name);
    return m->wires[wire];
}

static Value convert(Module *m, Value v, Type to, bool unsig) {
    if (v.type == to) return v;
    const char *op;
    if (v.type == PTR && to == I64) op = "ptrtoint";
    else if (v.type == I64 && to == PTR) op = "inttoptr";
    else if (v.type >= I1 && v.type <= I64 && to >= I1 && to <= I64)
        op = v.type > to ? "trunc" : unsig || v.type == I1 ? "zext" : "sext";
    else if (v.type == F32 && to == F64) op = "fpext";
    else if (v.type == F64 && to == F32) op = "fptrunc";
    else if (v.type == I64 && (to == F32 || to == F64)) op = unsig ? "uitofp" : "sitofp";
    else if ((v.type == F32 || v.type == F64) && to == I64) op = unsig ? "fptoui" : "fptosi";
    else cf_die(0, "llvm: cannot convert %s to %s in '%s'", types[v.type], types[to], m->core->name);
    return emit(m, to, "%s %s %s to %s", op, types[v.type], v.text, types[to]);
}

static Value widen(Module *m, Value v, bool unsig) {
    return v.type == F32 || v.type == F64 || v.type == VOID ? v : convert(m, v, I64, unsig);
}

static Value binary(Module *m, const char *op, Value a, Value b) {
    if (a.type != b.type) cf_die(0, "llvm: incompatible operands for '%s' in '%s'", op, m->core->name);
    return emit(m, a.type, "%s %s %s, %s", op, types[a.type], a.text, b.text);
}

static Value compare(Module *m, unsigned cc, Value a, Value b) {
    static const char *const icmp[] = {"eq","ne","slt","sle","sgt","sge","ult","ule","ugt","uge"};
    static const char *const fcmp[] = {"oeq","une","olt","ole","ogt","oge","olt","ole","ogt","oge"};
    bool fp = a.type == F32 || a.type == F64;
    if (cc > CC_HS || a.type != b.type) cf_die(0, "llvm: invalid comparison in '%s'", m->core->name);
    return emit(m, I1, "%scmp %s %s %s, %s", fp ? "f" : "i", fp ? fcmp[cc] : icmp[cc],
                types[a.type], a.text, b.text);
}

static Value test(Module *m, Value a, bool zero) {
    if (a.type == F32 || a.type == F64)
        return emit(m, I1, "fcmp %s %s %s, 0.0", zero ? "oeq" : "une", types[a.type], a.text);
    return compare(m, zero ? CC_EQ : CC_NE, a, number(0));
}

/* Emit ordinary identifiers unquoted. Frontends can also supply qualified
 * names, which LLVM accepts with quoted, hex-escaped bytes. */
static void symbol(FILE *out, const char *name) {
    if (!*name) cf_die(0, "llvm: unnamed symbol");
    fputc('@', out);
    if (!(*name >= '0' && *name <= '9') &&
        !name[strspn(name, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-.$_")]) {
        fputs(name, out);
        return;
    }
    fputc('"', out);
    for (const unsigned char *p = (const unsigned char *)name; *p; p++)
        fprintf(out, "\\%02X", *p);
    fputc('"', out);
}

static void core_symbol(FILE *out, const IPCore *c) {
    /* Assembly labels are literal object names, even on Mach-O. */
    if (c->is_asm) fprintf(out, "@\"\\01%s\"", c->name);
    else symbol(out, c->name);
}

static Value symbol_addr(Module *m, const char *name) {
    Value v = temp(m, I64);
    fprintf(m->out, "  %s = ptrtoint ptr ", v.text);
    symbol(m->out, name);
    fputs(" to i64\n", m->out);
    return v;
}

/* The C frontend gives each record parameter a private copy. Record results
 * use a hidden pointer into the caller's frame, including on indirect calls. */
static void params(FILE *out, FnSig sig, bool names) {
    bool record = ty_is_struct(sig.ret_type);
    fputc('(', out);
    if (record) fputs(names ? "ptr %result" : "ptr", out);
    for (unsigned i = 0; i < sig.num_params; i++) {
        if (i || record) fputs(", ", out);
        fputs(types[abi_type(g_cf.param_types[sig.param_offset + i])], out);
        if (names) fprintf(out, " %%arg%u", i);
    }
    if (sig.is_variadic) fputs(sig.num_params || record ? ", ..." : "...", out);
    fputc(')', out);
}

static void asm_insn(FILE *out, const Node *n) {
    if (n->op != OP_ASM_FIXED || !n->aux || n->aux > 4)
        cf_die(0, "llvm: expected a fixed assembly instruction");
    if (HOST_ARCH == ARCH_ARM64 && n->aux == 4) {
        fprintf(out, ".inst 0x%08x", (uint32_t)n->imm);
        return;
    }
    fputs(".byte ", out);
    for (unsigned i = 0; i < n->aux; i++)
        fprintf(out, "%s0x%02x", i ? ", " : "", ((uint32_t)n->imm >> (8 * i)) & 255);
}

/* Preserve CFabric's resolved local branch offsets and register assignments.
 * Module assembly keeps LLVM from inserting a prologue or changing the ABI
 * of a private helper whose arguments are read directly from registers. */
static void asm_function(FILE *out, const IPCore *c) {
    if (!*c->name || c->name[strspn(c->name, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_.$")])
        cf_die(0, "llvm: invalid assembly label '%s'", c->name);
    fputs("\nmodule asm \".text\\0A.p2align 2\\0A", out);
    if (!c->is_static) fprintf(out, ".globl %s\\0A", c->name);
    fprintf(out, "%s:", c->name);
    for (unsigned i = c->start_node; i < c->end_node; i++) {
        const Node *n = &g_cf.nodes[i];
        if (n->flags & FLAG_DEAD) continue;
        fputs("\\0A", out);
        asm_insn(out, n);
    }
    fprintf(out, "\"\ndeclare %s ", types[abi_type(c->ret_type)]);
    core_symbol(out, c);
    params(out, (FnSig){c->ret_type, c->param_offset, c->num_params, c->is_variadic, c->no_prototype}, false);
    fputc('\n', out);
}

static bool defined(const IPCore *c) {
    return cf_core_has_body(c) && c->state != CF_CORE_PRUNED;
}

static void declarations(Module *m) {
    FILE *out = m->out;
    for (uint32_t i = 0; i < g_cf.extern_count; i++) {
        if (!m->imports[i]) continue;
        const ExternFn *e = &g_cf.externs[i];
        bool local = false;
        for (uint32_t j = 0; j < g_cf.core_count; j++)
            if (defined(&g_cf.cores[j]) && !strcmp(g_cf.cores[j].name, e->name)) local = true;
        for (uint32_t j = 0; j < g_cf.global_count; j++)
            if (!strcmp(g_cf.globals[j].name, e->name)) local = true;
        if (local) continue;
        if (e->is_var) {
            symbol(out, e->name);
            fprintf(out, " = external %sglobal i8\n", e->thread_local ? "thread_local " : "");
        } else {
            bool record = ty_is_struct(e->ret_type);
            for (unsigned j = 0; j < e->num_params; j++)
                record |= ty_is_struct(g_cf.param_types[e->param_offset + j]) &&
                          g_cf.param_types[e->param_offset + j].base != TY_ARM_VA_LIST;
            if (record) cf_die(0, "llvm: external record ABI is unsupported for '%s'", e->name);
            fprintf(out, "declare %s%s ", e->weak ? "extern_weak " : "", types[abi_type(e->ret_type)]);
            symbol(out, e->name);
            params(out, (FnSig){e->ret_type, e->param_offset, e->num_params, e->is_variadic, e->no_prototype}, false);
            fputc('\n', out);
        }
    }
    if (m->used[OP_ABS]) fputs("declare i64 @llvm.abs.i64(i64, i1)\n", out);
    if (m->used[OP_POPCNT]) fputs("declare i64 @llvm.ctpop.i64(i64)\n", out);
    if (m->used[OP_CTZ]) fputs("declare i64 @llvm.cttz.i64(i64, i1)\n", out);
    if (m->used[OP_CLZ]) fputs("declare i64 @llvm.ctlz.i64(i64, i1)\n", out);
    if (m->used[OP_BREAKPOINT]) fputs("declare void @llvm.trap()\n", out);
    if (m->used[OP_VA_BASE])
        fputs("declare void @llvm.va_start(ptr)\ndeclare void @llvm.va_end(ptr)\n", out);
    if (m->used[OP_MEM_BLOCK]) {
        fputs("declare void @llvm.memcpy.p0.p0.i64(ptr, ptr, i64, i1)\n"
              "declare void @llvm.memset.p0.i64(ptr, i8, i64, i1)\n", out);
    }
    static const char *const fp[] = {"fabs", "sqrt", "floor", "minimum", "maximum"};
    for (unsigned i = OP_FABS; i <= OP_FMAX; i++) {
        const char *name = fp[i - OP_FABS];
        bool two = i == OP_FMIN || i == OP_FMAX;
        if (m->used[i] & (1u << F32))
            fprintf(out, "declare float @llvm.%s.f32(float%s)\n", name, two ? ", float" : "");
        if (m->used[i] & (1u << F64))
            fprintf(out, "declare double @llvm.%s.f64(double%s)\n", name, two ? ", double" : "");
    }
}

static void globals(Module *m) {
    FILE *out = m->out;
    if (g_cf.str_used) {
        fprintf(out, "@.cf.str = private constant [%u x i8] c\"", g_cf.str_used);
        for (uint32_t i = 0; i < g_cf.str_used; i++) {
            unsigned char ch = g_cf.str_pool[i];
            if (ch >= 32 && ch < 127 && ch != '"' && ch != '\\') fputc(ch, out);
            else fprintf(out, "\\%02X", ch);
        }
        fputs("\", align 8\n", out);
    }
    for (uint32_t i = 0; i < g_cf.global_count; i++) {
        const GlobalVar *g = &g_cf.globals[i];
        if (g->replacement) continue;
        symbol(out, g->name);
        fprintf(out, " = %s%sglobal [%u x i8] zeroinitializer, align %u\n",
                g->is_static ? "internal " : g->weak ? "weak " : "",
                g->thread_local ? "thread_local " : "", g->byte_size, g->alignment ? g->alignment : 16);
    }
    if (g_cf.init_core_id >= 0) {
        fputs("@llvm.global_ctors = appending global [1 x { i32, ptr, ptr }] "
              "[{ i32, ptr, ptr } { i32 65535, ptr ", out);
        symbol(out, g_cf.cores[g_cf.init_core_id].name);
        fputs(", ptr null }]\n", out);
    }
}

static Value address(Module *m, const Node *n) {
    int32_t offset = n->imm;
    Value base;
    if (n->op == OP_STACK_ADDR) {
        base = emit(m, I64, "ptrtoint ptr %%frame to i64");
    } else if (n->op == OP_STR_ADDR) {
        base = symbol_addr(m, ".cf.str");
    } else {
        const GlobalVar *g = NULL;
        for (uint32_t i = 0; i < g_cf.global_count; i++) {
            const GlobalVar *v = &g_cf.globals[i];
            if (!v->replacement && (uint32_t)offset - v->data_off < v->byte_size) {
                g = v;
                break;
            }
        }
        if (!g) cf_die(0, "llvm: unknown global offset %d in '%s'", offset, m->core->name);
        base = symbol_addr(m, g->name);
        offset -= g->data_off;
    }
    return offset ? binary(m, "add", base, number(offset)) : base;
}

static Value memory(Module *m, const Node *n) {
    Value addr = get(m, n->in0);
    if (n->in1 != WIRE_NONE) {
        Value index = get(m, n->in1);
        unsigned scale = MEM_AUX_SCALE(n->aux);
        if (scale) index = binary(m, "shl", index, number(scale));
        addr = binary(m, "add", addr, index);
    }
    if (n->imm) addr = binary(m, "add", addr, number(n->imm));
    addr = convert(m, addr, PTR, false);
    unsigned kind = MEM_AUX_KIND(n->aux);
    Type t = mem_type(kind);
    const char *vol = n->aux & MEM_AUX_VOLATILE ? "volatile " : "";
    if (n->op == OP_MEM_LD) {
        Value v = emit(m, t, "load %s%s, ptr %s, align 1", vol, types[t], addr.text);
        return widen(m, v, kind == MEM_U8 || kind == MEM_U16 || kind == MEM_U32);
    }
    Value v = convert(m, get(m, n->in2), t, false);
    fprintf(m->out, "  store %s%s %s, ptr %s, align 1\n", vol, types[t], v.text, addr.text);
    return (Value){0};
}

static const char *atomic_order(unsigned order) {
    static const char *const orders[] = {"monotonic", "acquire", "acquire", "release", "acq_rel", "seq_cst"};
    if (order > ATOMIC_SEQ_CST) cf_die(0, "llvm: invalid atomic order");
    return orders[order];
}

static Value atomic_op(Module *m, const Node *n, unsigned idx) {
    FILE *out = m->out;
    const char *order = atomic_order(n->imm & ((1u << ATOMIC_ORDER_BITS) - 1));
    if (n->op == OP_ATOMIC_FENCE) {
        if (n->imm != ATOMIC_RELAXED) fprintf(out, "  fence %s\n", order);
        return (Value){0};
    }
    Value addr = convert(m, get(m, n->in0), PTR, false);
    Type t = mem_type(n->aux);
    const char *ty = types[t];
    unsigned align = cf_mem_width(n->aux);
    unsigned extra = (unsigned)n->imm >> ATOMIC_ORDER_BITS;
    if (n->op == OP_ATOMIC_LD)
        return widen(m, emit(m, t, "load atomic %s, ptr %s %s, align %u", ty, addr.text, order, align), true);
    if (n->op == OP_ATOMIC_CAS) {
        Value expected = convert(m, get(m, n->in1), PTR, false);
        Value old = emit(m, t, "load %s, ptr %s, align 1", ty, expected.text);
        Value desired = convert(m, get(m, n->in2), t, false);
        Value pair = emit(m, t, "cmpxchg ptr %s, %s %s, %s %s %s %s, align %u",
                          addr.text, ty, old.text, ty, desired.text, order, atomic_order(extra), align);
        Value ok = emit(m, I1, "extractvalue { %s, i1 } %s, 1", ty, pair.text);
        /* A successful exchange must leave the caller's expected object untouched. */
        fprintf(out, "  br i1 %s, label %%done%u, label %%fail%u\nfail%u:\n", ok.text, idx, idx, idx);
        Value actual = emit(m, t, "extractvalue { %s, i1 } %s, 0", ty, pair.text);
        fprintf(out, "  store %s %s, ptr %s, align 1\n  br label %%done%u\ndone%u:\n",
                ty, actual.text, expected.text, idx, idx);
        return widen(m, ok, true);
    }
    Value v = convert(m, get(m, n->in1), t, false);
    if (n->op == OP_ATOMIC_ST) {
        fprintf(out, "  store atomic %s %s, ptr %s %s, align %u\n", ty, v.text, addr.text, order, align);
        return (Value){0};
    }
    /* The frontend negates the operand for subtraction. */
    static const char *const rmw[] = {"add", "add", "and", "or", "xor", "xchg", "add", "add"};
    if (extra > ATOMIC_RMW_C11_SUB) cf_die(0, "llvm: invalid atomic operation");
    return widen(m, emit(m, t, "atomicrmw %s ptr %s, %s %s %s, align %u",
                         rmw[extra], addr.text, ty, v.text, order, align), true);
}

static void return_value(Module *m, Value value) {
    if (m->core->uses_va_start) fputs("  call void @llvm.va_end(ptr %va)\n", m->out);
    CType type = m->core->ret_type;
    Type ret = ty_is_struct(type) ? VOID : abi_type(type);
    if (ty_is_struct(type) && value.type) {
        Value src = convert(m, value, PTR, false);
        fprintf(m->out, "  call void @llvm.memcpy.p0.p0.i64(ptr %%result, ptr %s, i64 %u, i1 false)\n",
                src.text, cf_type_size(type));
        m->used[OP_MEM_BLOCK] = 1;
    }
    if (ret == VOID) fputs("  ret void\n", m->out);
    else if (!value.type) fprintf(m->out, "  ret %s zeroinitializer\n", types[ret]);
    else {
        value = convert(m, value, ret, ty_is_unsigned(m->core->ret_type));
        fprintf(m->out, "  ret %s %s\n", types[ret], value.text);
    }
    m->open = false;
}

static Value call(Module *m, const Node *n) {
    FILE *out = m->out;
    const char *name = NULL;
    Value target = {0};
    FnSig sig;
    if (n->op == OP_EXTERN_CALL) {
        const ExternFn *e = &g_cf.externs[n->imm];
        name = e->name;
        if (e->is_var) return symbol_addr(m, name);
        sig = (FnSig){e->ret_type, e->param_offset, e->num_params, e->is_variadic, e->no_prototype};
    } else if (n->op == OP_CALL_IND) {
        target = convert(m, get(m, n->in0), PTR, false);
        unsigned id = (uint32_t)n->imm >> 8;
        if (id && id <= g_cf.fn_sig_count) sig = g_cf.fn_sigs[id - 1];
        else {
            sig = (FnSig){.ret_type.base = n->imm == 0 ? TY_VOID : n->imm == 2 ? TY_F64 :
                                           n->imm == 3 ? TY_F32 : TY_I64};
        }
    } else {
        const IPCore *c = &g_cf.cores[n->imm];
        name = c->name;
        sig = (FnSig){c->ret_type, c->param_offset, c->num_params, c->is_variadic, c->no_prototype};
    }
    if (m->nargs != n->aux || m->nargs < sig.num_params)
        cf_die(0, "llvm: incorrect call arguments in '%s'", m->core->name);
    Value args[MAX_CALL_ARGS];
    for (unsigned i = 0; i < m->nargs; i++) {
        const Node *arg = m->args[i];
        Value v = get(m, arg->in0);
        if (i < sig.num_params) {
            CType t = g_cf.param_types[sig.param_offset + i];
            v = convert(m, v, abi_type(t), ty_is_unsigned(t));
        } else if (arg->imm == 4 && v.type == I64) v = convert(m, v, I32, false);
        args[i] = v;
    }

    bool record = ty_is_struct(sig.ret_type);
    Type ret = record ? VOID : abi_type(sig.ret_type);
    Value result = {0};
    if (record) result = convert(m, get(m, n->in2), PTR, false);
    fputs("  ", out);
    if (ret != VOID) {
        result = temp(m, ret);
        fprintf(out, "%s = ", result.text);
    }
    fprintf(out, "call %s ", types[ret]);
    if (sig.is_variadic) {
        params(out, sig, false);
        fputc(' ', out);
    }
    if (n->op == OP_CORE_CALL || n->op == OP_CORE_TAIL) core_symbol(out, &g_cf.cores[n->imm]);
    else if (name) symbol(out, name);
    else fputs(target.text, out);
    fputc('(', out);
    if (record) fprintf(out, "ptr %s", result.text);
    for (unsigned i = 0; i < m->nargs; i++)
        fprintf(out, "%s%s %s", i || record ? ", " : "", types[args[i].type], args[i].text);
    fputs(")\n", out);
    m->nargs = 0;
    result = widen(m, result, ty_is_unsigned(sig.ret_type));
    if (n->op == OP_CORE_TAIL) return_value(m, result);
    return result;
}

static Value select_value(Module *m, Value cond, Value a, Value b) {
    return emit(m, a.type, "select i1 %s, %s %s, %s %s", cond.text,
                types[a.type], a.text, types[b.type], b.text);
}

static Value instruction(Module *m, const Node *n, unsigned idx) {
    static const char *const ops[OP_COUNT] = {
        [OP_ADD]="add", [OP_SUB]="sub", [OP_MUL]="mul", [OP_SDIV]="sdiv", [OP_SMOD]="srem",
        [OP_UDIV]="udiv", [OP_UMOD]="urem", [OP_AND]="and", [OP_OR]="or", [OP_XOR]="xor",
        [OP_SHL]="shl", [OP_LSR]="lshr", [OP_ASR]="ashr",
        [OP_FADD]="fadd", [OP_FSUB]="fsub", [OP_FMUL]="fmul", [OP_FDIV]="fdiv",
    };
    FILE *out = m->out;
    Type t = wire_type(n);
    if (n->op == OP_LABEL) {
        if (m->open) fprintf(out, "  br label %%L%d\n", n->imm);
        fprintf(out, "L%d:\n", n->imm);
        m->open = true;
        return (Value){0};
    }
    if (!m->open) {
        fprintf(out, "dead%u:\n", idx);
        m->open = true;
    }
    Value a = n->in0 == WIRE_NONE ? (Value){0} : get(m, n->in0);
    Value b = n->in1 == WIRE_NONE ? (Value){0} : get(m, n->in1);
    if (n->op < OP_COUNT && ops[n->op]) {
        if (n->op == OP_SHL || n->op == OP_ASR || n->op == OP_LSR)
            b = binary(m, "and", b, number(63));
        return binary(m, ops[n->op], a, b);
    }
    switch (n->op) {
    case OP_NOP: break;
    case OP_CONST: {
        int64_t bits = g_cf.consts[n->imm];
        if (t == F32) return emit(m, t, "bitcast i32 %d to float", (int32_t)bits);
        if (t == F64) return emit(m, t, "bitcast i64 %lld to double", (long long)bits);
        return number(bits);
    }
    case OP_COPY: return a;
    case OP_NEG: return binary(m, "sub", number(0), a);
    case OP_BITNOT: return binary(m, "xor", a, number(-1));
    case OP_LNOT: return widen(m, test(m, a, true), true);
    case OP_CMP: case OP_FCMP: return widen(m, compare(m, n->aux, a, b), true);
    case OP_CMP_IMM: return widen(m, compare(m, n->aux, a, number(n->imm)), true);
    case OP_ADD_IMM: return binary(m, "add", a, number(n->imm));
    case OP_SUB_IMM: return binary(m, "sub", a, number(n->imm));
    case OP_AND_IMM: return binary(m, "and", a, number(g_cf.consts[n->imm]));
    case OP_SHL_IMM: return binary(m, "shl", a, number(n->aux & 63));
    case OP_ASR_IMM: return binary(m, "ashr", a, number(n->aux & 63));
    case OP_LSR_IMM: return binary(m, "lshr", a, number(n->aux & 63));
    case OP_SXTB: case OP_SXTH: case OP_SXTW:
    case OP_UXTB: case OP_UXTH: case OP_UXTW: {
        Type narrow = n->op == OP_SXTB || n->op == OP_UXTB ? I8 :
                      n->op == OP_SXTH || n->op == OP_UXTH ? I16 : I32;
        return widen(m, convert(m, a, narrow, false), n->op >= OP_UXTB);
    }
    case OP_ABS: return emit(m, I64, "call i64 @llvm.abs.i64(i64 %s, i1 false)", a.text);
    case OP_POPCNT: return emit(m, I64, "call i64 @llvm.ctpop.i64(i64 %s)", a.text);
    case OP_CTZ: case OP_CLZ:
        return emit(m, I64, "call i64 @llvm.%s.i64(i64 %s, i1 false)",
                    n->op == OP_CTZ ? "cttz" : "ctlz", a.text);
    case OP_MUX: return select_value(m, test(m, get(m, n->in2), false), a, b);
    case OP_ITOF: case OP_UTOF: return convert(m, a, t, n->op == OP_UTOF);
    case OP_FTOI: case OP_FTOU: return convert(m, a, I64, n->op == OP_FTOU);
    case OP_F32_TO_F64: return convert(m, a, F64, false);
    case OP_F64_TO_F32: return convert(m, a, F32, false);
    case OP_FNEG: return emit(m, t, "fneg %s %s", types[t], a.text);
    case OP_FABS: case OP_FSQRT: case OP_FFLOOR:
        return emit(m, t, "call %s @llvm.%s.%s(%s %s)", types[t],
                    n->op == OP_FABS ? "fabs" : n->op == OP_FSQRT ? "sqrt" : "floor",
                    t == F32 ? "f32" : "f64", types[t], a.text);
    case OP_FMIN: case OP_FMAX:
        return emit(m, t, "call %s @llvm.%s.%s(%s %s, %s %s)", types[t],
                    n->op == OP_FMIN ? "minimum" : "maximum", t == F32 ? "f32" : "f64",
                    types[t], a.text, types[t], b.text);
    case OP_FFLOP_RD:
        return emit(m, t, "load %s, ptr %%s%d, align 8", types[t], n->imm);
    case OP_FFLOP_WR:
        fprintf(out, "  store %s %s, ptr %%s%d, align 8\n", types[a.type], a.text, n->imm);
        break;
    case OP_STACK_ADDR: case OP_GLOB_ADDR: case OP_STR_ADDR: return address(m, n);
    case OP_CORE_ADDR: {
        if (n->aux) return symbol_addr(m, g_cf.externs[n->imm].name);
        Value addr = temp(m, I64);
        fprintf(out, "  %s = ptrtoint ptr ", addr.text);
        core_symbol(out, &g_cf.cores[n->imm]);
        fputs(" to i64\n", out);
        return addr;
    }
    case OP_TLS_ADDR:
        return symbol_addr(m, n->aux ? g_cf.externs[n->imm].name : g_cf.globals[n->imm].name);
    case OP_MEM_LD: case OP_MEM_ST: return memory(m, n);
    case OP_VA_BASE: return emit(m, I64, "ptrtoint ptr %%va to i64");
    case OP_ATOMIC_LD: case OP_ATOMIC_ST: case OP_ATOMIC_ADD:
    case OP_ATOMIC_RMW: case OP_ATOMIC_CAS: case OP_ATOMIC_FENCE: return atomic_op(m, n, idx);
    case OP_ALLOCA:
        return widen(m, emit(m, PTR, "alloca i8, i64 %s, align 16", a.text), true);
    case OP_MEM_BLOCK:
        a = convert(m, a, PTR, false);
        if (b.type) {
            b = convert(m, b, PTR, false);
            fprintf(out, "  call void @llvm.memcpy.p0.p0.i64(ptr %s, ptr %s, i64 %d, i1 false)\n",
                    a.text, b.text, n->imm);
        } else {
            fprintf(out, "  call void @llvm.memset.p0.i64(ptr %s, i8 0, i64 %d, i1 false)\n", a.text, n->imm);
        }
        break;
    case OP_ARG:
        if (m->nargs == MAX_CALL_ARGS) cf_die(0, "llvm: too many call arguments");
        m->args[m->nargs++] = n;
        break;
    case OP_CORE_CALL: case OP_CORE_TAIL: case OP_EXTERN_CALL: case OP_CALL_IND: return call(m, n);
    case OP_RET: return_value(m, a); break;
    case OP_LABEL_ADDR: {
        const IPCore *owner = m->labels[n->imm].owner;
        if (!owner) cf_die(0, "llvm: missing label %d", n->imm);
        Value addr = temp(m, I64);
        fprintf(out, "  %s = ptrtoint ptr blockaddress(", addr.text);
        symbol(out, owner->name);
        fprintf(out, ", %%L%d) to i64\n", n->imm);
        return addr;
    }
    case OP_JMP_IND: {
        Value dest = convert(m, a, PTR, false);
        fprintf(out, "  indirectbr ptr %s, [", dest.text);
        bool first = true;
        for (unsigned i = 0; i < g_cf.label_count; i++) {
            if (m->labels[i].owner != m->core || !m->labels[i].taken) continue;
            fprintf(out, "%slabel %%L%u", first ? "" : ", ", i);
            first = false;
        }
        fputs("]\n", out);
        m->open = false;
        break;
    }
    case OP_JMP:
        fprintf(out, "  br label %%L%d\n", n->imm);
        m->open = false;
        break;
    case OP_BRZ: case OP_BRNZ: case OP_BR_CMP: case OP_BR_CMP_IMM: case OP_BR_FCMP: {
        if (n->op == OP_BR_CMP_IMM) b = number(n->next);
        Value cond = n->op == OP_BRZ || n->op == OP_BRNZ ?
                     test(m, a, n->op == OP_BRZ) : compare(m, n->aux, a, b);
        fprintf(out, "  br i1 %s, label %%L%d, label %%next%u\nnext%u:\n", cond.text, n->imm, idx, idx);
        break;
    }
    case OP_SWITCH_TBL: {
        int id = n->imm;
        fprintf(out, "  switch i64 %s, label %%L%u [\n", a.text, g_cf.switch_tables[id].default_lbl);
        for (unsigned j = 0; j < g_cf.switch_tables[id].count; j++) {
            int64_t val = g_cf.switch_tables[id].min_val + j;
            unsigned dest = g_cf.switch_labels[g_cf.switch_tables[id].entry_offset + j];
            fprintf(out, "    i64 %lld, label %%L%u\n", (long long)val, dest);
        }
        fputs("  ]\n", out);
        m->open = false;
        break;
    }
    case OP_ASM_FIXED: case OP_COMPILER_BARRIER:
        fputs("  call void asm sideeffect \"", out);
        if (n->op == OP_ASM_FIXED) asm_insn(out, n);
        fputs("\", \"~{memory}\"()\n", out);
        break;
    case OP_BREAKPOINT:
        fputs("  call void @llvm.trap()\n  unreachable\n", out);
        m->open = false;
        break;
    default: cf_die(0, "llvm: unsupported %s in '%s'", cf_op_name(n->op), m->core->name);
    }
    return (Value){0};
}

static void function(Module *m, IPCore *c) {
    FILE *out = m->out;
    if (c->is_asm) {
        asm_function(out, c);
        return;
    }
    m->core = c;
    m->open = true;
    m->next = m->nargs = 0;
    bool local = c->is_static || c == (g_cf.init_core_id >= 0 ? &g_cf.cores[g_cf.init_core_id] : NULL);
    Type ret = ty_is_struct(c->ret_type) ? VOID : abi_type(c->ret_type);
    fprintf(out, "\ndefine %s%s ", local ? "internal " : c->weak ? "weak " : "", types[ret]);
    symbol(out, c->name);
    params(out, (FnSig){c->ret_type, c->param_offset, c->num_params, c->is_variadic, c->no_prototype}, true);
    fputs(" {\nentry:\n", out);
    if (c->local_mem_bytes)
        fprintf(out, "  %%frame = alloca [%u x i8], align 16\n", c->local_mem_bytes);
    for (unsigned i = 0; i < c->num_locals; i++)
        fprintf(out, "  %%s%u = alloca i64, align 8\n", i);
    if (c->uses_va_start) {
        unsigned size = sizeof(ArmVaList); /* also fits the SysV record and pointer cursors */
        fprintf(out, "  %%va = alloca [%u x i8], align 8\n  call void @llvm.va_start(ptr %%va)\n", size);
        m->used[OP_VA_BASE] = 1;
    }
    for (unsigned i = 0; i < c->num_params; i++) {
        CType param = g_cf.param_types[c->param_offset + i];
        Value v = {.type = abi_type(param)};
        snprintf(v.text, sizeof(v.text), "%%arg%u", i);
        v = widen(m, v, ty_is_unsigned(param));
        fprintf(out, "  store %s %s, ptr %%s%u, align 8\n", types[v.type], v.text, i);
    }
    for (uint32_t i = c->start_node; i < c->end_node; i++) {
        const Node *n = &g_cf.nodes[i];
        if (n->flags & FLAG_DEAD) continue;
        if (n->op >= OP_COUNT) cf_die(0, "llvm: invalid opcode in '%s'", c->name);
        m->used[n->op] |= 1u << wire_type(n);
        if (n->op == OP_EXTERN_CALL || ((n->op == OP_CORE_ADDR || n->op == OP_TLS_ADDR) && n->aux)) {
            if ((unsigned)n->imm >= g_cf.extern_count) cf_die(0, "llvm: invalid extern in '%s'", c->name);
            m->imports[n->imm] = true;
        }
        m->wires[i] = instruction(m, n, i);
    }
    if (m->open) return_value(m, (Value){0});
    fputs("}\n", out);
}

char *cf_llvm_ir(size_t *length) {
    char *text = NULL;
#ifdef _WIN32
    FILE *stream = tmpfile();
    Module m = {.out = stream};
#else
    Module m = {.out = open_memstream(&text, length)};
#endif
    if (!m.out) cf_die(0, "llvm: cannot open output stream");
    m.wires = calloc(g_cf.node_count ? g_cf.node_count : 1, sizeof(*m.wires));
    m.imports = calloc(g_cf.extern_count + 1, sizeof(*m.imports));
    m.labels = calloc(g_cf.label_count + 1, sizeof(*m.labels));
    if (!m.wires || !m.imports || !m.labels) cf_die(0, "llvm: cannot allocate module tables");
    /* Static jump tables can take label addresses in the globals constructor. */
    for (unsigned i = 0; i < g_cf.core_count; i++) {
        const IPCore *c = &g_cf.cores[i];
        if (!defined(c)) continue;
        for (unsigned j = c->start_node; j < c->end_node; j++) {
            const Node *n = &g_cf.nodes[j];
            if ((n->flags & FLAG_DEAD) || (n->op != OP_LABEL && n->op != OP_LABEL_ADDR)) continue;
            if ((unsigned)n->imm >= g_cf.label_count) cf_die(0, "llvm: invalid label %d", n->imm);
            if (n->op == OP_LABEL) m.labels[n->imm].owner = c;
            else m.labels[n->imm].taken = true;
        }
    }
    fputs("; CFabric LLVM IR\n", m.out);
    globals(&m);
    for (uint32_t i = 0; i < g_cf.core_count; i++)
        if (defined(&g_cf.cores[i])) function(&m, &g_cf.cores[i]);
    declarations(&m);
    free(m.labels);
    free(m.imports);
    free(m.wires);
#ifdef _WIN32
    if (fflush(m.out) || fseek(m.out, 0, SEEK_END)) cf_die(0, "llvm: cannot finish module");
    long sz = ftell(m.out);
    if (sz < 0 || fseek(m.out, 0, SEEK_SET)) cf_die(0, "llvm: cannot finish module");
    text = (char *)malloc((size_t)sz + 1);
    if (!text || (sz > 0 && fread(text, 1, (size_t)sz, m.out) != (size_t)sz))
        cf_die(0, "llvm: cannot finish module");
    text[sz] = 0;
    if (length) *length = (size_t)sz;
    fclose(m.out);
#else
    if (ferror(m.out) || fclose(m.out)) cf_die(0, "llvm: cannot finish module");
#endif
    return text;
}
