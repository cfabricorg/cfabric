/* ============================================================================
 * CFabric — Lean model output (--lean)
 *
 * Lowers the optimized IR netlist into a checkable Lean mirror: one def per
 * defined core, one let binding per wire. This is a model of the compiled
 * IR, not a proof about the source program. Generation is agnostic (no Lean
 * invocation); `--lean-check` optionally elaborates the result with the
 * oracle and audits generated cf_target* theorems for sorry/native axioms.
 *
 * Value model (v1, comb-v1): every integer wire is a BitVec 64 holding the
 * value truncated to its IR width and sign-extended (signed) or
 * zero-extended (unsigned). Entry lets truncate parameters to their declared
 * widths; each operation result is truncated to the inferred result width,
 * which reproduces C wrapping semantics for +,-,*,bitwise ops. Division by
 * zero is modeled as 0 (Verilog combinational style / Lean Nat style).
 * ============================================================================ */
#define _POSIX_C_SOURCE 200809L
#include "cfabric_ir.h"
#include "policy.h"

#include <errno.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static bool lean_type_bits(CType t, uint8_t *bits, uint8_t *uns) {
    *uns = 0;
    if (t.ptr_depth > 0 || t.is_array || t.fn_sig) return false;
    switch (t.base) {
    case TY_BOOL: *bits = 1;  *uns = 1; return true;
    case TY_I8:   *bits = 8;  *uns = 0; return true;
    case TY_U8:   *bits = 8;  *uns = 1; return true;
    case TY_I16:  *bits = 16; *uns = 0; return true;
    case TY_U16:  *bits = 16; *uns = 1; return true;
    case TY_I32:  *bits = 32; *uns = 0; return true;
    case TY_U32:  *bits = 32; *uns = 1; return true;
    case TY_I64:  *bits = 64; *uns = 0; return true;
    case TY_U64:  *bits = 64; *uns = 1; return true;
    default: return false;
    }
}

static uint8_t lean_const_bits(int64_t val) {
    if (val >= -128 && val <= 127) return 8;
    if (val >= -32768 && val <= 32767) return 16;
    if (val >= INT32_MIN && val <= INT32_MAX) return 32;
    return 64;
}

static const char *lean_op_name(unsigned op) {
    switch (op) {
    case OP_CONST: return "OP_CONST";
    case OP_COPY: return "OP_COPY";
    case OP_FFLOP_RD: return "OP_FFLOP_RD";
    case OP_FFLOP_WR: return "OP_FFLOP_WR";
    case OP_LABEL: return "OP_LABEL (control flow)";
    case OP_JMP: return "OP_JMP (control flow)";
    case OP_BRZ: case OP_BRNZ: case OP_BR_CMP: case OP_BR_CMP_IMM:
        return "branch (control flow)";
    case OP_CORE_TAIL: return "OP_CORE_TAIL (control flow)";
    case OP_MEM_LD: case OP_MEM_ST: case OP_MEM_BLOCK: return "memory op";
    case OP_FADD: case OP_FSUB: case OP_FMUL: case OP_FDIV: return "float op";
    case OP_EXTERN_CALL: return "OP_EXTERN_CALL";
    case OP_CALL_IND: return "OP_CALL_IND";
    case OP_VLOAD: case OP_VSTORE: return "SIMD op";
    default: return "unsupported opcode";
    }
}

static bool lean_op_ok(unsigned op) {
    switch (op) {
    case OP_CONST: case OP_COPY:
    case OP_ADD: case OP_SUB: case OP_MUL: case OP_SDIV: case OP_SMOD:
    case OP_UDIV: case OP_UMOD: case OP_AND: case OP_OR: case OP_XOR:
    case OP_SHL: case OP_ASR: case OP_LSR: case OP_NEG: case OP_BITNOT:
    case OP_LNOT: case OP_ABS: case OP_CMP:
    case OP_SXTB: case OP_SXTH: case OP_SXTW: case OP_UXTB: case OP_UXTH: case OP_UXTW:
    case OP_MUX: case OP_MUX_CMP_IMM: case OP_MUX_TST1:
    case OP_ADD_IMM: case OP_SUB_IMM: case OP_SHL_IMM: case OP_ASR_IMM:
    case OP_LSR_IMM: case OP_AND_IMM: case OP_CMP_IMM:
    case OP_FFLOP_RD: case OP_FFLOP_WR:
    case OP_ARG: case OP_CORE_CALL: case OP_RET:
        return true;
    default:
        return false;
    }
}

static bool lean_core_emitted(const IPCore *core) {
    return core->is_defined && core->state != CF_CORE_PRUNED &&
           core->start_node < core->end_node;
}

bool cf_lean_precheck(char *errbuf, size_t errsz) {
    for (uint32_t c = 0; c < g_cf.core_count; c++) {
        const IPCore *core = &g_cf.cores[c];
        uint8_t bits = 64, uns = 0;
        bool seen_ret = false;
        bool slot_written[MAX_LOCALS];
        memset(slot_written, 0, sizeof(slot_written));
        for (uint8_t p = 0; p < core->num_params; p++)
            slot_written[p] = true;
        if (!lean_core_emitted(core)) continue;
        if (core->is_variadic) {
            snprintf(errbuf, errsz, "core '%s': variadic functions are not supported by --lean v1",
                     core->name);
            return false;
        }
        if (core->ret_type.base != TY_VOID && !lean_type_bits(core->ret_type, &bits, &uns)) {
            snprintf(errbuf, errsz, "core '%s': unsupported return type for --lean v1", core->name);
            return false;
        }
        for (uint8_t p = 0; p < core->num_params; p++) {
            if (!lean_type_bits(g_cf.param_types[core->param_offset + p], &bits, &uns)) {
                snprintf(errbuf, errsz, "core '%s': unsupported type of parameter %u for --lean v1",
                         core->name, (unsigned)p);
                return false;
            }
        }
        for (uint32_t i = core->start_node; i < core->end_node; i++) {
            const Node *n = &g_cf.nodes[i];
            if (n->flags & FLAG_DEAD) continue;
            if (seen_ret) {
                snprintf(errbuf, errsz, "core '%s': nodes after OP_RET (control flow) are not supported by --lean v1",
                         core->name);
                return false;
            }
            if (!lean_op_ok(n->op)) {
                snprintf(errbuf, errsz, "core '%s' node %u: %s is not in the --lean v1 subset",
                         core->name, i, lean_op_name(n->op));
                return false;
            }
            switch (n->op) {
            case OP_CONST:
                if (n->imm < 0 || (uint32_t)n->imm >= g_cf.const_count) {
                    snprintf(errbuf, errsz, "core '%s' node %u: bad const index", core->name, i);
                    return false;
                }
                break;
            case OP_AND_IMM:
                if (n->imm < 0 || (uint32_t)n->imm >= g_cf.const_count) {
                    snprintf(errbuf, errsz, "core '%s' node %u: bad AND_IMM const index", core->name, i);
                    return false;
                }
                break;
            case OP_FFLOP_RD: case OP_FFLOP_WR:
                if (n->imm < 0 || (uint16_t)n->imm >= MAX_LOCALS) {
                    snprintf(errbuf, errsz, "core '%s' node %u: bad local slot", core->name, i);
                    return false;
                }
                if (n->op == OP_FFLOP_RD && !slot_written[n->imm]) {
                    snprintf(errbuf, errsz,
                             "core '%s' node %u: read of unwritten local slot %d (not a parameter)",
                             core->name, i, (int)n->imm);
                    return false;
                }
                if (n->op == OP_FFLOP_WR) slot_written[n->imm] = true;
                break;
            case OP_CORE_CALL: {
                const IPCore *callee;
                uint8_t cb = 64, cu = 0;
                if (n->imm < 0 || (uint32_t)n->imm >= g_cf.core_count ||
                    !lean_core_emitted(&g_cf.cores[n->imm])) {
                    snprintf(errbuf, errsz, "core '%s' node %u: call to unsupported core", core->name, i);
                    return false;
                }
                callee = &g_cf.cores[n->imm];
                if (callee->ret_type.base != TY_VOID &&
                    !lean_type_bits(callee->ret_type, &cb, &cu)) {
                    snprintf(errbuf, errsz, "core '%s' node %u: call to '%s' with unsupported return type",
                             core->name, i, callee->name);
                    return false;
                }
                if (n->aux > 16) {
                    snprintf(errbuf, errsz, "core '%s' node %u: too many call arguments for --lean v1",
                             core->name, i);
                    return false;
                }
                break;
            }
            case OP_CMP: case OP_CMP_IMM: case OP_MUX_CMP_IMM:
                if (n->aux > CC_HS) {
                    snprintf(errbuf, errsz, "core '%s' node %u: unsupported comparison kind", core->name, i);
                    return false;
                }
                break;
            case OP_RET:
                seen_ret = true;
                break;
            default:
                break;
            }
        }
        if (!seen_ret) {
            snprintf(errbuf, errsz, "core '%s': no OP_RET (control flow) in --lean v1 subset", core->name);
            return false;
        }
    }
    return true;
}

/* ---------- output helpers ---------- */

static void out_write(int fd, const char *buf, size_t len) {
    while (len > 0) {
        ssize_t w = write(fd, buf, len);
        if (w <= 0) return;
        buf += (size_t)w;
        len -= (size_t)w;
    }
}

static void out_printf(int fd, const char *fmt, ...) {
    char tmp[2048];
    va_list ap;
    int n;
    va_start(ap, fmt);
    n = vsnprintf(tmp, sizeof(tmp), fmt, ap);
    va_end(ap);
    if (n <= 0) return;
    if ((size_t)n >= sizeof(tmp)) n = (int)sizeof(tmp) - 1;
    out_write(fd, tmp, (size_t)n);
}

static void file_printf(FILE *f, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vfprintf(f, fmt, ap);
    va_end(ap);
}

/* Truncate a BitVec 64 wire expression to width w (value representation:
 * low w bits, sign-extended when signed). Printed form is an expression;
 * `expr` must be a simple name or a parenthesized expression. */
static void print_trunc(FILE *f, const char *expr, uint8_t w, uint8_t uns) {
    if (w >= 64) {
        fprintf(f, "%s", expr);
        return;
    }
    if (uns || w <= 1) {
        uint64_t mask = (w == 64) ? ~0ULL : ((1ULL << w) - 1ULL);
        fprintf(f, "(%s &&& %llu)", expr, (unsigned long long)mask);
    } else {
        uint64_t half = 1ULL << (w - 1);
        uint64_t mod = 1ULL << w;
        fprintf(f, "(BitVec.ofInt 64 (((%s).toInt + %llu) %% %llu - %llu))",
                expr, (unsigned long long)half, (unsigned long long)mod,
                (unsigned long long)half);
    }
}

static void lean_sanitize_name(const char *src, unsigned id, char *buf, size_t sz) {
    static const char *const keywords[] = {
        "def", "theorem", "let", "in", "if", "then", "else", "match", "fun",
        "return", "axiom", "namespace", "structure", "instance", "class",
        "open", "import", "example", "proof", "where", "with", "do",
        "mutual", "partial", "noncomputable", "unsafe", "private",
        "protected", "abbrev", "set_option", "termination_by",
        /* Lean reserves `main` for the IO entry point (must return IO _). */
        "main",
    };
    size_t o = 0;
    size_t i;
    bool kw = false;
    for (i = 0; src[i] && o + 1 < sz; i++) {
        char ch = src[i];
        if (!((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
              (ch >= '0' && ch <= '9') || ch == '_'))
            ch = '_';
        buf[o++] = ch;
    }
    buf[o] = 0;
    if (o == 0 || (buf[0] >= '0' && buf[0] <= '9')) {
        /* prefix with cf_ */
        memmove(buf + 3, buf, o + 1);
        memcpy(buf, "cf_", 3);
        o += 3;
    }
    for (i = 0; i < sizeof(keywords) / sizeof(keywords[0]); i++) {
        if (!strcmp(buf, keywords[i])) { kw = true; break; }
    }
    if (kw || o == 0) {
        snprintf(buf + o, sz - o, "_cf");
    }
    (void)id;
}

static void wire_ref(const Node *n, uint16_t idx, char *buf, size_t sz) {
    if (idx != WIRE_NONE && g_cf.nodes[idx].op == OP_FFLOP_WR)
        snprintf(buf, sz, "s%d", (int)g_cf.nodes[idx].imm);
    else
        snprintf(buf, sz, "w%u", (unsigned)idx);
    (void)n;
}

/* Comparison expression (Bool condition) for CC codes. */
static void render_cmp(char *buf, size_t sz, const char *a, const char *b, unsigned cc) {
    switch (cc) {
    case CC_EQ: snprintf(buf, sz, "(%s = %s)", a, b); break;
    case CC_NE: snprintf(buf, sz, "(%s != %s)", a, b); break;
    case CC_LT: snprintf(buf, sz, "((%s).toInt < (%s).toInt)", a, b); break;
    case CC_LE: snprintf(buf, sz, "((%s).toInt ≤ (%s).toInt)", a, b); break;
    case CC_GT: snprintf(buf, sz, "((%s).toInt > (%s).toInt)", a, b); break;
    case CC_GE: snprintf(buf, sz, "((%s).toInt ≥ (%s).toInt)", a, b); break;
    case CC_LO: snprintf(buf, sz, "(%s < %s)", a, b); break;
    case CC_LS: snprintf(buf, sz, "(%s ≤ %s)", a, b); break;
    case CC_HI: snprintf(buf, sz, "(%s > %s)", a, b); break;
    case CC_HS: snprintf(buf, sz, "(%s ≥ %s)", a, b); break;
    default: snprintf(buf, sz, "True"); break;
    }
}

static const char lean_prelude[] =
    "-- cfabric Lean prelude v1 (core only; semantics helpers where Lean differs from C)\n"
    "def cf_tdiv (a b : Int) : Int :=\n"
    "  if (0 ≤ a) = (0 ≤ b) then Int.ofNat (a.natAbs / b.natAbs)\n"
    "  else -Int.ofNat (a.natAbs / b.natAbs)\n"
    "def cf_tmod (a b : Int) : Int :=\n"
    "  if b = 0 then 0 else a - cf_tdiv a b * b\n"
    "def cf_sdiv (a b : BitVec 64) : BitVec 64 :=\n"
    "  if b = 0 then 0 else BitVec.ofInt 64 (cf_tdiv a.toInt b.toInt)\n"
    "def cf_smod (a b : BitVec 64) : BitVec 64 :=\n"
    "  if b = 0 then 0 else BitVec.ofInt 64 (cf_tmod a.toInt b.toInt)\n"
    "def cf_sar (a : BitVec 64) (n : BitVec 64) : BitVec 64 :=\n"
    "  BitVec.ofInt 64 (a.toInt / (2 : Int) ^ (n.toNat % 64))\n";

static void emit_body(FILE *body) {
    uint8_t *wb = calloc(MAX_NODES + 1, 1);
    uint8_t *wu = calloc(MAX_NODES + 1, 1);
    char (*names)[CF_IDENT_SIZE] = calloc(g_cf.core_count ? g_cf.core_count : 1, CF_IDENT_SIZE);
    if (!wb || !wu || !names) cf_die(0, "--lean: out of memory");
    for (uint32_t c = 0; c < g_cf.core_count; c++) {
        if (!lean_core_emitted(&g_cf.cores[c])) continue;
        const IPCore *core = &g_cf.cores[c];
        uint8_t slot_bits[MAX_LOCALS];
        uint8_t slot_uns[MAX_LOCALS];
        char ret_expr[64];
        int32_t pending[16];
        unsigned p;
        lean_sanitize_name(core->name, c, names[c], CF_IDENT_SIZE);
        /* de-duplicate sanitized names */
        for (uint32_t d = 0; d < c; d++) {
            if (lean_core_emitted(&g_cf.cores[d]) && !strcmp(names[d], names[c]))
                snprintf(names[c] + strlen(names[c]), CF_IDENT_SIZE - strlen(names[c]),
                         "_%u", c);
        }
        memset(slot_bits, 0, sizeof(slot_bits));
        memset(slot_uns, 0, sizeof(slot_uns));
        for (p = 0; p < core->num_params; p++) {
            uint8_t b = 64, u = 0;
            lean_type_bits(g_cf.param_types[core->param_offset + p], &b, &u);
            slot_bits[p] = b;
            slot_uns[p] = u;
        }
        file_printf(body, "-- core %u: %s -> %s\n", c, core->name, names[c]);
        file_printf(body, "def %s", names[c]);
        for (p = 0; p < core->num_params; p++)
            file_printf(body, " (a%u : BitVec 64)", (unsigned)p);
        file_printf(body, " : BitVec 64 :=\n");
        for (p = 0; p < core->num_params; p++) {
            char ab[16];
            snprintf(ab, sizeof(ab), "a%u", (unsigned)p);
            file_printf(body, "  let s%u := ", (unsigned)p);
            print_trunc(body, ab, slot_bits[p], slot_uns[p]);
            file_printf(body, "\n");
        }
        ret_expr[0] = 0;
        for (p = 0; p < 16; p++) pending[p] = -1;
        for (uint32_t i = core->start_node; i < core->end_node; i++) {
            const Node *n = &g_cf.nodes[i];
            char a[32], b[32], cc[32], expr[768];
            uint8_t w = 64, u = 0;
            if (n->flags & FLAG_DEAD) continue;
            wire_ref(n, n->in0, a, sizeof(a));
            wire_ref(n, n->in1, b, sizeof(b));
            wire_ref(n, n->in2, cc, sizeof(cc));
            switch (n->op) {
            case OP_CONST:
                w = lean_const_bits(g_cf.consts[n->imm]);
                u = g_cf.consts[n->imm] >= 0 ? 1 : 0;
                snprintf(expr, sizeof(expr), "(BitVec.ofNat 64 %llu)",
                         (unsigned long long)(uint64_t)g_cf.consts[n->imm]);
                break;
            case OP_COPY: case OP_SXTB: case OP_UXTB:
                w = n->op == OP_COPY ? wb[n->in0] : 8;
                u = n->op == OP_SXTB ? 0 : (n->op == OP_UXTB ? 1 : wu[n->in0]);
                snprintf(expr, sizeof(expr), "%s", a);
                break;
            case OP_SXTH: case OP_UXTH:
                w = 16; u = n->op == OP_UXTH ? 1 : 0;
                snprintf(expr, sizeof(expr), "%s", a);
                break;
            case OP_SXTW: case OP_UXTW:
                w = 32; u = n->op == OP_UXTW ? 1 : 0;
                snprintf(expr, sizeof(expr), "%s", a);
                break;
            case OP_ADD: case OP_SUB: case OP_MUL: case OP_AND: case OP_OR: case OP_XOR: {
                uint8_t aw = wb[n->in0], bw = wb[n->in1];
                uint8_t m = aw > bw ? aw : bw;
                uint32_t exact = m;
                const char *sym = n->op == OP_ADD ? "+" : n->op == OP_SUB ? "-" :
                    n->op == OP_MUL ? "*" : n->op == OP_AND ? "&&&" :
                    n->op == OP_OR ? "|||" : "^^^";
                if (n->op == OP_ADD || n->op == OP_SUB) exact = (uint32_t)m + 1;
                else if (n->op == OP_MUL) exact = (uint32_t)aw + bw;
                {
                    uint32_t cap = m > 32 ? 64u : 32u;
                    if (exact > cap) exact = cap;
                    if (exact < m) exact = m;
                }
                w = (uint8_t)exact;
                u = wu[n->in0] && wu[n->in1];
                snprintf(expr, sizeof(expr), "(%s %s %s)", a, sym, b);
                break;
            }
            case OP_SDIV: case OP_SMOD: case OP_UDIV: case OP_UMOD: {
                uint8_t m = wb[n->in0] > wb[n->in1] ? wb[n->in0] : wb[n->in1];
                w = m;
                u = n->op == OP_UDIV || n->op == OP_UMOD;
                if (n->op == OP_SDIV) snprintf(expr, sizeof(expr), "(cf_sdiv %s %s)", a, b);
                else if (n->op == OP_SMOD) snprintf(expr, sizeof(expr), "(cf_smod %s %s)", a, b);
                else if (n->op == OP_UDIV)
                    snprintf(expr, sizeof(expr), "(if %s = 0 then (0 : BitVec 64) else %s / %s)", b, a, b);
                else
                    snprintf(expr, sizeof(expr), "(if %s = 0 then (0 : BitVec 64) else %s %% %s)", b, a, b);
                break;
            }
            case OP_SHL: case OP_LSR:
                w = wb[n->in0]; u = n->op == OP_LSR ? 1 : wu[n->in0];
                snprintf(expr, sizeof(expr), "(%s %s %s.toNat)", a, n->op == OP_SHL ? "<<<" : ">>>", b);
                break;
            case OP_ASR:
                w = wb[n->in0]; u = wu[n->in0];
                snprintf(expr, sizeof(expr), "(cf_sar %s %s)", a, b);
                break;
            case OP_NEG: case OP_BITNOT: case OP_ABS:
                w = wb[n->in0]; u = wu[n->in0];
                if (n->op == OP_NEG) snprintf(expr, sizeof(expr), "(-%s)", a);
                else if (n->op == OP_BITNOT)
                    snprintf(expr, sizeof(expr), "(%s ^^^ (BitVec.ofNat 64 18446744073709551615))", a);
                else
                    snprintf(expr, sizeof(expr), "(if (%s).toInt < 0 then -%s else %s)", a, a, a);
                break;
            case OP_LNOT:
                w = 1; u = 1;
                snprintf(expr, sizeof(expr), "(if %s = 0 then (1 : BitVec 64) else 0)", a);
                break;
            case OP_CMP: {
                char cond[256];
                w = 1; u = 1;
                render_cmp(cond, sizeof(cond), a, b, n->aux);
                snprintf(expr, sizeof(expr), "(if %s then (1 : BitVec 64) else 0)", cond);
                break;
            }
            case OP_CMP_IMM: {
                char cond[256], lit[64];
                w = 1; u = 1;
                snprintf(lit, sizeof(lit), "(BitVec.ofNat 64 %llu)",
                         (unsigned long long)(uint64_t)(int64_t)n->imm);
                render_cmp(cond, sizeof(cond), a, lit, n->aux);
                snprintf(expr, sizeof(expr), "(if %s then (1 : BitVec 64) else 0)", cond);
                break;
            }
            case OP_MUX:
                w = wb[n->in0] > wb[n->in1] ? wb[n->in0] : wb[n->in1];
                u = wu[n->in0] && wu[n->in1];
                snprintf(expr, sizeof(expr), "(if %s = 0 then %s else %s)", cc, b, a);
                break;
            case OP_MUX_CMP_IMM: {
                char cond[256], lit[64];
                w = wb[n->in0] > wb[n->in1] ? wb[n->in0] : wb[n->in1];
                u = wu[n->in0] && wu[n->in1];
                snprintf(lit, sizeof(lit), "(BitVec.ofNat 64 %llu)",
                         (unsigned long long)(uint64_t)(int64_t)n->imm);
                render_cmp(cond, sizeof(cond), cc, lit, n->aux);
                snprintf(expr, sizeof(expr), "(if %s then %s else %s)", cond, a, b);
                break;
            }
            case OP_MUX_TST1:
                w = wb[n->in0] > wb[n->in1] ? wb[n->in0] : wb[n->in1];
                u = wu[n->in0] && wu[n->in1];
                snprintf(expr, sizeof(expr), "(if (%s &&& 1) = 0 then %s else %s + %u)",
                         cc, a, b, (unsigned)n->aux);
                break;
            case OP_ADD_IMM: case OP_SUB_IMM: {
                uint8_t cw = lean_const_bits(n->imm);
                w = wb[n->in0] > cw ? wb[n->in0] : cw;
                u = wu[n->in0];
                snprintf(expr, sizeof(expr), "(%s %s (BitVec.ofNat 64 %llu))", a,
                         n->op == OP_ADD_IMM ? "+" : "-",
                         (unsigned long long)(uint64_t)(int64_t)n->imm);
                break;
            }
            case OP_SHL_IMM: case OP_LSR_IMM:
                w = wb[n->in0]; u = n->op == OP_LSR_IMM ? 1 : wu[n->in0];
                snprintf(expr, sizeof(expr), "(%s %s %u)", a,
                         n->op == OP_SHL_IMM ? "<<<" : ">>>", (unsigned)n->aux);
                break;
            case OP_ASR_IMM:
                w = wb[n->in0]; u = wu[n->in0];
                snprintf(expr, sizeof(expr), "(cf_sar %s (BitVec.ofNat 64 %u))", a, (unsigned)n->aux);
                break;
            case OP_AND_IMM:
                w = wb[n->in0]; u = wu[n->in0];
                snprintf(expr, sizeof(expr), "(%s &&& (BitVec.ofNat 64 %llu))", a,
                         (unsigned long long)(uint64_t)g_cf.consts[n->imm]);
                break;
            case OP_FFLOP_RD:
                w = slot_bits[n->imm];
                u = slot_uns[n->imm];
                snprintf(expr, sizeof(expr), "s%d", (int)n->imm);
                file_printf(body, "  let w%u := %s\n", i, expr);
                wb[i] = w; wu[i] = u;
                continue;
            case OP_FFLOP_WR:
                w = wb[n->in0]; u = wu[n->in0];
                slot_bits[n->imm] = w;
                slot_uns[n->imm] = u;
                wb[i] = w; wu[i] = u;
                file_printf(body, "  let s%d := ", (int)n->imm);
                print_trunc(body, a, w, u);
                file_printf(body, "\n");
                continue;
            case OP_ARG:
                if ((n->aux & 0x3Fu) < 16) pending[n->aux & 0x3Fu] = (int32_t)n->in0;
                wb[i] = wb[n->in0];
                continue;
            case OP_CORE_CALL: {
                const IPCore *callee = &g_cf.cores[n->imm];
                uint8_t cb = 64, cu = 0;
                unsigned args = n->aux;
                if (callee->ret_type.base != TY_VOID)
                    lean_type_bits(callee->ret_type, &cb, &cu);
                else { cb = 64; cu = 1; }
                w = cb; u = cu;
                /* expr = callee pending[0..args) */
                {
                    size_t o = (size_t)snprintf(expr, sizeof(expr), "(%s", names[n->imm]);
                    for (unsigned k = 0; k < args && k < 16; k++) {
                        char ab[32];
                        if (pending[k] >= 0 && (uint32_t)pending[k] < g_cf.node_count)
                            wire_ref(n, (uint16_t)pending[k], ab, sizeof(ab));
                        else
                            snprintf(ab, sizeof(ab), "(0 : BitVec 64)");
                        o += (size_t)snprintf(expr + o, sizeof(expr) - o, " %s", ab);
                    }
                    snprintf(expr + o, sizeof(expr) - o, ")");
                }
                memset(pending, 0xFF, sizeof(pending));
                break;
            }
            case OP_RET:
                if (n->in0 == WIRE_NONE) snprintf(ret_expr, sizeof(ret_expr), "(0 : BitVec 64)");
                else wire_ref(n, n->in0, ret_expr, sizeof(ret_expr));
                continue;
            default:
                snprintf(expr, sizeof(expr), "(0 : BitVec 64)");
                break;
            }
            wb[i] = w; wu[i] = u;
            file_printf(body, "  let w%u := ", i);
            if (n->op == OP_CORE_CALL || n->op == OP_COPY)
                file_printf(body, "%s\n", expr);
            else {
                print_trunc(body, expr, w, u);
                file_printf(body, "\n");
            }
        }
        if (!ret_expr[0]) snprintf(ret_expr, sizeof(ret_expr), "(0 : BitVec 64)");
        file_printf(body, "  %s\n\n", ret_expr);
    }
    free(wb);
    free(wu);
    free(names);
}

static uint64_t lean_fnv1a(const unsigned char *data, size_t len) {
    uint64_t h = 1469598103934665603ULL;
    for (size_t i = 0; i < len; i++) {
        h ^= data[i];
        h *= 1099511628211ULL;
    }
    return h;
}

static char *read_all_file(const char *path, size_t *len_out) {
    FILE *f = fopen(path, "rb");
    char *buf;
    long sz;
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
    sz = ftell(f);
    if (sz < 0) { fclose(f); return NULL; }
    rewind(f);
    buf = malloc((size_t)sz + 1);
    if (!buf) { fclose(f); return NULL; }
    if (sz > 0 && fread(buf, 1, (size_t)sz, f) != (size_t)sz) {
        free(buf);
        fclose(f);
        return NULL;
    }
    fclose(f);
    buf[sz] = 0;
    *len_out = (size_t)sz;
    return buf;
}

void cf_lean_emit(int out_fd, const char *source_name,
                  const char *human_text, size_t human_len) {
    FILE *body = tmpfile();
    long body_len;
    unsigned char *body_buf;
    uint64_t hash;
    if (!body) cf_die(0, "--lean: cannot create temporary buffer: %s", strerror(errno));
    file_printf(body, "%s", lean_prelude);
    emit_body(body);
    if (fflush(body) != 0) cf_die(0, "--lean: cannot write model body: %s", strerror(errno));
    body_len = ftell(body);
    if (body_len < 0) cf_die(0, "--lean: cannot size model body");
    rewind(body);
    body_buf = malloc((size_t)body_len + 1);
    if (!body_buf) cf_die(0, "--lean: out of memory");
    if (body_len > 0 && fread(body_buf, 1, (size_t)body_len, body) != (size_t)body_len)
        cf_die(0, "--lean: cannot read model body");
    fclose(body);
    hash = lean_fnv1a(body_buf, (size_t)body_len);
    out_printf(out_fd,
               "-- generated by cfabric --lean (emitter=comb-v1, prelude=1, lean>=4.37.1) [unchecked]\n"
               "-- cfabric:lean:source=%s hash=%016llx\n"
               "-- BEGIN GENERATED cfabric:lean comb-v1\n",
               source_name ? source_name : "<unknown>",
               (unsigned long long)hash);
    out_write(out_fd, (const char *)body_buf, (size_t)body_len);
    free(body_buf);
    out_write(out_fd, "-- END GENERATED cfabric:lean\n", sizeof("-- END GENERATED cfabric:lean\n") - 1);
    out_write(out_fd, "-- BEGIN HUMAN cfabric:lean\n", sizeof("-- BEGIN HUMAN cfabric:lean\n") - 1);
    if (human_text && human_len > 0) {
        out_write(out_fd, human_text, human_len);
        if (human_text[human_len - 1] != '\n') out_write(out_fd, "\n", 1);
    } else {
        static const char todo[] =
            "-- TODO: state the property you want guaranteed for each core below,\n"
            "-- then replace the placeholder True statements with real ones.\n"
            "-- A cf_target* theorem depending on sorryAx fails --lean-check.\n";
        out_write(out_fd, todo, sizeof(todo) - 1);
        for (uint32_t c = 0; c < g_cf.core_count; c++) {
            char nm[CF_IDENT_SIZE];
            if (!lean_core_emitted(&g_cf.cores[c])) continue;
            lean_sanitize_name(g_cf.cores[c].name, c, nm, sizeof(nm));
            out_printf(out_fd, "theorem cf_target_%s : True := by sorry\n", nm);
        }
    }
    out_write(out_fd, "-- END HUMAN cfabric:lean\n", sizeof("-- END HUMAN cfabric:lean\n") - 1);
}

int cf_lean_existing_state(const char *path, char **human_out, size_t *human_len_out,
                           char *errbuf, size_t errsz) {
    FILE *probe = fopen(path, "rb");
    size_t len = 0;
    char *buf, *gen_begin, *gen_end, *hum_begin, *hum_end, *body, *body_end, *hashp;
    uint64_t want = 0, got;
    if (!probe) {
        if (errno == ENOENT) return 0;
        snprintf(errbuf, errsz, "cannot read '%s': %s", path, strerror(errno));
        return -1;
    }
    fclose(probe);
    buf = read_all_file(path, &len);
    if (!buf) {
        snprintf(errbuf, errsz, "cannot read '%s'", path);
        return -1;
    }
    gen_begin = strstr(buf, "-- BEGIN GENERATED cfabric:lean");
    gen_end = gen_begin ? strstr(gen_begin, "-- END GENERATED cfabric:lean") : NULL;
    hum_begin = gen_end ? strstr(gen_end, "-- BEGIN HUMAN cfabric:lean") : NULL;
    hum_end = hum_begin ? strstr(hum_begin, "-- END HUMAN cfabric:lean") : NULL;
    if (!gen_begin || !gen_end || !hum_begin || !hum_end) {
        free(buf);
        return 2;
    }
    hashp = strstr(buf, "hash=");
    if (!hashp || hashp > gen_begin) {
        free(buf);
        snprintf(errbuf, errsz, "'%s' has cfabric regions but no hash; refusing to update (use --lean-force)", path);
        return -1;
    }
    want = strtoull(hashp + 5, NULL, 16);
    body = strchr(gen_begin, '\n');
    if (!body) { free(buf); return 2; }
    body++;
    body_end = gen_end;
    while (body_end > body && body_end[-1] != '\n') body_end--;
    got = lean_fnv1a((const unsigned char *)body, (size_t)(body_end - body));
    if (got != want) {
        free(buf);
        snprintf(errbuf, errsz,
                 "'%s' was edited inside the GENERATED region; move edits to the HUMAN region or use --lean-force", path);
        return -1;
    }
    {
        char *hstart = strchr(hum_begin, '\n');
        char *hend = hum_end;
        size_t hlen;
        char *human;
        if (!hstart) { free(buf); return 2; }
        hstart++;
        while (hend > hstart && hend[-1] != '\n') hend--;
        hlen = (size_t)(hend - hstart);
        human = malloc(hlen + 1);
        if (!human) {
            free(buf);
            snprintf(errbuf, errsz, "out of memory reading '%s'", path);
            return -1;
        }
        memcpy(human, hstart, hlen);
        human[hlen] = 0;
        *human_out = human;
        *human_len_out = hlen;
    }
    free(buf);
    return 1;
}

/* ---------- --lean-check: oracle invocation ---------- */

static const char *lean_binary(void) {
    const char *b = cf_safe_getenv("CF_LEAN");
    return (b && b[0]) ? b : "lean";
}

static int lean_timeout_sec(void) {
    const char *s = cf_safe_getenv("CF_LEAN_TIMEOUT");
    int v = s ? atoi(s) : 0;
    return v > 0 ? v : 120;
}

/* Run argv (argv[0] resolved via PATH inside execvp) capturing stdout+stderr
 * to logf. Returns exit status, 127 on exec failure, -2 on timeout. */
static int run_capture(char *const argv[], FILE *logf, int timeout_sec) {
    pid_t pid = fork();
    int status = 0;
    struct timespec t0;
    if (pid < 0) return -1;
    if (pid == 0) {
        (void)setsid();
        dup2(fileno(logf), STDOUT_FILENO);
        dup2(fileno(logf), STDERR_FILENO);
        execvp(argv[0], argv);
        _exit(127);
    }
    clock_gettime(CLOCK_MONOTONIC, &t0);
    for (;;) {
        pid_t r = waitpid(pid, &status, WNOHANG);
        if (r == pid) break;
        if (r < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        {
            struct timespec now;
            double elapsed;
            clock_gettime(CLOCK_MONOTONIC, &now);
            elapsed = (double)(now.tv_sec - t0.tv_sec) +
                      (double)(now.tv_nsec - t0.tv_nsec) / 1e9;
            if (elapsed > (double)timeout_sec) {
                kill(-pid, SIGKILL);
                while (waitpid(pid, &status, 0) < 0 && errno == EINTR) { }
                return -2;
            }
        }
        {
            struct timespec sl = {0, 50 * 1000 * 1000};
            nanosleep(&sl, NULL);
        }
    }
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    return -3;
}

static long lean_file_pos(FILE *f) {
    if (fseek(f, 0, SEEK_END) != 0) return -1;
    return ftell(f);
}

static void log_tail(FILE *logf, char *errbuf, size_t errsz) {
    long sz = lean_file_pos(logf);
    char *buf;
    size_t want, off;
    if (sz <= 0 || errsz == 0) {
        snprintf(errbuf, errsz, "lean produced no output");
        return;
    }
    want = (size_t)sz < errsz - 1 ? (size_t)sz : errsz - 1;
    off = (size_t)sz - want;
    buf = malloc(want + 1);
    if (!buf) { snprintf(errbuf, errsz, "lean failed"); return; }
    if (fseek(logf, (long)off, SEEK_SET) != 0 || fread(buf, 1, want, logf) != want) {
        free(buf);
        snprintf(errbuf, errsz, "lean failed");
        return;
    }
    buf[want] = 0;
    /* trim leading partial line and trailing whitespace */
    {
        char *s = buf;
        size_t l;
        if (off > 0) {
            char *nl = strchr(s, '\n');
            if (nl) s = nl + 1;
        }
        l = strlen(s);
        while (l > 0 && (s[l - 1] == '\n' || s[l - 1] == '\r' || s[l - 1] == ' ' || s[l - 1] == '\t'))
            s[--l] = 0;
        snprintf(errbuf, errsz, "%s", s);
    }
    free(buf);
}

int cf_lean_check_file(const char *path, char *version_out, size_t version_sz,
                       char *errbuf, size_t errsz) {
    const char *bin = lean_binary();
    int timeout = lean_timeout_sec();
    FILE *logf = tmpfile();
    char *argv_file[3];
    int rc;
    if (!logf) {
        snprintf(errbuf, errsz, "--lean-check: cannot create log capture: %s", strerror(errno));
        return 2;
    }
    argv_file[0] = (char *)bin;
    argv_file[1] = (char *)path;
    argv_file[2] = NULL;
    rc = run_capture(argv_file, logf, timeout);
    if (rc == 127 || rc == -1) {
        snprintf(errbuf, errsz, "--lean-check: cannot run '%s' (set CF_LEAN to a working lean binary)", bin);
        fclose(logf);
        return 2;
    }
    if (rc == -2) {
        snprintf(errbuf, errsz, "--lean-check: lean timed out after %ds on '%s'", timeout, path);
        fclose(logf);
        return 1;
    }
    if (rc != 0) {
        char tail[1024];
        tail[0] = 0;
        log_tail(logf, tail, sizeof(tail));
        snprintf(errbuf, errsz, "--lean-check: lean rejected '%s': %s", path, tail);
        fclose(logf);
        return 1;
    }
    fclose(logf);

    /* Axiom audit of cf_target* theorems via an appended #print axioms copy. */
    {
        size_t len = 0;
        char *content = read_all_file(path, &len);
        char names[16][128];
        unsigned nnames = 0;
        if (content) {
            const char *p = content;
            while (nnames < 16 && (p = strstr(p, "theorem cf_target")) != NULL) {
                const char *s = p + strlen("theorem ");
                size_t o = 0;
                while (s[o] && ((s[o] >= 'a' && s[o] <= 'z') || (s[o] >= 'A' && s[o] <= 'Z') ||
                                (s[o] >= '0' && s[o] <= '9') || s[o] == '_' || s[o] == '\'' || s[o] == '.'))
                    o++;
                if (o >= 8 && o < sizeof(names[0])) {
                    memcpy(names[nnames], s, o);
                    names[nnames][o] = 0;
                    nnames++;
                }
                p = s + o;
            }
        }
        if (nnames > 0) {
            char tmpl[4096];
            int tfd;
            FILE *af;
            FILE *alog = tmpfile();
            char *aargv[3];
            int arc;
            snprintf(tmpl, sizeof(tmpl), "%s.auditXXXXXX", path);
            tfd = mkstemp(tmpl);
            if (tfd < 0 || !alog) {
                if (tfd >= 0) { close(tfd); unlink(tmpl); }
                if (alog) fclose(alog);
                free(content);
                snprintf(errbuf, errsz, "--lean-check: cannot stage axiom audit for '%s'", path);
                return 2;
            }
            close(tfd);
            af = fopen(tmpl, "w");
            if (!af) {
                unlink(tmpl);
                fclose(alog);
                free(content);
                snprintf(errbuf, errsz, "--lean-check: cannot stage axiom audit for '%s'", path);
                return 2;
            }
            fwrite(content, 1, len, af);
            for (unsigned i = 0; i < nnames; i++)
                fprintf(af, "\n#print axioms %s\n", names[i]);
            fclose(af);
            aargv[0] = (char *)bin;
            aargv[1] = tmpl;
            aargv[2] = NULL;
            arc = run_capture(aargv, alog, timeout);
            unlink(tmpl);
            if (arc == 0) {
                long sz = lean_file_pos(alog);
                char *logbuf = malloc((size_t)(sz > 0 ? sz : 0) + 1);
                if (logbuf) {
                    size_t got = 0;
                    rewind(alog);
                    if (sz > 0) got = fread(logbuf, 1, (size_t)sz, alog);
                    logbuf[got] = 0;
                    if (strstr(logbuf, "sorryAx")) {
                        snprintf(errbuf, errsz,
                                 "--lean-check: incomplete proof: a cf_target theorem depends on sorryAx");
                        free(logbuf);
                        fclose(alog);
                        free(content);
                        return 1;
                    }
                    if (strstr(logbuf, "ofReduceBool") || strstr(logbuf, "_native.bv_decide.ax_")) {
                        snprintf(errbuf, errsz,
                                 "--lean-check: proof depends on a native-evaluation axiom (ofReduceBool/bv_decide), rejected");
                        free(logbuf);
                        fclose(alog);
                        free(content);
                        return 1;
                    }
                    free(logbuf);
                }
            } else if (arc == 127 || arc == -1) {
                fclose(alog);
                free(content);
                snprintf(errbuf, errsz, "--lean-check: cannot run '%s' for axiom audit", bin);
                return 2;
            } else {
                fclose(alog);
                free(content);
                snprintf(errbuf, errsz, "--lean-check: axiom audit run failed for '%s'", path);
                return 1;
            }
            fclose(alog);
        }
        free(content);
    }

    /* Version string for the [checked: lean …] header. Best effort. */
    if (version_out && version_sz > 0) {
        FILE *vlog = tmpfile();
        char *vargv[3];
        version_out[0] = 0;
        if (vlog) {
            char *v;
            vargv[0] = (char *)bin;
            vargv[1] = (char *)"--version";
            vargv[2] = NULL;
            if (run_capture(vargv, vlog, 30) == 0) {
                long sz = lean_file_pos(vlog);
                if (sz > 0) {
                    char *buf = malloc((size_t)sz + 1);
                    if (buf) {
                        size_t got;
                        rewind(vlog);
                        got = fread(buf, 1, (size_t)sz, vlog);
                        buf[got] = 0;
                        v = strstr(buf, "version ");
                        if (v) {
                            size_t o = 0;
                            v += strlen("version ");
                            while (v[o] && v[o] != ' ' && v[o] != ',' && v[o] != ')' &&
                                   o + 1 < version_sz) {
                                version_out[o] = v[o];
                                o++;
                            }
                            version_out[o] = 0;
                        }
                        free(buf);
                    }
                }
            }
            fclose(vlog);
        }
        if (!version_out[0]) snprintf(version_out, version_sz, "unknown");
    }
    return 0;
}

bool cf_lean_mark_checked(const char *path, const char *version) {
    size_t len = 0;
    char *buf = read_all_file(path, &len);
    char *hit;
    char repl[128];
    FILE *f;
    size_t pre, post;
    if (!buf) return false;
    hit = strstr(buf, "[unchecked]");
    if (!hit) { free(buf); return false; }
    snprintf(repl, sizeof(repl), "[checked: lean %s]", version ? version : "unknown");
    pre = (size_t)(hit - buf);
    post = len - pre - strlen("[unchecked]");
    f = fopen(path, "wb");
    if (!f) { free(buf); return false; }
    fwrite(buf, 1, pre, f);
    fputs(repl, f);
    fwrite(hit + strlen("[unchecked]"), 1, post, f);
    fclose(f);
    free(buf);
    return true;
}
