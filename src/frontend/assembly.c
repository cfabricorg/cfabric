#include "assembly.h"
#include "cf_str.h"
#include "frontend.h"
#include "cfabric_ir.h"
#include "arch/object.h"

#include <ctype.h>
#include <stdlib.h>

static bool asm_uint16(CfStr text, unsigned *value) {
    asm_skip_space(&text);
    asm_take(&text, CF_STR_LIT("#"));
    asm_skip_space(&text);
    if (!asm_digit(text)) return false;
    char *end;
    unsigned long number = strtoul(text.ptr, &end, 0);
    if (end != text.ptr + text.len || number > UINT16_MAX) return false;
    *value = (unsigned)number;
    return true;
}

const Arm64AsmOp *cf_arm64_asm_op(CfStr mnemonic) {
    static const Arm64AsmOp ops[] = {
        { CF_STR_INIT("mov"), 0xAA0003E0u, true },
        { CF_STR_INIT("mvn"), 0xAA2003E0u, true },
        { CF_STR_INIT("neg"), 0xCB0003E0u, true },
        { CF_STR_INIT("add"), 0x8B000000u, false },
        { CF_STR_INIT("sub"), 0xCB000000u, false },
        { CF_STR_INIT("mul"), 0x9B007C00u, false },
        { CF_STR_INIT("smulh"), 0x9B407C00u, false },
        { CF_STR_INIT("umulh"), 0x9BC07C00u, false },
        { CF_STR_INIT("and"), 0x8A000000u, false },
        { CF_STR_INIT("orr"), 0xAA000000u, false },
        { CF_STR_INIT("eor"), 0xCA000000u, false },
        { CF_STR_INIT("lsl"), 0x9AC02000u, false },
        { CF_STR_INIT("lsr"), 0x9AC02400u, false },
        { CF_STR_INIT("asr"), 0x9AC02800u, false },
        { CF_STR_INIT("udiv"), 0x9AC00800u, false },
        { CF_STR_INIT("sdiv"), 0x9AC00C00u, false },
    };
    for (size_t i = 0; i < sizeof(ops) / sizeof(*ops); i++)
        if (cf_str_eq(mnemonic, ops[i].mnemonic)) return &ops[i];
    return NULL;
}

AsmInsn cf_asm_fixed(int arch, CfStr mnemonic, CfStr operands) {
    if (arch == ARCH_ARM64 && cf_str_eq(mnemonic, CF_STR_LIT("brk"))) {
        unsigned value;
        if (asm_uint16(operands, &value)) return (AsmInsn){0xD4200000u | (value << 5), 4};
        return (AsmInsn){0};
    }
    if (arch == ARCH_ARM64 &&
        (cf_str_eq(mnemonic, CF_STR_LIT("dmb")) || cf_str_eq(mnemonic, CF_STR_LIT("dsb")))) {
        static const CfStr domains[16] = {
            [1] = CF_STR_INIT("oshld"), [2] = CF_STR_INIT("oshst"), [3] = CF_STR_INIT("osh"),
            [5] = CF_STR_INIT("nshld"), [6] = CF_STR_INIT("nshst"), [7] = CF_STR_INIT("nsh"),
            [9] = CF_STR_INIT("ishld"), [10] = CF_STR_INIT("ishst"), [11] = CF_STR_INIT("ish"),
            [13] = CF_STR_INIT("ld"), [14] = CF_STR_INIT("st"), [15] = CF_STR_INIT("sy"),
        };
        for (unsigned i = 1; i < 16; i++) {
            if (operands.len && cf_str_eq(operands, domains[i])) {
                uint32_t code = cf_str_eq(mnemonic, CF_STR_LIT("dmb")) ? 0xD50330BFu : 0xD503309Fu;
                return (AsmInsn){code | (i << 8), 4};
            }
        }
        return (AsmInsn){0};
    }
    if (arch == ARCH_ARM64 && cf_str_eq(mnemonic, CF_STR_LIT("isb")) &&
        (!operands.len || cf_str_eq(operands, CF_STR_LIT("sy")))) {
        return (AsmInsn){0xD5033FDFu, 4};
    }
    if (operands.len) return (AsmInsn){0};
    static const struct {
        CfStr mnemonic;
        uint32_t bits;
        uint8_t arch, size;
    } ops[] = {
        { CF_STR_INIT("nop"), 0xD503201Fu, ARCH_ARM64, 4 },
        { CF_STR_INIT("yield"), 0xD503203Fu, ARCH_ARM64, 4 },
        { CF_STR_INIT("wfe"), 0xD503205Fu, ARCH_ARM64, 4 },
        { CF_STR_INIT("wfi"), 0xD503207Fu, ARCH_ARM64, 4 },
        { CF_STR_INIT("sev"), 0xD503209Fu, ARCH_ARM64, 4 },
        { CF_STR_INIT("sevl"), 0xD50320BFu, ARCH_ARM64, 4 },
        { CF_STR_INIT("int3"), 0xCCu, ARCH_X64, 1 },
        { CF_STR_INIT("nop"), 0x90u, ARCH_X64, 1 },
        { CF_STR_INIT("pause"), 0x90F3u, ARCH_X64, 2 },
        { CF_STR_INIT("lfence"), 0xE8AE0Fu, ARCH_X64, 3 },
        { CF_STR_INIT("mfence"), 0xF0AE0Fu, ARCH_X64, 3 },
        { CF_STR_INIT("sfence"), 0xF8AE0Fu, ARCH_X64, 3 },
        { CF_STR_INIT("nop"), 0x00000013u, ARCH_RV64, 4 },
        { CF_STR_INIT("fence"), 0x0FF0000Fu, ARCH_RV64, 4 },
        { CF_STR_INIT("ebreak"), 0x00100073u, ARCH_RV64, 4 },
    };
    for (size_t i = 0; i < sizeof(ops) / sizeof(*ops); i++) {
        if (ops[i].arch != arch || !cf_str_eq(mnemonic, ops[i].mnemonic)) continue;
        return (AsmInsn){ops[i].bits, ops[i].size};
    }
    return (AsmInsn){0};
}

static bool arm64_register(CfStr *text, char width, unsigned *reg) {
    asm_skip_space(text);
    if (!text->len || text->ptr[0] != width) return false;
    text->ptr++;
    text->len--;
    if (asm_take(text, CF_STR_LIT("zr"))) {
        *reg = 31;
        return true;
    }
    if (!asm_digit(*text)) return false;
    unsigned number = 0;
    do {
        number = 10 * number + (unsigned)(*text->ptr - '0');
        if (number > 30) return false;
        text->ptr++;
        text->len--;
    } while (asm_digit(*text));
    *reg = number;
    return true;
}

static bool asm_separator(CfStr *text) {
    asm_skip_space(text);
    return asm_take(text, CF_STR_LIT(","));
}

static AsmInsn arm64_register_insn(CfStr mnemonic, CfStr operands) {
    const Arm64AsmOp *op = cf_arm64_asm_op(mnemonic);
    if (!op) return (AsmInsn){0};
    unsigned dest, lhs, rhs = 0;
    char width = operands.len && *operands.ptr == 'w' ? 'w' : 'x';
    if (!arm64_register(&operands, width, &dest) || !asm_separator(&operands)) return (AsmInsn){0};
    if (cf_str_eq(mnemonic, CF_STR_LIT("mov"))) {
        unsigned immediate;
        if (asm_uint16(operands, &immediate)) {
            uint32_t bits = width == 'w' ? 0x52800000u : 0xD2800000u;
            return (AsmInsn){bits | (immediate << 5) | dest, 4};
        }
    }
    if (width != 'x' || !arm64_register(&operands, 'x', &lhs)) return (AsmInsn){0};
    if (!op->unary && (!asm_separator(&operands) || !arm64_register(&operands, 'x', &rhs)))
        return (AsmInsn){0};
    if (asm_trim(operands).len) return (AsmInsn){0};
    return (AsmInsn){cf_arm64_asm_regs(op->bits, op->unary, dest, lhs, rhs), 4};
}

/* AUDIT[RED] ASM-18 (source): standalone ARM64/RV64 stub (4 RV64 insns; no branches/sections) */
AsmInsn cf_asm_file_insn(int arch, CfStr mnemonic, CfStr operands) {
    if (!operands.len && cf_str_eq(mnemonic, CF_STR_LIT("ret"))) {
        if (arch == ARCH_ARM64) return (AsmInsn){0xD65F03C0u, 4};
        if (arch == ARCH_X64) return (AsmInsn){0xC3u, 1};
        return (AsmInsn){0x00008067u, 4};
    }
    AsmInsn insn = cf_asm_fixed(arch, mnemonic, operands);
    if (!insn.size && arch == ARCH_ARM64) insn = arm64_register_insn(mnemonic, operands);
    return insn;
}

/* Assembly functions supply their own return and have no compiler frame.
 * Preserve the exact layout used to resolve block-local branches. */
uint32_t cf_emit_asm_body(IPCore *core, uint32_t offset, uint32_t *capacity) {
    core->body_offset = offset;
    for (uint32_t i = core->start_node; i < core->end_node; i++) {
        const Node *n = &g_cf.nodes[i];
        if (n->op != OP_ASM_FIXED || !n->aux || n->aux > 4)
            cf_die(0, "invalid assembly body in '%s'", core->name);
        if (offset > *capacity || n->aux > *capacity - offset) {
            *capacity = cf_grow_object_buffer(offset, n->aux);
            if (offset > *capacity || n->aux > *capacity - offset)
                cf_die(0, "assembly code buffer overflow");
        }
        if (CF_DEBUG) cf_debug_pc(offset, CF_DEBUG->nodes[i]);
        for (unsigned j = 0; j < n->aux; j++)
            g_cf.jit_buf[offset++] = (uint8_t)((uint32_t)n->imm >> (8 * j));
    }
    return offset;
}

static IPCore *asm_symbol(CfStr name, int line) {
    if (!name.len || name.len >= CF_IDENT_SIZE || asm_digit(name)) {
        cf_die(line, "invalid assembly symbol '%.*s'", CF_STR_FMT(name));
    }
    for (size_t i = 0; i < name.len; i++) {
        unsigned char c = (unsigned char)name.ptr[i];
        if (!isalnum(c) && c != '_' && c != '.' && c != '$')
            cf_die(line, "invalid assembly symbol '%.*s'", CF_STR_FMT(name));
    }
    for (uint32_t i = 0; i < g_cf.core_count; i++) {
        if (cf_str_eq(name, cf_str_cstr(g_cf.cores[i].name))) return &g_cf.cores[i];
    }
    if (g_cf.core_count == MAX_CORES) cf_die(line, "too many assembly symbols");
    IPCore *core = &g_cf.cores[g_cf.core_count++];
    cf_reset_core(core);
    cf_str_terminate(core->name, name);
    core->is_static = true;
    core->is_asm = true;
    return core;
}

/* Straight-line ARM64 leaf functions can use the normal integer IR on
 * Wasm and RISC-V. No raw target instructions or host registers are
 * available in this mode. All operands must be defined within the leaf. */
typedef struct {
    bool active;
    IPCore *function;
    uint16_t regs[32];
} AsmLeaf;

static void asm_leaf_insn(AsmLeaf *leaf, CfStr mnemonic, CfStr args, int line) {
    if (!leaf->function) cf_die(line, "expected a function label before instruction");
    if (g_cf.node_count >= MAX_NODES) cf_die(line, "assembly IR limit exceeded");
    if (!args.len && cf_str_eq(mnemonic, CF_STR_LIT("nop"))) return;
    if (!args.len && cf_str_eq(mnemonic, CF_STR_LIT("ret"))) {
        if (leaf->regs[0] == WIRE_NONE) cf_die(line, "assembly return requires a value in x0");
        cf_ir_append(OP_RET, 0, 0, leaf->regs[0], WIRE_NONE, WIRE_NONE, 0);
        leaf->function->end_node = g_cf.node_count;
        leaf->function = NULL;
        return;
    }
    unsigned dest, lhs, rhs, imm;
    if (!arm64_register(&args, 'x', &dest) || !asm_separator(&args))
        cf_die(line, "unsupported portable assembly instruction '%.*s'", CF_STR_FMT(mnemonic));
    uint16_t result = WIRE_NONE;
    if (cf_str_eq(mnemonic, CF_STR_LIT("mov")) && asm_uint16(args, &imm)) {
        result = cf_ir_append(OP_CONST, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, cf_add_const(imm));
    } else {
        if (!arm64_register(&args, 'x', &lhs) || leaf->regs[lhs] == WIRE_NONE)
            cf_die(line, "expected an initialized source register");
        if (cf_str_eq(mnemonic, CF_STR_LIT("mov"))) {
            result = leaf->regs[lhs];
        } else {
            static const struct { CfStr name; uint8_t op; } ops[] = {
                {CF_STR_INIT("add"), OP_ADD}, {CF_STR_INIT("sub"), OP_SUB}, {CF_STR_INIT("mul"), OP_MUL},
                {CF_STR_INIT("and"), OP_AND}, {CF_STR_INIT("orr"), OP_OR}, {CF_STR_INIT("eor"), OP_XOR},
            };
            if (!asm_separator(&args) || !arm64_register(&args, 'x', &rhs) || leaf->regs[rhs] == WIRE_NONE)
                cf_die(line, "expected an initialized second source register");
            for (size_t i = 0; i < sizeof(ops) / sizeof(*ops); i++) {
                if (!cf_str_eq(mnemonic, ops[i].name)) continue;
                result = cf_ir_append(ops[i].op, FLAG_PURE, 0, leaf->regs[lhs], leaf->regs[rhs], WIRE_NONE, 0);
                break;
            }
        }
        if (args.len || result == WIRE_NONE)
            cf_die(line, "unsupported portable assembly instruction '%.*s'", CF_STR_FMT(mnemonic));
    }
    if (dest != 31) leaf->regs[dest] = result;
}

static void asm_file_statement(CfStr text, uint32_t *offset, uint32_t capacity, int line, AsmLeaf *leaf) {
    const char *colon;
    while (text.len && (colon = memchr(text.ptr, ':', text.len))) {
        IPCore *core = asm_symbol(asm_trim(cf_str_between(text.ptr, colon)), line);
        if (core->is_defined) cf_die(line, "duplicate assembly label '%s'", core->name);
        core->is_defined = true;
        core->jit_offset = core->body_offset = *offset;
        if (leaf->active) {
            if (leaf->function) cf_die(line, "missing ret before assembly label");
            core->is_asm = false;
            core->start_node = g_cf.node_count;
            core->ret_type = (CType){.base = cf_target_ilp32() ? TY_I32 : TY_I64};
            leaf->function = core;
            for (unsigned r = 0; r < 31; r++) leaf->regs[r] = WIRE_NONE;
            if (g_cf.node_count >= MAX_NODES) cf_die(line, "assembly IR limit exceeded");
            leaf->regs[31] = cf_ir_append(OP_CONST, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, cf_add_const(0));
        }
        size_t used = (size_t)(colon + 1 - text.ptr);
        text = asm_trim(cf_str(colon + 1, text.len - used));
    }
    if (!text.len) return;

    CfStr mnemonic = asm_mnemonic(&text);
    if (cf_str_eq(mnemonic, CF_STR_LIT(".arch")) && cf_str_eq(text, CF_STR_LIT("armv8-a"))) {
        if (g_cf.core_count || *offset != g_cf.jit_base_off || g_cf.target_arch == ARCH_X64)
            cf_die(line, "unexpected .arch armv8-a");
        leaf->active = g_cf.target_arch != ARCH_ARM64;
        return;
    }
    if (cf_str_eq(mnemonic, CF_STR_LIT(".text")) && !text.len) return;
    if (cf_str_eq(mnemonic, CF_STR_LIT(".global")) || cf_str_eq(mnemonic, CF_STR_LIT(".globl"))) {
        asm_symbol(text, line)->is_static = false;
        return;
    }
    if (leaf->active) {
        asm_leaf_insn(leaf, mnemonic, text, line);
        return;
    }
    AsmInsn insn = cf_asm_file_insn(g_cf.target_arch, mnemonic, text);
    if (!insn.size) cf_die(line, "unsupported assembly instruction or directive '%.*s'", CF_STR_FMT(mnemonic));
    if (*offset > capacity || insn.size > capacity - *offset) cf_die(line, "assembly code buffer overflow");
    if (CF_DEBUG) cf_debug_pc(*offset, (CfLocation){1, (uint32_t)line});
    for (unsigned i = 0; i < insn.size; i++)
        g_cf.jit_buf[(*offset)++] = (uint8_t)(insn.bits >> (8 * i));
}

/* ============================================================================
 * Standalone x86/x64 assembly (AT&T syntax), two-pass: the generic,
 * section-aware assembler for kernel-style .s files.  Instructions are
 * encoded by cf_x86_asm_encode/cf_x64_asm_encode; this layer adds
 * .macro/.rept textual expansion, operand parsing, sections, symbol
 * and relocation handling.  JIT/link mode concatenates section bases
 * into the slab; object mode writes an ELF32/64 relocatable directly.
 * ============================================================================ */

typedef struct { unsigned char *data; size_t len, cap; } AsmBuf;

static void asmbuf_put(AsmBuf *b, const void *src, size_t n) {
    if (b->len + n > b->cap) {
        size_t nc = b->cap ? b->cap : 4096;
        while (nc < b->len + n) nc *= 2;
        b->data = realloc(b->data, nc);
        if (!b->data) cf_die(0, "out of memory in assembler");
        b->cap = nc;
    }
    memcpy(b->data + b->len, src, n);
    b->len += n;
}
static void asmbuf_byte(AsmBuf *b, unsigned char c) { asmbuf_put(b, &c, 1); }
static void asmbuf_str(AsmBuf *b, const char *s) { asmbuf_put(b, s, strlen(s)); }

static bool asm_digit_char(char c) { return c >= '0' && c <= '9'; }

typedef struct { const IPCore *core; uint32_t offset; int sec; } AsmFileLabel;
static AsmFileLabel s_asm_labels[8192];
static int s_asm_nlabels;
static struct { int num; int sec; uint32_t offset; int seq; bool upd; } s_asm_numlabels[4096];
static int s_asm_stmt_seq; /* statement counter, synced across passes */
static int s_asm_nnumlabels;
typedef struct { char name[64]; int64_t value; char text[64]; bool is_num; } AsmEquate;
static AsmEquate s_asm_equates[4096];
static int s_asm_nequates;

typedef struct { uint32_t patch_off; uint16_t sec; bool resolved; char name[64]; uint8_t kind; int64_t addend; } AsmExtReloc;
static uint32_t s_asm_sec_base[64];
static AsmExtReloc s_asm_ext_relocs[8192];
static int s_asm_ext_count;

/* Patch deferred extern relocations recorded by standalone assembly.
 * Called from cf_link_finalize; returns the unresolved count. */
int cf_asm_patch_extern_relocs(void) {
    int unresolved = 0;
    for (int i = 0; i < s_asm_ext_count; i++) {
        AsmExtReloc *r = &s_asm_ext_relocs[i];
        void *addr = cf_link_lookup(r->name);
        if (!addr) addr = cf_resolve_extern_quiet(r->name);
        if (!addr) { unresolved++; continue; }
        uint32_t abs_off = r->resolved ? r->patch_off : s_asm_sec_base[r->sec] + r->patch_off;
        uint8_t *field = g_cf.jit_buf + abs_off;
        if (r->kind == X86_RELOC_PC16) {
            int64_t disp = (int64_t)((char *)addr - (char *)field - 2) + r->addend;
            if (disp < -32768 || disp > 32767)
                cf_die(0, "16-bit branch to '%s' out of range in standalone assembly", r->name);
            uint16_t uv = (uint16_t)(int16_t)disp;
            memcpy(field, &uv, 2);
        } else if (r->kind == X86_RELOC_PC32 || r->kind == X86_RELOC_PLT32) {
            int32_t disp = (int32_t)((char *)addr - (char *)field - 4) + r->addend;
            memcpy(field, &disp, 4);
        } else if (r->kind == X86_RELOC_PC8) {
            int64_t disp = (int64_t)((char *)addr - (char *)field - 1) + r->addend;
            if (disp < -128 || disp > 127)
                cf_die(0, "8-bit branch to '%s' out of range in standalone assembly", r->name);
            field[0] = (uint8_t)(int8_t)disp;
        } else if (r->kind == X86_RELOC_ABS8) {
            field[0] = (uint8_t)((uintptr_t)addr + (uint64_t)(int64_t)r->addend);
        } else if (r->kind == X86_RELOC_ABS16) {
            uint16_t v = (uint16_t)((uintptr_t)addr + (uint64_t)(int64_t)r->addend);
            memcpy(field, &v, 2);
        } else if (r->kind == X86_RELOC_ABS32) {
            uint32_t v = (uint32_t)((uintptr_t)addr + (uint64_t)(int64_t)r->addend);
            memcpy(field, &v, 4);
        } else if (r->kind == X86_RELOC_ABS64) {
            uint64_t v = (uint64_t)(uintptr_t)addr + (uint64_t)(int64_t)r->addend;
            memcpy(field, &v, 8);
        }
    }
    s_asm_ext_count = 0;
    return unresolved;
}

static bool asm_x86_ident_start(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || c == '.' || c == '$';
}
static bool asm_x86_ident_char(char c) {
    return asm_x86_ident_start(c) || (c >= '0' && c <= '9');
}

static bool asm_parse_cint(CfStr t, int64_t *out) {
    t = asm_trim(t);
    if (!t.len || t.len >= 64) return false;
    char buf[64];
    memcpy(buf, t.ptr, t.len);
    buf[t.len] = '\0';
    for (int i = 0; i < s_asm_nequates; i++)
        if (!strcmp(s_asm_equates[i].name, buf)) {
            if (s_asm_equates[i].is_num) { *out = s_asm_equates[i].value; return true; }
            return false; /* register/text equate: not a number */
        }
    if (buf[0] == '\'') {
        unsigned v = 0;
        size_t i = 1;
        if (buf[i] == '\\' && buf[i + 1]) {
            i++;
            char e = buf[i++];
            v = e == 'n' ? '\n' : e == 't' ? '\t' : e == '0' ? 0 : (unsigned char)e;
        } else if (buf[i]) {
            v = (unsigned char)buf[i++];
        } else return false;
        if (buf[i] != '\'') return false;
        *out = (int64_t)v;
        return true;
    }
    char *end = NULL;
    /* strtoull wraps on overflow (0xffffffff80000000 must become its
     * two's-complement int64 value, not saturate like strtoll) */
    unsigned long long v = strtoull(buf, &end, 0);
    if (end == buf || *end != '\0') return false;
    *out = (int64_t)v;
    return true;
}

static bool asm_parse_sym_expr(CfStr t, CfStr *sym, int64_t *addend) {
    t = asm_trim(t);
    *sym = (CfStr){0};
    *addend = 0;
    if (!t.len) return false;
    const char *p = t.ptr;
    size_t rem = t.len;
    int neg = 0;
    if (rem && (*p == '-' || *p == '+')) { neg = *p == '-'; p++; rem--; }
    if (rem && asm_x86_ident_start(*p) && !asm_digit_char(*p)) {
        const char *st = p;
        while (rem && asm_x86_ident_char(*p)) { p++; rem--; }
        *sym = cf_str_between(st, p);
    } else if (rem && asm_digit_char(*p)) {
        const char *st = p;
        while (rem && asm_digit_char(*p)) { p++; rem--; }
        if (rem && (*p == 'f' || *p == 'b') && rem == 1) {
            *sym = cf_str_between(st, p + 1);
            *addend = 0;
            return true;
        }
        p = st;
    } else {
        return false;
    }
    t = asm_trim(cf_str(p, rem));
    if (t.len) {
        if (t.ptr[0] != '+' && t.ptr[0] != '-') return false;
        int64_t v = 0;
        if (!asm_parse_cint(cf_str(t.ptr + 1, t.len - 1), &v)) return false;
        *addend = t.ptr[0] == '-' ? -v : v;
    }
    if (neg) {
        if (!sym->len) { *addend = -*addend; return true; }
        return false;
    }
    return true;
}

static bool asm_reg_lookup(CfStr name, X86AsmArg *a) {
    for (int i = 0; i < s_asm_nequates; i++) {
        if (strlen(s_asm_equates[i].name) == name.len &&
            !memcmp(s_asm_equates[i].name, name.ptr, name.len)) {
            const char *tx = s_asm_equates[i].text;
            if (tx[0] == '%') return asm_reg_lookup(cf_str_cstr(tx + 1), a);
            return false;
        }
    }
    static const char *const r64[] = {"rax","rcx","rdx","rbx","rsp","rbp","rsi","rdi"};
    static const char *const r32[] = {"eax","ecx","edx","ebx","esp","ebp","esi","edi"};
    static const char *const r16[] = {"ax","cx","dx","bx","sp","bp","si","di"};
    static const char *const r8l[] = {"al","cl","dl","bl","spl","bpl","sil","dil"};
    memset(a, 0, sizeof(*a));
    a->kind = X86A_REG;
    if (name.len >= 2 && name.ptr[0] == 'r' && asm_digit_char(name.ptr[1])) {
        const char *p = name.ptr + 1;
        size_t rem = name.len - 1;
        unsigned num = 0;
        while (rem && asm_digit_char(*p)) { num = num * 10 + (unsigned)(*p++ - '0'); rem--; }
        if (num < 8 || num > 15) return false;
        uint8_t size = 3;
        if (rem == 1 && *p == 'd') size = 0;
        else if (rem == 1 && *p == 'w') size = 2;
        else if (rem == 1 && *p == 'b') size = 1;
        else if (rem != 0) return false;
        a->reg = (uint8_t)num;
        a->size = size;
        return true;
    }
    for (unsigned i = 0; i < 8; i++) {
        if (cf_str_eq(name, cf_str_cstr(r64[i]))) { a->reg = (uint8_t)i; a->size = 3; return true; }
        if (cf_str_eq(name, cf_str_cstr(r32[i]))) { a->reg = (uint8_t)i; a->size = 0; return true; }
        if (cf_str_eq(name, cf_str_cstr(r16[i]))) { a->reg = (uint8_t)i; a->size = 2; return true; }
        if (cf_str_eq(name, cf_str_cstr(r8l[i]))) { a->reg = (uint8_t)i; a->size = 1; return true; }
    }
    {
        static const char *const r8h[] = {"ah", "ch", "dh", "bh"};
        for (unsigned i = 0; i < 4; i++)
            if (cf_str_eq(name, cf_str_cstr(r8h[i]))) { a->reg = (uint8_t)(4 + i); a->size = 1; a->high_byte = true; return true; }
    }
    if (cf_str_eq(name, CF_STR_LIT("rip"))) { a->reg = 5; a->size = 3; return true; }
    if (name.len >= 4 && name.len <= 5 && !memcmp(name.ptr, "xmm", 3)) {
        unsigned num = 0;
        bool ok = true;
        for (size_t i = 3; i < name.len; i++) {
            if (!asm_digit_char(name.ptr[i])) ok = false;
            num = num * 10 + (unsigned)(name.ptr[i] - '0');
        }
        if (ok && num <= 15) { a->xmm = true; a->reg = (uint8_t)num; a->size = 3; return true; }
    }
    if (name.len == 3 && name.ptr[0] == 'c' && name.ptr[1] == 'r' && asm_digit_char(name.ptr[2])) {
        a->cr = true;
        a->crno = (uint8_t)(name.ptr[2] - '0');
        a->reg = a->crno;
        a->size = 3;
        return true;
    }
    if (name.len == 3 && name.ptr[0] == 'd' && name.ptr[1] == 'r' && asm_digit_char(name.ptr[2])) {
        a->dr = true;
        a->drno = (uint8_t)(name.ptr[2] - '0');
        a->reg = a->drno;
        a->size = 3;
        return true;
    }
    {
        static const struct { const char *name; uint8_t seg; } segs[] = {
            {"es", 0x26}, {"cs", 0x2e}, {"ss", 0x36}, {"ds", 0x3e}, {"fs", 0x64}, {"gs", 0x65},
        };
        for (unsigned i = 0; i < sizeof(segs) / sizeof(segs[0]); i++) {
            if (cf_str_eq(name, cf_str_cstr(segs[i].name))) {
                a->reg = (uint8_t)(16u + i);
                a->seg = segs[i].seg;
                a->size = 2;
                return true;
            }
        }
    }
    return false;
}

typedef struct AsmSecTag AsmSec;
static AsmSec *asm_cur_sec(void); /* defined with the section globals below */
static int asm_cur_sec_index(void);

typedef struct {
    int kind;
    int64_t num;
    int sec;
    uint32_t off;
    CfStr sym;
    int64_t add;
    int sec2;      /* pcdiff: section of the subtracted label */
    bool pcdiff;   /* cross-section label difference: PC-relative reloc */
    bool has_label; /* value derives from a label (sym/sec/off/add retained
                       even when folded to kind 0, for pass-stable imm forms) */
    bool has_sub;   /* kind 2 result of `sym - defined_label`: sec2 = its sec */
} AsmExprVal;
static bool asm_eval_expr(CfStr t, void *sec_, int pass, AsmExprVal *out);

static bool asm_parse_x86_operand(CfStr t, CfStr mnemonic, X86AsmArg *a, int line, int pass) {
    memset(a, 0, sizeof(*a));
    t = asm_trim(t);
    if (!t.len) return false;
    if (t.len > 2 && t.ptr[0] == '%') {
        static const struct { const char *name; uint8_t seg; } segs[] = {
            {"es", 0x26}, {"cs", 0x2e}, {"ss", 0x36}, {"ds", 0x3e}, {"fs", 0x64}, {"gs", 0x65},
        };
        for (unsigned i = 0; i < sizeof(segs) / sizeof(segs[0]); i++) {
            CfStr sn = cf_str_cstr(segs[i].name);
            if (t.len > sn.len + 1 && t.ptr[1 + sn.len] == ':' &&
                !memcmp(t.ptr + 1, sn.ptr, sn.len)) {
                a->seg = segs[i].seg;
                t = asm_trim(cf_str(t.ptr + 1 + sn.len + 1, t.len - 1 - sn.len - 1));
                break;
            }
        }
    }
    if (t.ptr[0] == '$') {
        CfStr rest = asm_trim(cf_str(t.ptr + 1, t.len - 1));
        int64_t v = 0;
        CfStr sym;
        int64_t add = 0;
        if (asm_parse_cint(rest, &v)) {
            a->kind = X86A_IMM;
            a->imm64 = v;
            a->imm = (int32_t)v;
            return true;
        }
        if (asm_parse_sym_expr(rest, &sym, &add)) {
            a->kind = X86A_LABEL;
            a->abs_disp = true;
            a->sym = sym;
            a->imm = add;
            return true;
        }
        {
            /* arithmetic immediate: $(3*8), $~((1) << 31), ... */
            AsmSec *sec = asm_cur_sec();
            AsmExprVal ev;
            if (sec && asm_eval_expr(rest, sec, 2, &ev)) {
                if (ev.kind == 0) {
                    a->kind = X86A_IMM;
                    a->imm64 = ev.num;
                    a->imm = (int32_t)ev.num;
                    /* label-derived constant: pass 1 used the symbolic
                     * imm32 form, so force the wide form here too */
                    if (ev.has_label) a->force_disp32 = true;
                    return true;
                }
                if ((ev.kind == 1 || ev.kind == 2) && !ev.pcdiff) {
                    if (!ev.sym.len) {
                        /* bare '.'-derived constant */
                        a->kind = X86A_IMM;
                        a->imm64 = (int64_t)ev.off + ev.add;
                        a->imm = (int32_t)a->imm64;
                        a->force_disp32 = true;
                        return true;
                    }
                    a->kind = X86A_LABEL;
                    a->abs_disp = true;
                    a->sym = ev.sym;
                    a->imm = ev.add;
                    if (ev.has_sub && ev.sec2 == asm_cur_sec_index()) a->pc_disp = true;
                    return true;
                }
            }
        }
        return false;
    }
    if (t.ptr[0] == '*') {
        a->indirect = true;
        t = asm_trim(cf_str(t.ptr + 1, t.len - 1));
        if (!t.len) return false;
    }
    if (t.ptr[0] == '%') {
        return asm_reg_lookup(cf_str(t.ptr + 1, t.len - 1), a);
    }
    {
        /* bare register equate: `copy0` defined via .set copy0, %xmm5 */
        for (int i = 0; i < s_asm_nequates; i++)
            if (strlen(s_asm_equates[i].name) == t.len &&
                !memcmp(s_asm_equates[i].name, t.ptr, t.len) &&
                s_asm_equates[i].text[0] == '%')
                return asm_reg_lookup(t, a);
    }
    const char *lp = memchr(t.ptr, '(', t.len);
    if (!lp) {
        int64_t v = 0;
        CfStr sym;
        int64_t add = 0;
        bool is_branch = cf_str_eq(mnemonic, CF_STR_LIT("jmp")) ||
                         cf_str_eq(mnemonic, CF_STR_LIT("jmpw")) ||
                         cf_str_eq(mnemonic, CF_STR_LIT("jmpl")) ||
                         cf_str_eq(mnemonic, CF_STR_LIT("jmpq")) ||
                         cf_str_eq(mnemonic, CF_STR_LIT("call")) ||
                         cf_str_eq(mnemonic, CF_STR_LIT("callw")) ||
                         cf_str_eq(mnemonic, CF_STR_LIT("calll")) ||
                         cf_str_eq(mnemonic, CF_STR_LIT("callq")) ||
                         (mnemonic.len && mnemonic.ptr[0] == 'j');
        if (asm_parse_sym_expr(t, &sym, &add) && sym.len) {
            if (is_branch && !a->indirect) {
                a->kind = X86A_LABEL;
                a->sym = sym;
                a->imm = add;
                return true;
            }
            a->kind = X86A_MEM;
            a->abs_disp = true;
            a->sym = sym;
            a->imm = add;
            a->has_disp = true;
            return true;
        }
        if (asm_parse_cint(t, &v)) {
            a->kind = X86A_MEM;
            a->abs_disp = true;
            a->imm = (int32_t)v;
            a->imm64 = v;
            a->has_disp = true;
            return true;
        }
        return false;
    }
    {
        /* Parenthesized displacement: `(484+4)(%esi)`, `((gdt) - x)(%ebp)`:
         * if the first paren group is itself followed by a paren group,
         * the second group is the register list. */
        {
            int depth = 0;
            const char *close = NULL;
            for (const char *p = lp; p < t.ptr + t.len; p++) {
                if (*p == '(') depth++;
                else if (*p == ')' && --depth == 0) { close = p; break; }
            }
            if (close) {
                const char *rest = close + 1;
                while (rest < t.ptr + t.len && (*rest == ' ' || *rest == '\t')) rest++;
                if (rest < t.ptr + t.len && *rest == '(') lp = rest;
            }
        }
        const char *rp = memchr(lp, ')', t.len - (size_t)(lp - t.ptr));
        if (!rp || asm_trim(cf_str(rp + 1, t.len - (size_t)(rp + 1 - t.ptr))).len)
            return false;
        CfStr outside = asm_trim(cf_str(t.ptr, (size_t)(lp - t.ptr)));
        CfStr inside = cf_str(lp + 1, (size_t)(rp - lp - 1));
        a->kind = X86A_MEM;
        CfStr parts[3];
        int nparts = 0;
        const char *p = inside.ptr;
        size_t rem = inside.len;
        while (nparts < 3) {
            const char *comma = memchr(p, ',', rem);
            size_t take = comma ? (size_t)(comma - p) : rem;
            parts[nparts++] = asm_trim(cf_str(p, take));
            if (!comma) break;
            p += take + 1;
            rem -= take + 1;
        }
        bool have_base = false, have_index = false;
        bool base_is_rip = false;
        if (nparts >= 1 && parts[0].len) {
            X86AsmArg ba;
            /* bare names allowed for register equates: 0x00(key) with .set key,%rsi */
            CfStr bn = parts[0].ptr[0] == '%'
                ? cf_str(parts[0].ptr + 1, parts[0].len - 1) : parts[0];
            if (!asm_reg_lookup(bn, &ba))
                return false;
            a->reg = ba.reg;
            a->base_size = ba.size;
            have_base = true;
            base_is_rip = ba.reg == 5 && ba.size == 3 && CF_STR_EQ_LIT(parts[0].ptr, parts[0].len, "%rip");
            if (base_is_rip) a->rip_rel = true;
        }
        if (nparts >= 2 && parts[1].len) {
            X86AsmArg ia;
            CfStr in2 = parts[1].ptr[0] == '%'
                ? cf_str(parts[1].ptr + 1, parts[1].len - 1) : parts[1];
            if (!asm_reg_lookup(in2, &ia))
                return false;
            a->idx = ia.reg;
            a->idx_size = ia.size;
            a->has_index = true;
            have_index = true;
        }
        if (nparts >= 3 && parts[2].len) {
            int64_t sv = 0;
            if (!asm_parse_cint(parts[2], &sv) || (sv != 1 && sv != 2 && sv != 4 && sv != 8))
                return false;
            a->scale = (uint8_t)sv;
        }
        if (outside.len && memchr(outside.ptr, '@', outside.len))
            cf_die(line, "unsupported @-relocation operand in standalone assembly (GOT forms not yet supported)");
        CfStr sym;
        int64_t add = 0;
        if (outside.len) {
            int64_t dv = 0;
            if (asm_parse_cint(outside, &dv)) {
                a->imm = (int32_t)dv;
                a->has_disp = true;
            } else if (asm_parse_sym_expr(outside, &sym, &add) && sym.len) {
                a->sym = sym;
                a->imm = add;
                a->has_disp = true;
                a->force_disp32 = true;
                if (base_is_rip) a->rip_rel = true;
                else if (!have_base && !have_index) a->abs_disp = true;
                else if (!have_base) a->no_base = true;
            } else {
                /* displacement expression: ((gdt) - startup_32)(%ebp) from
                 * rva() macro expansions; force disp32 for pass stability */
                AsmSec *sec = asm_cur_sec();
                AsmExprVal ev;
                if (!sec) return false;
                if (asm_eval_expr(outside, sec, 2, &ev)) {
                    if (ev.kind == 0) {
                        a->imm = (int32_t)ev.num;
                        a->has_disp = true;
                        a->force_disp32 = true;
                    } else if (ev.kind == 1 && !ev.sym.len && !ev.pcdiff) {
                        int64_t dv = (int64_t)ev.off + ev.add;
                        if (dv < INT32_MIN || dv > (int64_t)UINT32_MAX) return false;
                        a->imm = (int32_t)dv;
                        a->has_disp = true;
                        a->force_disp32 = true;
                    } else {
                        a->sym = ev.sym;
                        a->imm = ev.add;
                        a->has_disp = true;
                        a->force_disp32 = true;
                        if (ev.pcdiff || (ev.has_sub && ev.sec2 == asm_cur_sec_index()))
                            a->pc_disp = true;
                        if (base_is_rip) a->rip_rel = true;
                        else if (!have_base && !have_index) a->abs_disp = true;
                        else if (!have_base) a->no_base = true;
                    }
                } else {
                    if (pass >= 2) return false;
                    /* pass 1 forward reference: size-only disp32 placeholder */
                    a->imm = 0;
                    a->has_disp = true;
                    a->force_disp32 = true;
                }
            }
        }
        if (!have_base && !have_index && !a->sym.len && !a->has_disp) {
            if (!outside.len) return false;
        }
        if (!have_base && have_index && !a->rip_rel && !a->abs_disp) a->no_base = true;
        return true;
    }
}

static bool asm_x86_parse_operands(CfStr text, CfStr mnemonic, X86AsmArg *args, int *nargs, int line, int pass) {
    *nargs = 0;
    text = asm_trim(text);
    if (!text.len) return true;
    const char *p = text.ptr;
    size_t rem = text.len;
    while (rem) {
        const char *comma = NULL;
        int depth = 0;
        for (size_t i = 0; i < rem; i++) {
            if (p[i] == '(') depth++;
            else if (p[i] == ')') depth--;
            else if (p[i] == ',' && depth == 0) { comma = p + i; break; }
        }
        size_t take = comma ? (size_t)(comma - p) : rem;
        if (*nargs >= 4) return false;
        if (!asm_parse_x86_operand(cf_str(p, take), mnemonic, &args[*nargs], line, pass)) return false;
        (*nargs)++;
        if (!comma) break;
        p += take + 1;
        rem -= take + 1;
    }
    return true;
}

static bool asm_x86_is_numeric_ref(CfStr sym) {
    if (sym.len < 2) return false;
    char d = sym.ptr[sym.len - 1];
    if (d != 'f' && d != 'b') return false;
    for (size_t i = 0; i + 1 < sym.len; i++)
        if (!asm_digit_char(sym.ptr[i])) return false;
    return true;
}

/* ---- sections ---- */
struct AsmSecTag {
    char name[64];
    uint64_t flags;
    uint32_t type;
    AsmBuf data;
    uint32_t maxalign;
    bool nobits;
};
static AsmSec s_asm_secs[64];
static int s_asm_nsecs;
static int s_asm_cursec;
static AsmSec *asm_cur_sec(void) {
    return s_asm_nsecs > 0 ? &s_asm_secs[s_asm_cursec] : NULL;
}
static int asm_cur_sec_index(void) {
    return s_asm_nsecs > 0 ? s_asm_cursec : -1;
}
static int s_asm_sec_stack[64];
static int s_asm_sec_sp;
static int s_asm_prevsec;
static void asm_switch_sec(int id) {
    if (id != s_asm_cursec) {
        s_asm_prevsec = s_asm_cursec;
        s_asm_cursec = id;
    }
}

static int asm_sec_find_or_add(const char *name, uint64_t flags, uint32_t type) {
    for (int i = 0; i < s_asm_nsecs; i++)
        if (!strcmp(s_asm_secs[i].name, name)) return i;
    if (s_asm_nsecs >= 64) cf_die(0, "too many assembly sections");
    AsmSec *s = &s_asm_secs[s_asm_nsecs];
    memset(s, 0, sizeof(*s));
    snprintf(s->name, sizeof(s->name), "%s", name);
    s->flags = flags;
    s->type = type;
    s->maxalign = 1;
    return s_asm_nsecs++;
}

static int asm_file_label_find(CfStr name) {
    for (int i = 0; i < s_asm_nlabels; i++)
        if (cf_str_eq(name, cf_str_cstr(s_asm_labels[i].core->name))) return i;
    return -1;
}

static void asm_file_label_define(const IPCore *core, int sec, uint32_t offset) {
    for (int i = 0; i < s_asm_nlabels; i++)
        if (s_asm_labels[i].core == core) return;
    if (s_asm_nlabels >= (int)(sizeof(s_asm_labels) / sizeof(s_asm_labels[0])))
        cf_die(0, "too many assembly labels");
    s_asm_labels[s_asm_nlabels++] = (AsmFileLabel){core, offset, sec};
}

/* Numeric labels resolve in file order (GAS), across sections: 'f' takes
 * the next definition after the current statement, 'b' the most recent at
 * or before it.  Falls back to the older same-section offset test when no
 * sequence information matches. */
static int32_t asm_resolve_numeric_label(CfStr sym, int sec, uint32_t from_rel,
                                         int *tsec_out, bool *ok) {
    *ok = false;
    if (sym.len < 2) return 0;
    char dir = sym.ptr[sym.len - 1];
    if (dir != 'f' && dir != 'b') return 0;
    int num = 0;
    for (size_t i = 0; i + 1 < sym.len; i++) {
        if (!asm_digit_char(sym.ptr[i])) return 0;
        num = num * 10 + (sym.ptr[i] - '0');
    }
    /* Same-section matches win over cross-section sequence matches: the
     * statement sequence can drift between passes when conditional
     * branches change section state, but same-section neighbors are
     * unambiguous. Cross-section (reboot `1:`) uses sequence order. */
    if (dir == 'f') {
        for (int i = 0; i < s_asm_nnumlabels; i++)
            if (s_asm_numlabels[i].num == num && s_asm_numlabels[i].sec == sec &&
                s_asm_numlabels[i].seq > s_asm_stmt_seq) {
                *ok = true;
                *tsec_out = sec;
                return (int32_t)s_asm_numlabels[i].offset;
            }
        for (int i = 0; i < s_asm_nnumlabels; i++)
            if (s_asm_numlabels[i].num == num && s_asm_numlabels[i].seq > s_asm_stmt_seq) {
                *ok = true;
                *tsec_out = s_asm_numlabels[i].sec;
                return (int32_t)s_asm_numlabels[i].offset;
            }
        for (int i = 0; i < s_asm_nnumlabels; i++)
            if (s_asm_numlabels[i].num == num && s_asm_numlabels[i].sec == sec &&
                s_asm_numlabels[i].offset > from_rel) {
                *ok = true;
                *tsec_out = sec;
                return (int32_t)s_asm_numlabels[i].offset;
            }
    } else {
        for (int i = s_asm_nnumlabels - 1; i >= 0; i--)
            if (s_asm_numlabels[i].num == num && s_asm_numlabels[i].sec == sec &&
                s_asm_numlabels[i].seq <= s_asm_stmt_seq) {
                *ok = true;
                *tsec_out = sec;
                return (int32_t)s_asm_numlabels[i].offset;
            }
        for (int i = s_asm_nnumlabels - 1; i >= 0; i--)
            if (s_asm_numlabels[i].num == num && s_asm_numlabels[i].seq <= s_asm_stmt_seq) {
                *ok = true;
                *tsec_out = s_asm_numlabels[i].sec;
                return (int32_t)s_asm_numlabels[i].offset;
            }
        for (int i = s_asm_nnumlabels - 1; i >= 0; i--)
            if (s_asm_numlabels[i].num == num && s_asm_numlabels[i].sec == sec &&
                s_asm_numlabels[i].offset <= from_rel) {
                *ok = true;
                *tsec_out = sec;
                return (int32_t)s_asm_numlabels[i].offset;
            }
    }
    return 0;
}

/* Object-mode reloc records (per section), consumed by the ELF writer. */
typedef struct {
    int sec;
    uint32_t offset;
    int target_sec;
    uint32_t target_off;
    int extern_id;
    int64_t addend;
    uint8_t kind;
    uint8_t width;
} AsmObjReloc;
static AsmObjReloc s_asm_obj_relocs[8192];
static int s_asm_nobj_relocs;

/* Internal (defined-label) patches deferred until section layout. */
typedef struct { int sec, tsec; uint32_t field, toff; uint8_t kind; int64_t add; } AsmIntPatch;
static AsmIntPatch s_asm_int_patches[8192];
static int s_asm_nint_patches;

/* Deferred defined-label resolution: forward same-section references
 * fold against pass-1 offsets at emission time, but pass-2 layout can
 * shift (short/near branches, .skip padding). Record the label name
 * (or numeric ref + statement seq) and resolve after the pass-2 walk,
 * when label offsets are final. kind: 0 = fold PC disp into section
 * data, 1 = fix s_asm_obj_relocs[idx] target, 2 = fix int patch idx. */
typedef struct {
    int sec; uint32_t field; int idx; int width; int64_t add;
    char name[64]; int seq; int cursec; uint8_t kind;
} AsmDeferred;
static AsmDeferred s_asm_deferred[16384];
static int s_asm_ndeferred;
static void asm_defer(uint8_t kind, int sec, uint32_t field, int idx, int width,
                      int64_t add, CfStr name) {
    if (s_asm_ndeferred >= 16384) cf_die(0, "too many deferred label fixups");
    AsmDeferred *d = &s_asm_deferred[s_asm_ndeferred++];
    memset(d, 0, sizeof(*d));
    d->kind = kind; d->sec = sec; d->field = field; d->idx = idx;
    d->width = width; d->add = add; d->seq = s_asm_stmt_seq; d->cursec = s_asm_cursec;
    size_t n = name.len < 63 ? name.len : 63;
    memcpy(d->name, name.ptr, n);
    d->name[n] = '\0';
}
static void asm_apply_deferred(void) {
    for (int i = 0; i < s_asm_ndeferred; i++) {
        AsmDeferred *d = &s_asm_deferred[i];
        CfStr name = cf_str_cstr(d->name);
        int tsec = -1;
        uint32_t toff = 0;
        bool ok = false;
        if (asm_x86_is_numeric_ref(name)) {
            int save = s_asm_stmt_seq;
            s_asm_stmt_seq = d->seq;
            bool ok2 = false;
            int32_t t = asm_resolve_numeric_label(name, d->cursec, d->field, &tsec, &ok2);
            ok = ok2;
            toff = (uint32_t)t;
            s_asm_stmt_seq = save;
        } else {
            int li = asm_file_label_find(name);
            if (li >= 0) { ok = true; tsec = s_asm_labels[li].sec; toff = s_asm_labels[li].offset; }
        }
        if (!ok) cf_die(0, "deferred label '%s' could not be resolved", d->name);
        if (d->kind == 0) {
            int64_t disp = (int64_t)toff - (int64_t)d->field - d->width + d->add;
            uint8_t *fp = s_asm_secs[d->sec].data.data + d->field;
            if (d->width == 2) {
                if (disp < -32768 || disp > 32767)
                    cf_die(0, "16-bit branch out of range in standalone assembly");
                uint16_t uv = (uint16_t)(int16_t)disp;
                memcpy(fp, &uv, 2);
            } else {
                uint32_t uv = (uint32_t)(int32_t)disp;
                memcpy(fp, &uv, 4);
            }
        } else if (d->kind == 1) {
            s_asm_obj_relocs[d->idx].target_sec = tsec;
            s_asm_obj_relocs[d->idx].target_off = toff;
        } else {
            s_asm_int_patches[d->idx].tsec = tsec;
            s_asm_int_patches[d->idx].toff = toff;
        }
    }
}
int cf_asm_internal_patch(int sec, uint32_t field, int tsec, uint32_t toff, uint8_t kind, int64_t add) {
    if (s_asm_nint_patches >= 8192) cf_die(0, "too many assembly internal patches");
    AsmIntPatch *p = &s_asm_int_patches[s_asm_nint_patches++];
    p->sec = sec; p->tsec = tsec; p->field = field; p->toff = toff; p->kind = kind; p->add = add;
    return 0;
}

/* Register (or find) an extern symbol for an object-mode reloc. */
static int asm_register_extern(CfStr name) {
    if (name.len >= CF_IDENT_SIZE) cf_die(0, "assembly extern name too long");
    for (uint32_t i = 0; i < g_cf.extern_count; i++)
        if (cf_str_eq(cf_str_cstr(g_cf.externs[i].name), name)) return (int)i;
    if (g_cf.extern_count >= MAX_EXTERNS) cf_die(0, "too many assembly externs");
    int id = (int)g_cf.extern_count++;
    ExternFn *ef = &g_cf.externs[id];
    memset(ef, 0, sizeof(*ef));
    cf_str_terminate(ef->name, name);
    ef->ret_type = (CType){.base = TY_VOID};
    return id;
}

static void asm_obj_reloc_add_w(int sec, uint32_t off, CfStr sym, int target_sec,
                                uint32_t target_off, uint8_t kind, int64_t addend, uint8_t width);
static void asm_obj_reloc_add(int sec, uint32_t off, CfStr sym, int target_sec,
                              uint32_t target_off, uint8_t kind, int64_t addend) {
    asm_obj_reloc_add_w(sec, off, sym, target_sec, target_off, kind, addend, 4);
}
static void asm_obj_reloc_add_w(int sec, uint32_t off, CfStr sym, int target_sec,
                                uint32_t target_off, uint8_t kind, int64_t addend, uint8_t width) {
    if (s_asm_nobj_relocs >= 8192) cf_die(0, "too many assembly object relocations");
    AsmObjReloc *r = &s_asm_obj_relocs[s_asm_nobj_relocs++];
    r->sec = sec;
    r->offset = off;
    r->target_sec = target_sec;
    r->target_off = target_off;
    r->kind = kind;
    r->width = width;
    r->addend = addend;
    r->extern_id = target_sec < 0 ? asm_register_extern(sym) : -1;
}

/* ---- textual .macro / .rept expansion ---- */
typedef struct { char **lines; size_t n, cap; } AsmLines;

static void asm_lines_push(AsmLines *ls, const char *text, size_t len) {
    if (ls->n == ls->cap) {
        ls->cap = ls->cap ? ls->cap * 2 : 256;
        ls->lines = realloc(ls->lines, ls->cap * sizeof(char *));
        if (!ls->lines) cf_die(0, "out of memory in assembler");
    }
    char *copy = malloc(len + 1);
    if (!copy) cf_die(0, "out of memory in assembler");
    memcpy(copy, text, len);
    copy[len] = '\0';
    ls->lines[ls->n++] = copy;
}
static void asm_lines_free(AsmLines *ls) {
    for (size_t i = 0; i < ls->n; i++) free(ls->lines[i]);
    free(ls->lines);
    ls->lines = NULL;
    ls->n = ls->cap = 0;
}
static void asm_lines_insert(AsmLines *ls, size_t at, const char *text, size_t len) {
    asm_lines_push(ls, text, len);
    char *last = ls->lines[ls->n - 1];
    memmove(ls->lines + at + 1, ls->lines + at, (ls->n - at - 1) * sizeof(char *));
    ls->lines[at] = last;
}

typedef struct {
    char name[48];
    char params[8][48];
    char defaults[8][64];
    int nparams;
    char **body;
    size_t nbody;
} AsmMacro;
static AsmMacro s_asm_macros[128];
static int s_asm_nmacros;
static unsigned s_asm_macro_counter;

static void asm_macro_subst_line(AsmBuf *out, const char *line, AsmMacro *mac,
                                 char *const *args, int nargs, unsigned counter) {
    for (size_t i = 0; line[i]; i++) {
        if (line[i] != '\\') { asmbuf_byte(out, (unsigned char)line[i]); continue; }
        if (line[i + 1] == '(' && line[i + 2] == ')') { i += 2; continue; } /* \() param terminator */
        if (line[i + 1] == '@') {
            char tmp[24];
            snprintf(tmp, sizeof(tmp), "%u", counter);
            asmbuf_str(out, tmp);
            i++;
            continue;
        }
        if (asm_digit_char(line[i + 1])) {
            int num = line[i + 1] - '0';
            i++;
            const char *a = (num >= 1 && num <= nargs) ? args[num - 1] : "";
            asmbuf_str(out, a);
            continue;
        }
        if (asm_x86_ident_start(line[i + 1])) {
            size_t j = i + 1;
            while (asm_x86_ident_char(line[j])) j++;
            size_t nl = j - (i + 1);
            const char *a = NULL;
            if (mac) {
                for (int p = 0; p < mac->nparams; p++)
                    if (strlen(mac->params[p]) == nl && !memcmp(mac->params[p], line + i + 1, nl)) {
                        a = args[p];
                        break;
                    }
            }
            if (a) asmbuf_str(out, a);
            else asmbuf_put(out, line + i, nl + 1);
            i = j - 1;
            continue;
        }
        asmbuf_byte(out, (unsigned char)line[i]);
    }
}

static void asm_expand_macros(AsmLines *ls) {
    s_asm_nmacros = 0;
    s_asm_macro_counter = 0;
    /* Split physical lines at ';' statement separators (after stripping
     * #-comments) so macro invocations after ';' on the same line - the
     * cpp-expanded __ALTERNATIVE shape - reach the expander. */
    {
        AsmLines split = {0};
        for (size_t i = 0; i < ls->n; i++) {
            const char *line = ls->lines[i];
            size_t len = strlen(line);
            bool in_str = false, in_chr = false;
            size_t piece = 0;
            for (size_t k = 0; k <= len; k++) {
                char c = k < len ? line[k] : ';';
                if (in_str) {
                    if (c == '\\') k++;
                    else if (c == '"') in_str = false;
                    continue;
                }
                if (in_chr) {
                    if (c == '\\') k++;
                    else if (c == '\'') in_chr = false;
                    continue;
                }
                if (c == '#' && k < len) { len = k; c = ';'; }
                else if (c == '"') { in_str = true; continue; }
                else if (c == '\'') { in_chr = true; continue; }
                if (c != ';') continue;
                asm_lines_push(&split, line + piece, k - piece);
                piece = k + 1;
                if (k >= len) break;
            }
            free(ls->lines[i]);
        }
        free(ls->lines);
        *ls = split;
    }
    for (size_t i = 0; i < ls->n; i++) {
        char *line = ls->lines[i];
        CfStr t = asm_trim(cf_str_cstr(line));
        if (!t.len) continue;
        /* Leading label(s) before a macro invocation (`name: MACRO`):
         * match on the statement after the label(s); the label text is
         * re-emitted as its own line when a macro actually expands. */
        char labelbuf[512];
        size_t label_len = 0;
        labelbuf[0] = '\0';
        for (;;) {
            const char *colon = memchr(t.ptr, ':', t.len);
            if (!colon) break;
            const char *q1 = memchr(t.ptr, '"', t.len);
            const char *q2 = memchr(t.ptr, '\'', t.len);
            if ((q1 && q1 < colon) || (q2 && q2 < colon)) break;
            CfStr lname = asm_trim(cf_str_between(t.ptr, colon));
            if (!lname.len) break;
            bool ok = asm_x86_ident_start(lname.ptr[0]) || asm_digit_char(lname.ptr[0]);
            for (size_t k = 0; ok && k < lname.len; k++)
                if (!asm_x86_ident_char(lname.ptr[k]) && lname.ptr[k] != '.') ok = false;
            if (!ok) break;
            {
                size_t ll = (size_t)(colon + 1 - t.ptr);
                if (label_len + ll < sizeof(labelbuf)) {
                    memcpy(labelbuf + label_len, t.ptr, ll);
                    label_len += ll;
                    labelbuf[label_len] = '\0';
                }
            }
            t = asm_trim(cf_str(colon + 1, t.len - (size_t)(colon + 1 - t.ptr)));
            if (!t.len) break;
        }
        /* Parenthesized invocation with spaces inside the parens:
         * NAME(a, b, ...) - whitespace mnemonic extraction would cut
         * it apart, so recognize NAME(...) as a whole when NAME is a
         * known macro. */
        CfStr mn = {0};
        {
            size_t idl = 0;
            while (idl < t.len && (asm_x86_ident_char(t.ptr[idl]) || t.ptr[idl] == '.')) idl++;
            if (idl > 0 && idl < t.len && t.ptr[idl] == '(') {
                CfStr nm = cf_str_between(t.ptr, t.ptr + idl);
                bool known = false;
                for (int k = 0; k < s_asm_nmacros; k++)
                    if (cf_str_eq(nm, cf_str_cstr(s_asm_macros[k].name))) { known = true; break; }
                if (known) {
                    int depth = 0;
                    const char *close = NULL;
                    bool in_str = false;
                    for (size_t k = idl; k < t.len; k++) {
                        char c = t.ptr[k];
                        if (in_str) {
                            if (c == '\\') k++;
                            else if (c == '"') in_str = false;
                            continue;
                        }
                        if (c == '"') { in_str = true; continue; }
                        if (c == '(') depth++;
                        else if (c == ')' && --depth == 0) { close = t.ptr + k; break; }
                    }
                    if (close) {
                        AsmBuf nb = {0};
                        asmbuf_put(&nb, t.ptr + idl + 1, (size_t)(close - (t.ptr + idl + 1)));
                        CfStr tail = cf_str(close + 1, t.len - (size_t)(close + 1 - t.ptr));
                        if (asm_trim(tail).len) { asmbuf_byte(&nb, ' '); asmbuf_put(&nb, tail.ptr, tail.len); }
                        asmbuf_byte(&nb, 0);
                        t = cf_str((const char *)nb.data, nb.len - 1);
                        mn = nm;
                    }
                }
            }
        }
        if (!mn.len) mn = asm_mnemonic(&t);
        /* quoted macro name ("ZAP_GS" from a quoted ALTERNATIVE arg) */
        if (mn.len >= 2 && mn.ptr[0] == '"' && mn.ptr[mn.len - 1] == '"')
            mn = cf_str(mn.ptr + 1, mn.len - 2);
        {
            /* parenthesized invocation form: NAME(arg1,arg2) */
            const char *lp = memchr(mn.ptr, '(', mn.len);
            if (lp && lp > mn.ptr) {
                int depth = 0;
                const char *close = NULL;
                for (const char *p = lp; p < mn.ptr + mn.len; p++) {
                    if (*p == '(') depth++;
                    else if (*p == ')' && --depth == 0) { close = p; break; }
                }
                if (close) {
                    AsmBuf nb = {0};
                    asmbuf_put(&nb, lp + 1, (size_t)(close - (lp + 1)));
                    CfStr tail = cf_str(close + 1, mn.len - (size_t)(close + 1 - mn.ptr));
                    if (asm_trim(tail).len) { asmbuf_byte(&nb, ' '); asmbuf_put(&nb, tail.ptr, tail.len); }
                    if (t.len) { asmbuf_byte(&nb, ' '); asmbuf_put(&nb, t.ptr, t.len); }
                    asmbuf_byte(&nb, 0);
                    t = cf_str((const char *)nb.data, nb.len - 1);
                    mn = cf_str_between(mn.ptr, lp);
                }
            }
        }
        if (cf_str_eq(mn, CF_STR_LIT(".macro"))) {
            CfStr rest = asm_trim(t);
            CfStr name = asm_mnemonic(&rest);
            if (s_asm_nmacros >= 128) cf_die(0, "too many assembly macros");
            AsmMacro *m = &s_asm_macros[s_asm_nmacros];
            memset(m, 0, sizeof(*m));
            size_t nn = name.len < 47 ? name.len : 47;
            memcpy(m->name, name.ptr, nn);
            m->name[nn] = '\0';
            const char *p = rest.ptr;
            size_t rem = rest.len;
            while (rem && m->nparams < 8) {
                while (rem && (*p == ' ' || *p == '\t' || *p == ',')) { p++; rem--; }
                if (!rem) break;
                const char *delim = NULL;
                {
                    /* depth/quote-aware: defaults like ((1 << 0) << 16) | x
                     * contain spaces inside parens */
                    int depth = 0;
                    bool in_str = false;
                    for (size_t q = 0; q < rem; q++) {
                        char c = p[q];
                        if (in_str) {
                            if (c == '\\') q++;
                            else if (c == '"') in_str = false;
                            continue;
                        }
                        if (c == '"') { in_str = true; continue; }
                        if (c == '(' || c == '[' || c == '{') { depth++; continue; }
                        if ((c == ')' || c == ']' || c == '}') && depth > 0) { depth--; continue; }
                        if (!depth && (c == ' ' || c == '\t' || c == ',')) { delim = p + q; break; }
                    }
                }
                size_t take = delim ? (size_t)(delim - p) : rem;
                CfStr one = asm_trim(cf_str(p, take));
                const char *eq = memchr(one.ptr, '=', one.len);
                CfStr dflt = (CfStr){0};
                if (eq) {
                    dflt = asm_trim(cf_str(eq + 1, one.len - (size_t)(eq + 1 - one.ptr)));
                    one.len = (size_t)(eq - one.ptr);
                }
                one = asm_trim(one);
                /* GAS param modifiers: name:req (required) - strip suffix */
                {
                    const char *colon = memchr(one.ptr, ':', one.len);
                    if (colon) one.len = (size_t)(colon - one.ptr);
                    one = asm_trim(one);
                }
                size_t pn = one.len < 47 ? one.len : 47;
                memcpy(m->params[m->nparams], one.ptr, pn);
                m->params[m->nparams][pn] = '\0';
                size_t dn = dflt.len < 63 ? dflt.len : 63;
                memcpy(m->defaults[m->nparams], dflt.ptr, dn);
                m->defaults[m->nparams][dn] = '\0';
                m->nparams++;
                if (!delim) break;
                p += take + 1;
                rem -= take + 1;
            }
            s_asm_nmacros++;
            size_t body_cap = 0;
            size_t macro_start = i;
            while (i + 1 < ls->n) {
                i++;
                CfStr bt = asm_trim(cf_str_cstr(ls->lines[i]));
                CfStr bm = asm_mnemonic(&bt);
                if (cf_str_eq(bm, CF_STR_LIT(".endm"))) break;
                if (m->nbody == body_cap) {
                    body_cap = body_cap ? body_cap * 2 : 32;
                    m->body = realloc(m->body, body_cap * sizeof(char *));
                    if (!m->body) cf_die(0, "out of memory in assembler");
                }
                m->body[m->nbody++] = ls->lines[i];
                ls->lines[i] = NULL;
            }
            if (i >= ls->n) cf_die(0, "unterminated '.macro'");
            size_t end = i;
            for (size_t d = macro_start; d <= end; d++) free(ls->lines[d]);
            memmove(ls->lines + macro_start, ls->lines + end + 1,
                    (ls->n - end - 1) * sizeof(char *));
            ls->n -= (end - macro_start + 1);
            i = macro_start - 1;
            continue;
        }
        if (cf_str_eq(mn, CF_STR_LIT(".rept"))) {
            int64_t count = 0;
            if (!asm_parse_cint(t, &count)) {
                /* parenthesized arithmetic count: .rept (0xeb - 0x20) */
                static AsmSec dummy_sec;
                AsmExprVal ev;
                if (asm_eval_expr(t, &dummy_sec, 2, &ev) && ev.kind == 0)
                    count = ev.num;
            }
            if (count < 0 || count > 100000)
                cf_die(0, "unsupported '.rept' count");
            int depth = 1;
            size_t j = i + 1;
            for (; j < ls->n; j++) {
                CfStr bt = asm_trim(cf_str_cstr(ls->lines[j]));
                CfStr bm = asm_mnemonic(&bt);
                if (cf_str_eq(bm, CF_STR_LIT(".rept"))) depth++;
                else if (cf_str_eq(bm, CF_STR_LIT(".endr")) && --depth == 0) break;
            }
            if (j >= ls->n) cf_die(0, "unterminated '.rept'");
            size_t body_n = j - (i + 1);
            AsmLines block = {0};
            for (size_t b = 0; b < body_n; b++)
                asm_lines_push(&block, ls->lines[i + 1 + b], strlen(ls->lines[i + 1 + b]));
            for (size_t d = i; d <= j; d++) free(ls->lines[d]);
            memmove(ls->lines + i, ls->lines + j + 1, (ls->n - j - 1) * sizeof(char *));
            ls->n -= (j - i + 1);
            for (int64_t iter = count - 1; iter >= 0; iter--) {
                for (size_t b = body_n; b-- > 0;) {
                    AsmBuf subst = {0};
                    asm_macro_subst_line(&subst, block.lines[b], NULL, NULL, 0, (unsigned)iter);
                    asmbuf_byte(&subst, 0);
                    asm_lines_insert(ls, i, (const char *)subst.data, subst.len - 1);
                    free(subst.data);
                }
            }
            asm_lines_free(&block);
            if (label_len)
                asm_lines_insert(ls, i, labelbuf, label_len);
            i--; /* loop increment revisits the first inserted line */
            continue;
        }
        AsmMacro *mac = NULL;
        for (int k = 0; k < s_asm_nmacros; k++)
            if (cf_str_eq(mn, cf_str_cstr(s_asm_macros[k].name))) { mac = &s_asm_macros[k]; break; }
        if (!mac) continue;
        char *argvals[8] = {0};
        int nargs = mac->nparams;
        for (int a = 0; a < nargs; a++) {
            size_t dl = strlen(mac->defaults[a]);
            argvals[a] = malloc(dl + 1);
            if (!argvals[a]) cf_die(0, "out of memory in assembler");
            memcpy(argvals[a], mac->defaults[a], dl + 1);
        }
        {
            int positional = 0;
            CfStr rest = asm_trim(t);
            /* Normalize `name=value name2=value2` (mixed comma/space
             * named arguments from nested macro expansions) by turning
             * whitespace before a named assignment at depth 0 into a
             * comma separator. */
            AsmBuf norm = {0};
            {
                int depth = 0;
                bool in_str = false;
                for (size_t k = 0; k < rest.len; k++) {
                    char c = rest.ptr[k];
                    if (in_str) {
                        asmbuf_byte(&norm, (unsigned char)c);
                        if (c == '\\' && k + 1 < rest.len) asmbuf_byte(&norm, (unsigned char)rest.ptr[++k]);
                        else if (c == '"') in_str = false;
                        continue;
                    }
                    if (c == '"') { in_str = true; asmbuf_byte(&norm, (unsigned char)c); continue; }
                    if (c == '(' || c == '[' || c == '{') depth++;
                    else if ((c == ')' || c == ']' || c == '}') && depth > 0) depth--;
                    if (depth == 0 && (c == ' ' || c == '\t')) {
                        size_t q = k;
                        while (q < rest.len && (rest.ptr[q] == ' ' || rest.ptr[q] == '\t')) q++;
                        bool named = false;
                        if (q < rest.len && asm_x86_ident_start(rest.ptr[q])) {
                            size_t e = q;
                            while (e < rest.len && asm_x86_ident_char(rest.ptr[e])) e++;
                            named = e < rest.len && rest.ptr[e] == '=';
                        }
                        if (named && norm.len && norm.data[norm.len - 1] != ',') {
                            asmbuf_byte(&norm, ',');
                            k = q - 1;
                            continue;
                        }
                    }
                    asmbuf_byte(&norm, (unsigned char)c);
                }
            }
            asmbuf_byte(&norm, 0);
            rest = asm_trim(cf_str((const char *)norm.data, norm.len - 1));
            const char *p = rest.ptr;
            size_t rem = rest.len;
            while (rem && positional < 8) {
                const char *delim = NULL;
                {
                    /* delimiter scan respecting quoted strings and paren depth */
                    int depth = 0;
                    bool in_str = false;
                    for (size_t q = 0; q < rem; q++) {
                        char c = p[q];
                        if (in_str) {
                            if (c == '\\') q++;
                            else if (c == '"') in_str = false;
                            continue;
                        }
                        if (c == '"') { in_str = true; continue; }
                        if (c == '(' || c == '[' || c == '{') { depth++; continue; }
                        if ((c == ')' || c == ']' || c == '}') && depth > 0) { depth--; continue; }
                        if (depth) continue;
                        /* GAS separates macro arguments by commas or
                         * whitespace alike (quotes protect both) */
                        if (c == ',' || c == ' ' || c == '\t') { delim = p + q; break; }
                    }
                }
                size_t take = delim ? (size_t)(delim - p) : rem;
                CfStr one = asm_trim(cf_str(p, take));
                /* named argument name=value binds by parameter name */
                int slot = positional;
                const char *eq = memchr(one.ptr, '=', one.len);
                CfStr value = one;
                if (eq) {
                    CfStr nm = asm_trim(cf_str_between(one.ptr, eq));
                    for (int a = 0; a < mac->nparams; a++)
                        if (strlen(mac->params[a]) == nm.len &&
                            !memcmp(mac->params[a], nm.ptr, nm.len)) {
                            slot = a;
                            value = asm_trim(cf_str(eq + 1,
                                                    one.len - (size_t)(eq + 1 - one.ptr)));
                            break;
                        }
                }
                /* Quotes are kept in the captured argument (they protect
                 * spaces/commas through nested expansions); the walker
                 * strips them when the substituted text becomes a final
                 * statement. */
                if (slot < mac->nparams || mac->nparams == 0) {
                    char *copy = malloc(value.len + 1);
                    if (!copy) cf_die(0, "out of memory in assembler");
                    memcpy(copy, value.ptr, value.len);
                    copy[value.len] = '\0';
                    free(argvals[slot]);
                    argvals[slot] = copy;
                    if (mac->nparams == 0 && slot + 1 > nargs) nargs = slot + 1;
                }
                positional++;
                if (!delim) break;
                p += take + 1;
                rem -= take + 1;
                while (rem && (*p == ' ' || *p == '\t')) { p++; rem--; }
            }
        }
        unsigned counter = s_asm_macro_counter++;
        size_t at = i;
        free(ls->lines[i]);
        memmove(ls->lines + i, ls->lines + i + 1, (ls->n - i - 1) * sizeof(char *));
        ls->n--;
        for (size_t b = mac->nbody; b-- > 0;) {
            AsmBuf subst = {0};
            asm_macro_subst_line(&subst, mac->body[b], mac, argvals, nargs, counter);
            asmbuf_byte(&subst, 0);
            asm_lines_insert(ls, at, (const char *)subst.data, subst.len - 1);
            free(subst.data);
        }
        for (int a = 0; a < nargs; a++) free(argvals[a]);
        if (label_len)
            asm_lines_insert(ls, at, labelbuf, label_len);
        i = at - 1;
    }
    for (int k = 0; k < s_asm_nmacros; k++) {
        for (size_t b = 0; b < s_asm_macros[k].nbody; b++) free(s_asm_macros[k].body[b]);
        free(s_asm_macros[k].body);
        s_asm_macros[k].body = NULL;
        s_asm_macros[k].nbody = 0;
    }
}

/* ---- section-aware walker ---- */
typedef struct {
    int mode; /* 0 = 32-bit, 1 = 64-bit, 2 = .code16 */
    int pass;
    bool link;
    bool object_mode;
    uint8_t pending_prefix; /* bare lock/rep word awaiting its instruction */
    /* conditional assembly (.if/.elseif/.else/.endif) state */
    int cond_sp;
    bool cond_parent[32];
    bool cond_taken[32];
    bool cond_active[32];
} AsmX86Ctx;

static bool asm_ctx_active(AsmX86Ctx *ctx) {
    return ctx->cond_sp == 0 || ctx->cond_active[ctx->cond_sp - 1];
}

/* ---- data/immediate expression evaluator ----
 * Values: kind 0 = number, 1 = defined label (sec+off+add),
 * 2 = extern symbol (sym+add).  Only plain arithmetic combines. */
typedef struct {
    const char *p;
    const char *end;
    AsmSec *sec;
    int pass;
    bool ok;
} AsmExprParser;

static AsmExprVal asm_expr_or(AsmExprParser *ps);
static AsmExprVal asm_expr_logor(AsmExprParser *ps);

static void asm_expr_skip(AsmExprParser *ps) {
    while (ps->p < ps->end && (*ps->p == ' ' || *ps->p == '\t')) ps->p++;
}

static AsmExprVal asm_expr_fail(AsmExprParser *ps) {
    ps->ok = false;
    return (AsmExprVal){0};
}

static AsmExprVal asm_expr_primary(AsmExprParser *ps) {
    asm_expr_skip(ps);
    AsmExprVal r;
    memset(&r, 0, sizeof(r));
    if (ps->p >= ps->end) return asm_expr_fail(ps);
    char c = *ps->p;
    if (c == '(') {
        ps->p++;
        r = asm_expr_logor(ps);
        asm_expr_skip(ps);
        if (ps->p >= ps->end || *ps->p != ')') return asm_expr_fail(ps);
        ps->p++;
        return r;
    }
    if (c == '.' && (ps->p + 1 >= ps->end ||
                     !(asm_x86_ident_char(ps->p[1]) || ps->p[1] == '.'))) {
        /* bare '.' is the location counter as a same-section label value
         * (so `sym - .` becomes a PC-relative difference); '.Lfoo' labels */
        ps->p++;
        r.kind = 1;
        r.has_label = true;
        r.sec = (ps->sec >= s_asm_secs && ps->sec < s_asm_secs + 64)
            ? (int)(ps->sec - s_asm_secs) : s_asm_cursec;
        r.off = (uint32_t)ps->sec->data.len;
        return r;
    }
    if (c == '%') {
        /* register name as a number (GAS .if register comparisons) */
        ps->p++;
        const char *st = ps->p;
        while (ps->p < ps->end && (asm_x86_ident_char(*ps->p) || *ps->p == '.')) ps->p++;
        if (ps->p == st) return asm_expr_fail(ps);
        X86AsmArg ra;
        if (!asm_reg_lookup(cf_str_between(st, ps->p), &ra)) return asm_expr_fail(ps);
        r.kind = 0;
        r.num = ra.reg;
        return r;
    }
    if (c == '\'') {
        const char *st = ps->p;
        ps->p++;
        if (ps->p < ps->end && *ps->p == '\\') ps->p += 2;
        else if (ps->p < ps->end) ps->p++;
        if (ps->p >= ps->end || *ps->p != '\'') return asm_expr_fail(ps);
        ps->p++;
        int64_t v = 0;
        if (!asm_parse_cint(cf_str_between(st, ps->p), &v)) return asm_expr_fail(ps);
        r.kind = 0;
        r.num = v;
        return r;
    }
    {
        const char *st = ps->p;
        while (ps->p < ps->end && (asm_x86_ident_char(*ps->p) || *ps->p == '.')) ps->p++;
        if (ps->p == st) return asm_expr_fail(ps);
        CfStr tok = cf_str_between(st, ps->p);
        int64_t v = 0;
        if (asm_parse_cint(tok, &v)) {
            r.kind = 0;
            r.num = v;
            return r;
        }
        if (asm_x86_is_numeric_ref(tok)) {
            r.kind = 1;
            r.has_label = true;
            r.sec = s_asm_cursec;
            r.sym = tok;
            if (ps->pass == 2) {
                bool ok = false;
                int tsec = s_asm_cursec;
                int32_t t = asm_resolve_numeric_label(tok, s_asm_cursec,
                                                       (uint32_t)ps->sec->data.len, &tsec, &ok);
                if (!ok) return asm_expr_fail(ps);
                r.sec = tsec;
                r.off = (uint32_t)t;
            }
            return r;
        }
        int li = asm_file_label_find(tok);
        if (li >= 0) {
            r.kind = 1;
            r.has_label = true;
            r.sec = s_asm_labels[li].sec;
            r.off = s_asm_labels[li].offset;
            r.sym = tok;
            return r;
        }
        r.kind = 2;
        r.has_label = true;
        r.sym = tok;
        return r;
    }
}

static AsmExprVal asm_expr_unary(AsmExprParser *ps) {
    asm_expr_skip(ps);
    if (ps->p < ps->end && (*ps->p == '-' || *ps->p == '~' || *ps->p == '!')) {
        char op = *ps->p++;
        AsmExprVal r = asm_expr_unary(ps);
        if (!ps->ok || r.kind != 0) return asm_expr_fail(ps);
        r.num = op == '-' ? -r.num : op == '~' ? ~r.num : !r.num;
        return r;
    }
    return asm_expr_primary(ps);
}

static AsmExprVal asm_expr_combine(AsmExprParser *ps, AsmExprVal l, AsmExprVal r, char op) {
    AsmExprVal out;
    memset(&out, 0, sizeof(out));
    if (l.kind == 0 && r.kind == 0) {
        out.kind = 0;
        out.has_label = l.has_label || r.has_label;
        out.sym = l.has_label ? l.sym : r.sym;
        if (op == '/' || op == '%') {
            if (r.num == 0) return asm_expr_fail(ps);
            if (l.num == INT64_MIN && r.num == -1)
                out.num = op == '/' ? INT64_MIN : 0;
            else
                out.num = op == '/' ? l.num / r.num : l.num % r.num;
        } else if (op == 'L' || op == 'R') {
            if (r.num < 0 || r.num >= 64) return asm_expr_fail(ps);
            out.num = op == 'L' ? (int64_t)((uint64_t)l.num << (unsigned)r.num)
                                : (int64_t)((uint64_t)l.num >> (unsigned)r.num);
        } else {
            out.num = op == '+' ? (int64_t)((uint64_t)l.num + (uint64_t)r.num)
                    : op == '-' ? (int64_t)((uint64_t)l.num - (uint64_t)r.num)
                    : op == '*' ? (int64_t)((uint64_t)l.num * (uint64_t)r.num)
                    : op == '|' ? (l.num | r.num)
                    : op == '&' ? (l.num & r.num)
                    : (l.num ^ r.num);
        }
        return out;
    }
    if (op == '+' || op == '-') {
        int sign = op == '-' ? -1 : 1;
        if (l.kind != 0 && r.kind == 0) {
            out = l;
            out.add += (int64_t)sign * r.num;
            return out;
        }
        if (l.kind == 0 && r.kind != 0 && op == '+') {
            out = r;
            out.add += l.num;
            return out;
        }
        if (l.kind == 1 && r.kind == 1 && op == '-' && l.sec == r.sec) {
            out.kind = 0;
            out.has_label = true;
            out.num = ((int64_t)l.off + l.add) - ((int64_t)r.off + r.add);
            return out;
        }
        if (l.kind == 2 && r.kind == 1 && op == '-' && !r.pcdiff) {
            /* forward extern minus defined label (pass 1 of `_end - start`):
             * symbolic form, length-stable against the pass-2 fold */
            out.kind = 2;
            out.has_label = true;
            out.has_sub = true;
            out.sec2 = r.sec;
            out.sym = l.sym;
            out.add = l.add - ((int64_t)r.off + r.add);
            return out;
        }
        if (l.kind == 1 && r.kind == 1 && op == '-' && !l.pcdiff && !r.pcdiff) {
            /* cross-section difference: PC-relative reloc materialization
             * (valid when the subtracted label is in the field's section,
             * enforced by the data-directive consumer) */
            out = l;
            out.add = l.add - ((int64_t)r.off + r.add);
            out.sec2 = r.sec;
            out.pcdiff = true;
            return out;
        }
    }
    return asm_expr_fail(ps);
}

static AsmExprVal asm_expr_mul(AsmExprParser *ps) {
    AsmExprVal l = asm_expr_unary(ps);
    for (;;) {
        asm_expr_skip(ps);
        if (ps->p >= ps->end || (*ps->p != '*' && *ps->p != '/' && *ps->p != '%')) break;
        if (ps->p[0] == '/' && ps->p + 1 < ps->end && ps->p[1] == '*') break;
        char op = *ps->p++;
        AsmExprVal r = asm_expr_unary(ps);
        if (!ps->ok) return l;
        l = asm_expr_combine(ps, l, r, op);
    }
    return l;
}

static AsmExprVal asm_expr_add(AsmExprParser *ps) {
    AsmExprVal l = asm_expr_mul(ps);
    for (;;) {
        asm_expr_skip(ps);
        if (ps->p >= ps->end || (*ps->p != '+' && *ps->p != '-')) break;
        char op = *ps->p++;
        AsmExprVal r = asm_expr_mul(ps);
        if (!ps->ok) return l;
        l = asm_expr_combine(ps, l, r, op);
    }
    return l;
}

static AsmExprVal asm_expr_shift(AsmExprParser *ps) {
    AsmExprVal l = asm_expr_add(ps);
    for (;;) {
        asm_expr_skip(ps);
        if (ps->p + 1 >= ps->end || (ps->p[0] != '<' && ps->p[0] != '>') ||
            ps->p[1] != ps->p[0]) break;
        char op = ps->p[0] == '<' ? 'L' : 'R';
        ps->p += 2;
        AsmExprVal r = asm_expr_add(ps);
        if (!ps->ok) return l;
        l = asm_expr_combine(ps, l, r, op);
    }
    return l;
}

static AsmExprVal asm_expr_relational(AsmExprParser *ps) {
    AsmExprVal l = asm_expr_shift(ps);
    for (;;) {
        asm_expr_skip(ps);
        if (ps->p >= ps->end) break;
        char op = 0;
        int oplen = 0;
        if (ps->p[0] == '<' && ps->p + 1 < ps->end && ps->p[1] == '=') { op = 'l'; oplen = 2; }
        else if (ps->p[0] == '>' && ps->p + 1 < ps->end && ps->p[1] == '=') { op = 'g'; oplen = 2; }
        else if (ps->p[0] == '<' && !(ps->p + 1 < ps->end && ps->p[1] == '<')) { op = 'L'; oplen = 1; }
        else if (ps->p[0] == '>' && !(ps->p + 1 < ps->end && ps->p[1] == '>')) { op = 'G'; oplen = 1; }
        else break;
        ps->p += oplen;
        AsmExprVal r = asm_expr_shift(ps);
        if (!ps->ok) return l;
        if (l.kind != 0 || r.kind != 0) return asm_expr_fail(ps);
        AsmExprVal out;
        memset(&out, 0, sizeof(out));
        out.has_label = l.has_label || r.has_label;
        /* GAS relational operators yield -1/0 (all-bits), not 1/0: the
         * ALTERNATIVE padding idiom `-((diff > 0) * diff)` relies on it */
        out.num = (op == 'l' ? l.num <= r.num : op == 'g' ? l.num >= r.num
                 : op == 'L' ? l.num < r.num : l.num > r.num) ? -1 : 0;
        l = out;
    }
    return l;
}

static AsmExprVal asm_expr_equality(AsmExprParser *ps) {
    AsmExprVal l = asm_expr_relational(ps);
    for (;;) {
        asm_expr_skip(ps);
        if (ps->p + 1 >= ps->end) break;
        bool eq;
        if (ps->p[0] == '=' && ps->p[1] == '=') eq = true;
        else if (ps->p[0] == '!' && ps->p[1] == '=') eq = false;
        else break;
        ps->p += 2;
        AsmExprVal r = asm_expr_relational(ps);
        if (!ps->ok) return l;
        if (l.kind != 0 || r.kind != 0) return asm_expr_fail(ps);
        AsmExprVal out;
        memset(&out, 0, sizeof(out));
        out.has_label = l.has_label || r.has_label;
        out.num = (eq ? (l.num == r.num) : (l.num != r.num)) ? -1 : 0; /* GAS: -1/0 */
        l = out;
    }
    return l;
}

static AsmExprVal asm_expr_and(AsmExprParser *ps) {
    AsmExprVal l = asm_expr_equality(ps);
    for (;;) {
        asm_expr_skip(ps);
        if (ps->p >= ps->end || *ps->p != '&' || (ps->p + 1 < ps->end && ps->p[1] == '&')) break;
        ps->p++;
        AsmExprVal r = asm_expr_equality(ps);
        if (!ps->ok) return l;
        l = asm_expr_combine(ps, l, r, '&');
    }
    return l;
}

static AsmExprVal asm_expr_xor(AsmExprParser *ps) {
    AsmExprVal l = asm_expr_and(ps);
    for (;;) {
        asm_expr_skip(ps);
        if (ps->p >= ps->end || *ps->p != '^') break;
        ps->p++;
        AsmExprVal r = asm_expr_and(ps);
        if (!ps->ok) return l;
        l = asm_expr_combine(ps, l, r, '^');
    }
    return l;
}

static AsmExprVal asm_expr_or(AsmExprParser *ps) {
    AsmExprVal l = asm_expr_xor(ps);
    for (;;) {
        asm_expr_skip(ps);
        if (ps->p >= ps->end || *ps->p != '|' || (ps->p + 1 < ps->end && ps->p[1] == '|')) break;
        ps->p++;
        AsmExprVal r = asm_expr_xor(ps);
        if (!ps->ok) return l;
        l = asm_expr_combine(ps, l, r, '|');
    }
    return l;
}

static AsmExprVal asm_expr_logand(AsmExprParser *ps) {
    AsmExprVal l = asm_expr_or(ps);
    for (;;) {
        asm_expr_skip(ps);
        if (ps->p + 1 >= ps->end || ps->p[0] != '&' || ps->p[1] != '&') break;
        ps->p += 2;
        AsmExprVal r = asm_expr_or(ps);
        if (!ps->ok) return l;
        if (l.kind != 0 || r.kind != 0) return asm_expr_fail(ps);
        AsmExprVal out;
        memset(&out, 0, sizeof(out));
        out.has_label = l.has_label || r.has_label;
        out.num = (l.num != 0) && (r.num != 0);
        l = out;
    }
    return l;
}

static AsmExprVal asm_expr_logor(AsmExprParser *ps) {
    AsmExprVal l = asm_expr_logand(ps);
    for (;;) {
        asm_expr_skip(ps);
        if (ps->p + 1 >= ps->end || ps->p[0] != '|' || ps->p[1] != '|') break;
        ps->p += 2;
        AsmExprVal r = asm_expr_logand(ps);
        if (!ps->ok) return l;
        if (l.kind != 0 || r.kind != 0) return asm_expr_fail(ps);
        AsmExprVal out;
        memset(&out, 0, sizeof(out));
        out.has_label = l.has_label || r.has_label;
        out.num = (l.num != 0) || (r.num != 0);
        l = out;
    }
    return l;
}

static bool asm_eval_expr(CfStr t, void *sec_, int pass, AsmExprVal *out) {
    AsmSec *sec = (AsmSec *)sec_;
    AsmExprParser ps = {.p = t.ptr, .end = t.ptr + t.len, .sec = sec, .pass = pass, .ok = true};
    AsmExprVal r = asm_expr_logor(&ps);
    asm_expr_skip(&ps);
    if (!ps.ok || ps.p != ps.end) return false;
    *out = r;
    return true;
}

static void asm_x86_dispatch_piece(CfStr piece, AsmX86Ctx *ctx, int line);
static void asm_x86_statement(CfStr text, AsmX86Ctx *ctx, int line) {
    s_asm_stmt_seq++;
    AsmSec *sec = &s_asm_secs[s_asm_cursec];
    for (;;) {
        const char *colon = memchr(text.ptr, ':', text.len);
        if (!colon) break;
        CfStr name = asm_trim(cf_str_between(text.ptr, colon));
        if (!name.len) break;
        bool bad = false;
        for (size_t i = 0; i < name.len; i++)
            if (name.ptr[i] == ' ' || name.ptr[i] == '\t' || name.ptr[i] == '(' || name.ptr[i] == '%')
                bad = true;
        if (bad) break;
        bool all_digit = true;
        for (size_t i = 0; i < name.len; i++)
            if (!asm_digit_char(name.ptr[i])) all_digit = false;
        if (all_digit) {
            int num = 0;
            for (size_t i = 0; i < name.len; i++)
                num = num * 10 + (name.ptr[i] - '0');
            if (ctx->pass == 1 && s_asm_nnumlabels < 4096) {
                s_asm_numlabels[s_asm_nnumlabels].num = num;
                s_asm_numlabels[s_asm_nnumlabels].sec = s_asm_cursec;
                s_asm_numlabels[s_asm_nnumlabels].offset = (uint32_t)sec->data.len;
                s_asm_numlabels[s_asm_nnumlabels].seq = s_asm_stmt_seq;
                s_asm_nnumlabels++;
            } else if (ctx->pass == 2 && !getenv("CF_NO_NUMUPD")) {
                /* Replay in definition order: refresh the offset recorded
                 * in pass 1, which can be stale when a forward-dependent
                 * .skip/.org between labels changed size in pass 2
                 * (the ALTERNATIVE padding pattern 742b-740b). Match by
                 * per-number FIFO so pass-to-pass conditional drift in
                 * other numeric labels does not misalign the replay. */
                for (int i = 0; i < s_asm_nnumlabels; i++) {
                    if (s_asm_numlabels[i].num == num && !s_asm_numlabels[i].upd) {
                        s_asm_numlabels[i].sec = s_asm_cursec;
                        s_asm_numlabels[i].offset = (uint32_t)sec->data.len;
                        s_asm_numlabels[i].seq = s_asm_stmt_seq;
                        s_asm_numlabels[i].upd = true;
                        break;
                    }
                }
            }
        } else {
            IPCore *core = asm_symbol(name, line);
            core->is_defined = true;
            if (ctx->pass == 1) asm_file_label_define(core, s_asm_cursec, (uint32_t)sec->data.len);
            else if (ctx->pass == 2 && !getenv("CF_NO_NUMUPD")) {
                /* Refresh the pass-1 offset with the pass-2 layout (see
                 * the numeric-label replay above asm_defer). */
                int li = asm_file_label_find(cf_str_cstr(core->name));
                if (li >= 0) {
                    s_asm_labels[li].sec = s_asm_cursec;
                    s_asm_labels[li].offset = (uint32_t)sec->data.len;
                }
            }
            core->jit_offset = core->body_offset = ctx->pass == 2
                ? s_asm_sec_base[s_asm_cursec] + (uint32_t)sec->data.len
                : (uint32_t)sec->data.len;
        }
        text = asm_trim(cf_str(colon + 1, text.len - (size_t)(colon + 1 - text.ptr)));
        if (!text.len) return;
    }
    if (!text.len) return;
    /* empty macro argument written as "" is a no-op statement */
    if (cf_str_eq(asm_trim(text), CF_STR_LIT("\"\""))) return;


    {
        /* assignment: `name = expr`, `name=expr`, `. = expr` (before the
         * whitespace-based mnemonic split, which cannot see `name=expr`) */
        CfStr tt = asm_trim(text);
        size_t i = 0;
        bool lhs_dot = false;
        if (tt.len && tt.ptr[0] == '.' &&
            !(tt.len > 1 && (asm_x86_ident_start(tt.ptr[1]) || tt.ptr[1] == '.'))) {
            lhs_dot = true;
            i = 1;
        } else if (tt.len && (asm_x86_ident_start(tt.ptr[0]) || asm_digit_char(tt.ptr[0]))) {
            while (i < tt.len && (asm_x86_ident_char(tt.ptr[i]) || tt.ptr[i] == '.')) i++;
        }
        if (i) {
            size_t j = i;
            while (j < tt.len && (tt.ptr[j] == ' ' || tt.ptr[j] == '\t')) j++;
            if (j < tt.len && tt.ptr[j] == '=' && !(j + 1 < tt.len && tt.ptr[j + 1] == '=')) {
                CfStr nm = cf_str_between(tt.ptr, tt.ptr + i);
                CfStr val = asm_trim(cf_str(tt.ptr + j + 1, tt.len - (j + 1)));
                int64_t v = 0;
                int is_num = asm_parse_cint(val, &v);
                if (!is_num) {
                    AsmExprVal ev;
                    if (asm_eval_expr(val, sec, ctx->pass, &ev) && ev.kind == 0) {
                        v = ev.num;
                        is_num = 1;
                    }
                }
                if (lhs_dot) {
                    if (!is_num || v < 0 || (uint64_t)v < sec->data.len)
                        cf_die(line, "unsupported location assignment in standalone assembly");
                    uint32_t pad = (uint32_t)v - (uint32_t)sec->data.len;
                    if (ctx->pass == 2) {
                        for (uint32_t k = 0; k < pad; k++) asmbuf_byte(&sec->data, 0);
                    } else sec->data.len += pad;
                    return;
                }
                AsmEquate *e = NULL;
                for (int k = 0; k < s_asm_nequates; k++)
                    if (strlen(s_asm_equates[k].name) == nm.len &&
                        !memcmp(s_asm_equates[k].name, nm.ptr, nm.len)) { e = &s_asm_equates[k]; break; }
                if (!e) {
                    if (s_asm_nequates >= 4096) cf_die(line, "too many assembly equates");
                    e = &s_asm_equates[s_asm_nequates++];
                    memset(e, 0, sizeof(*e));
                    size_t n = nm.len < 63 ? nm.len : 63;
                    memcpy(e->name, nm.ptr, n);
                    e->name[n] = '\0';
                }
                e->value = v;
                e->is_num = is_num != 0;
                {
                    size_t tn = val.len < 63 ? val.len : 63;
                    memcpy(e->text, val.ptr, tn);
                    e->text[tn] = '\0';
                }
                return;
            }
        }
    }
    CfStr mnemonic = asm_mnemonic(&text);
    if (!mnemonic.len) return;
    /* conditional assembly directives */
    if (cf_str_eq(mnemonic, CF_STR_LIT(".if")) || cf_str_eq(mnemonic, CF_STR_LIT(".ifdef")) ||
        cf_str_eq(mnemonic, CF_STR_LIT(".ifndef")) || cf_str_eq(mnemonic, CF_STR_LIT(".elseif")) ||
        cf_str_eq(mnemonic, CF_STR_LIT(".ifc")) || cf_str_eq(mnemonic, CF_STR_LIT(".ifnc")) ||
        cf_str_eq(mnemonic, CF_STR_LIT(".else")) || cf_str_eq(mnemonic, CF_STR_LIT(".endif"))) {
        if (cf_str_eq(mnemonic, CF_STR_LIT(".endif"))) {
            if (ctx->cond_sp <= 0) cf_die(line, "unbalanced '.endif' in standalone assembly");
            ctx->cond_sp--;
            return;
        }
        if (cf_str_eq(mnemonic, CF_STR_LIT(".else"))) {
            if (ctx->cond_sp <= 0) cf_die(line, "unbalanced '.else' in standalone assembly");
            int t = ctx->cond_sp - 1;
            ctx->cond_active[t] = ctx->cond_parent[t] && !ctx->cond_taken[t];
            ctx->cond_taken[t] = true;
            return;
        }
        bool cond;
        if (cf_str_eq(mnemonic, CF_STR_LIT(".ifdef")) || cf_str_eq(mnemonic, CF_STR_LIT(".ifndef"))) {
            CfStr nm = asm_trim(text);
            bool def = asm_file_label_find(nm) >= 0;
            if (!def) {
                for (int i = 0; i < s_asm_nequates; i++)
                    if (strlen(s_asm_equates[i].name) == nm.len &&
                        !memcmp(s_asm_equates[i].name, nm.ptr, nm.len)) def = true;
            }
            cond = cf_str_eq(mnemonic, CF_STR_LIT(".ifdef")) ? def : !def;
        } else if (cf_str_eq(mnemonic, CF_STR_LIT(".ifc")) || cf_str_eq(mnemonic, CF_STR_LIT(".ifnc"))) {
            /* string comparison: .ifc a,b / .ifnc a,b (trimmed, literal) */
            CfStr tt = asm_trim(text);
            const char *comma = memchr(tt.ptr, ',', tt.len);
            if (!comma) cf_die(line, "unsupported string conditional form");
            CfStr la = asm_trim(cf_str_between(tt.ptr, comma));
            CfStr ra = asm_trim(cf_str(comma + 1, tt.len - (size_t)(comma + 1 - tt.ptr)));
            bool eq = la.len == ra.len && !memcmp(la.ptr, ra.ptr, la.len);
            cond = cf_str_eq(mnemonic, CF_STR_LIT(".ifc")) ? eq : !eq;
        } else {
            AsmExprVal ev;
            if (!asm_eval_expr(text, sec, ctx->pass, &ev))
                cf_die(line, "unsupported conditional assembly expression");
            if (ev.kind == 0) cond = ev.num != 0;
            else if (ev.kind == 1 && ev.sec == s_asm_cursec && !ev.pcdiff)
                cond = ((int64_t)ev.off + ev.add) != 0;
            else cf_die(line, "unsupported conditional assembly expression");
        }
        if (cf_str_eq(mnemonic, CF_STR_LIT(".elseif"))) {
            if (ctx->cond_sp <= 0) cf_die(line, "unbalanced '.elseif' in standalone assembly");
            int t = ctx->cond_sp - 1;
            ctx->cond_active[t] = ctx->cond_parent[t] && !ctx->cond_taken[t] && cond;
            if (ctx->cond_active[t]) ctx->cond_taken[t] = true;
            return;
        }
        if (ctx->cond_sp >= 32) cf_die(line, "conditional assembly nesting too deep");
        bool parent = asm_ctx_active(ctx);
        int t = ctx->cond_sp++;
        ctx->cond_parent[t] = parent;
        ctx->cond_taken[t] = ctx->cond_parent[t] && cond;
        ctx->cond_active[t] = ctx->cond_parent[t] && cond;
        return;
    }
    if (!asm_ctx_active(ctx)) return;
    {
        /* bare prefix word (`rep; movsl`, or prefix on its own line):
         * remember it for the next instruction statement */
        uint8_t pfx = 0;
        if (cf_str_eq(mnemonic, CF_STR_LIT("lock"))) pfx = 0xF0;
        else if (cf_str_eq(mnemonic, CF_STR_LIT("rep")) ||
                 cf_str_eq(mnemonic, CF_STR_LIT("repe")) ||
                 cf_str_eq(mnemonic, CF_STR_LIT("repz"))) pfx = 0xF3;
        else if (cf_str_eq(mnemonic, CF_STR_LIT("repne")) ||
                 cf_str_eq(mnemonic, CF_STR_LIT("repnz"))) pfx = 0xF2;
        if (pfx && !asm_trim(text).len) {
            ctx->pending_prefix = pfx;
            return;
        }
    }
    if (mnemonic.ptr[0] == '.') {
        if (cf_str_eq(mnemonic, CF_STR_LIT(".text"))) {
            asm_switch_sec(asm_sec_find_or_add(".text", 6, 1));
            return;
        }
        if (cf_str_eq(mnemonic, CF_STR_LIT(".data"))) {
            asm_switch_sec(asm_sec_find_or_add(".data", 3, 1));
            return;
        }
        if (cf_str_eq(mnemonic, CF_STR_LIT(".rodata"))) {
            asm_switch_sec(asm_sec_find_or_add(".rodata", 2, 1));
            return;
        }
        if (cf_str_eq(mnemonic, CF_STR_LIT(".bss"))) {
            int id = asm_sec_find_or_add(".bss", 3, 8);
            s_asm_secs[id].nobits = true;
            asm_switch_sec(id);
            return;
        }
        if (cf_str_eq(mnemonic, CF_STR_LIT(".previous"))) {
            /* swap with the section current before the last section
             * change; the pushsection stack is untouched */
            int t = s_asm_prevsec;
            s_asm_prevsec = s_asm_cursec;
            s_asm_cursec = t;
            return;
        }
        if (cf_str_eq(mnemonic, CF_STR_LIT(".pushsection"))) {
            if (s_asm_sec_sp >= 64) cf_die(line, "'.pushsection' stack overflow");
            s_asm_sec_stack[s_asm_sec_sp++] = s_asm_cursec;
            CfStr rest2 = asm_trim(text);
            const char *comma2 = memchr(rest2.ptr, ',', rest2.len);
            CfStr nm2 = asm_trim(comma2 ? cf_str_between(rest2.ptr, comma2)
                                        : cf_str(rest2.ptr, rest2.len));
            if (nm2.len >= 2 && nm2.ptr[0] == '"') {
                const char *close = memchr(nm2.ptr + 1, '"', nm2.len - 1);
                if (!close) cf_die(line, "unterminated '.pushsection' name");
                nm2 = cf_str_between(nm2.ptr + 1, close);
            }
            char nb2[64];
            size_t nn2 = nm2.len < 63 ? nm2.len : 63;
            memcpy(nb2, nm2.ptr, nn2);
            nb2[nn2] = '\0';
            uint64_t fl2 = 0;
            uint32_t ty2 = 1;
            if (comma2) {
                CfStr fl = asm_trim(cf_str(comma2 + 1, rest2.len - (size_t)(comma2 + 1 - rest2.ptr)));
                const char *at = memchr(fl.ptr, '@', fl.len);
                CfStr fpart = at ? cf_str_between(fl.ptr, at) : fl;
                for (size_t i = 0; i < fpart.len; i++) {
                    if (fpart.ptr[i] == 'a') fl2 |= 2;
                    else if (fpart.ptr[i] == 'w') fl2 |= 1;
                    else if (fpart.ptr[i] == 'x') fl2 |= 4;
                }
                if (at) {
                    CfStr tp = asm_trim(cf_str(at + 1, fl.len - (size_t)(at + 1 - fl.ptr)));
                    if (cf_str_eq(tp, CF_STR_LIT("nobits"))) ty2 = 8;
                    else if (cf_str_eq(tp, CF_STR_LIT("note"))) ty2 = 7;
                }
            }
            int id2 = asm_sec_find_or_add(nb2, fl2, ty2);
            if (ty2 == 8) s_asm_secs[id2].nobits = true;
            asm_switch_sec(id2);
            return;
        }
        if (cf_str_eq(mnemonic, CF_STR_LIT(".popsection"))) {
            if (s_asm_sec_sp <= 0) cf_die(line, "unbalanced '.popsection' in standalone assembly");
            s_asm_prevsec = s_asm_cursec;
            s_asm_cursec = s_asm_sec_stack[--s_asm_sec_sp];
            return;
        }
        if (cf_str_eq(mnemonic, CF_STR_LIT(".section"))) {
            CfStr rest = asm_trim(text);
            const char *comma = memchr(rest.ptr, ',', rest.len);
            CfStr nm = asm_trim(comma ? cf_str_between(rest.ptr, comma)
                                      : cf_str(rest.ptr, rest.len));
            if (nm.len >= 2 && nm.ptr[0] == '"') {
                const char *close = memchr(nm.ptr + 1, '"', nm.len - 1);
                if (!close) cf_die(line, "unterminated '.section' name");
                nm = cf_str_between(nm.ptr + 1, close);
            }
            char namebuf[64];
            size_t nn = nm.len < 63 ? nm.len : 63;
            memcpy(namebuf, nm.ptr, nn);
            namebuf[nn] = '\0';
            uint64_t flags = 0;
            uint32_t typ = 1;
            if (comma) {
                CfStr fl = asm_trim(cf_str(comma + 1, rest.len - (size_t)(comma + 1 - rest.ptr)));
                const char *at = memchr(fl.ptr, '@', fl.len);
                CfStr fpart = at ? cf_str_between(fl.ptr, at) : fl;
                for (size_t i = 0; i < fpart.len; i++) {
                    if (fpart.ptr[i] == 'a') flags |= 2;
                    else if (fpart.ptr[i] == 'w') flags |= 1;
                    else if (fpart.ptr[i] == 'x') flags |= 4;
                }
                if (at) {
                    CfStr tp = asm_trim(cf_str(at + 1, fl.len - (size_t)(at + 1 - fl.ptr)));
                    if (cf_str_eq(tp, CF_STR_LIT("nobits"))) typ = 8;
                    else if (cf_str_eq(tp, CF_STR_LIT("note"))) typ = 7;
                }
            }
            int id = asm_sec_find_or_add(namebuf, flags, typ);
            if (typ == 8) s_asm_secs[id].nobits = true;
            asm_switch_sec(id);
            return;
        }
        if (cf_str_eq(mnemonic, CF_STR_LIT(".code64"))) { ctx->mode = 1; return; }
        if (cf_str_eq(mnemonic, CF_STR_LIT(".code32"))) { ctx->mode = 0; return; }
        if (cf_str_eq(mnemonic, CF_STR_LIT(".code16"))) { ctx->mode = 2; return; }
        if (cf_str_eq(mnemonic, CF_STR_LIT(".globl")) || cf_str_eq(mnemonic, CF_STR_LIT(".global"))) {
            asm_symbol(text, line)->is_static = false;
            return;
        }
        if (cf_str_eq(mnemonic, CF_STR_LIT(".local"))) {
            asm_symbol(text, line)->is_static = true;
            return;
        }
        if (cf_str_eq(mnemonic, CF_STR_LIT(".weak"))) {
            IPCore *c = asm_symbol(text, line);
            c->weak = true;
            c->is_static = false;
            return;
        }
        if (cf_str_eq(mnemonic, CF_STR_LIT(".hidden"))) {
            asm_symbol(text, line)->visibility = VIS_HIDDEN;
            return;
        }
        if (cf_str_eq(mnemonic, CF_STR_LIT(".intel_syntax")))
            cf_die(line, "Intel syntax is unsupported in standalone assembly");
        if (cf_str_eq(mnemonic, CF_STR_LIT(".type")) || cf_str_eq(mnemonic, CF_STR_LIT(".size")) ||
            cf_str_eq(mnemonic, CF_STR_LIT(".ltorg")))
            return;
        if (cf_str_eq(mnemonic, CF_STR_LIT(".equ")) || cf_str_eq(mnemonic, CF_STR_LIT(".set"))) {
            const char *comma = memchr(text.ptr, ',', text.len);
            if (!comma) cf_die(line, "unsupported '%.*s' form", CF_STR_FMT(mnemonic));
            CfStr nm = asm_trim(cf_str_between(text.ptr, comma));
            CfStr val = asm_trim(cf_str(comma + 1, text.len - (size_t)(comma + 1 - text.ptr)));
            int64_t v = 0;
            bool is_num = false;
            AsmExprVal ev;
            if (asm_eval_expr(val, sec, ctx->pass, &ev) && ev.kind == 0) {
                v = ev.num;
                is_num = true;
            } else if (asm_parse_cint(val, &v)) {
                is_num = true;
            }
            AsmEquate *e = NULL;
            for (int ei = 0; ei < s_asm_nequates; ei++) {
                if (strlen(s_asm_equates[ei].name) == nm.len &&
                    !memcmp(s_asm_equates[ei].name, nm.ptr, nm.len)) {
                    e = &s_asm_equates[ei];
                    break;
                }
            }
            if (!e) {
                if (s_asm_nequates >= 4096) cf_die(line, "too many assembly equates");
                e = &s_asm_equates[s_asm_nequates++];
            }
            memset(e, 0, sizeof(*e));
            size_t n = nm.len < 63 ? nm.len : 63;
            memcpy(e->name, nm.ptr, n);
            e->name[n] = '\0';
            e->value = v;
            e->is_num = is_num;
            {
                size_t tn = val.len < 63 ? val.len : 63;
                memcpy(e->text, val.ptr, tn);
                e->text[tn] = '\0';
            }
            if (!is_num) asm_symbol(nm, line); /* alias target core for the writer */
            return;
        }
        if (cf_str_eq(mnemonic, CF_STR_LIT(".p2align")) || cf_str_eq(mnemonic, CF_STR_LIT(".align")) ||
            cf_str_eq(mnemonic, CF_STR_LIT(".balign"))) {
            int64_t av = 0;
            int64_t fillv = -1, maxskip = -1;
            unsigned char padb = (sec->flags & 4) ? 0x90 : 0;
            {
                CfStr rest = text;
                for (int part = 0; part < 3 && rest.len; part++) {
                    const char *comma = memchr(rest.ptr, ',', rest.len);
                    CfStr one = asm_trim(comma ? cf_str_between(rest.ptr, comma)
                                               : cf_str(rest.ptr, rest.len));
                    int64_t v = 0;
                    if (one.len && !asm_parse_cint(one, &v)) {
                        AsmExprVal ev;
                        if (!asm_eval_expr(one, sec, ctx->pass, &ev) || ev.kind != 0)
                            cf_die(line, "unsupported '%.*s' argument", CF_STR_FMT(mnemonic));
                        v = ev.num;
                    }
                    if (part == 0) {
                        av = v;
                        if (av < 0 || av > 65536)
                            cf_die(line, "unsupported '%.*s' argument", CF_STR_FMT(mnemonic));
                    } else if (part == 1) fillv = v;
                    else maxskip = v;
                    if (!comma) break;
                    rest = cf_str(comma + 1, rest.len - (size_t)(comma + 1 - rest.ptr));
                }
            }
            if (fillv >= 0) padb = (unsigned char)fillv;
            /* .p2align takes a power-of-two exponent; .align/.balign take
             * a byte boundary directly (x86 GAS semantics). */
            uint32_t boundary = cf_str_eq(mnemonic, CF_STR_LIT(".p2align"))
                ? (av >= 31 ? 0 : (1u << (unsigned)av)) : (uint32_t)av;
            if (boundary == 0) boundary = 1;
            if (boundary > sec->maxalign) sec->maxalign = boundary;
            uint32_t pad = (boundary - ((uint32_t)sec->data.len & (boundary - 1))) & (boundary - 1);
            if (maxskip >= 0 && (int64_t)pad > maxskip) pad = 0;
            if (ctx->pass == 2) {
                for (uint32_t i = 0; i < pad; i++) asmbuf_byte(&sec->data, padb);
            } else sec->data.len += pad;
            return;
        }
        if (cf_str_eq(mnemonic, CF_STR_LIT(".org"))) {
            int64_t v = 0;
            if (!asm_parse_cint(text, &v)) {
                AsmExprVal ev;
                if (!asm_eval_expr(text, sec, ctx->pass, &ev))
                    cf_die(line, "unsupported '.org' argument");
                if (ev.kind == 0) v = ev.num;
                else if (ev.kind == 1 && ev.sec == s_asm_cursec && !ev.pcdiff)
                    v = (int64_t)ev.off + ev.add;
                else cf_die(line, "unsupported '.org' argument");
            }
            if (v < 0)
                cf_die(line, "unsupported '.org' argument");
            if ((uint64_t)v < sec->data.len)
                cf_die(line, "'.org' moves backwards in standalone assembly");
            uint32_t pad = (uint32_t)v - (uint32_t)sec->data.len;
            if (ctx->pass == 2) {
                for (uint32_t i = 0; i < pad; i++) asmbuf_byte(&sec->data, 0);
            } else sec->data.len += pad;
            return;
        }
        if (cf_str_eq(mnemonic, CF_STR_LIT(".comm"))) {
            CfStr rest = text;
            CfStr parts[3];
            int nparts = 0;
            while (rest.len && nparts < 3) {
                const char *comma = memchr(rest.ptr, ',', rest.len);
                CfStr one = asm_trim(comma ? cf_str_between(rest.ptr, comma)
                                           : cf_str(rest.ptr, rest.len));
                parts[nparts++] = one;
                if (!comma) break;
                rest = cf_str(comma + 1, rest.len - (size_t)(comma + 1 - rest.ptr));
            }
            int64_t sz = 0;
            if (nparts < 2 || !asm_parse_cint(parts[1], &sz) || sz < 0)
                cf_die(line, "unsupported '.comm' form");
            int bid = asm_sec_find_or_add(".bss", 3, 8);
            s_asm_secs[bid].nobits = true;
            if (ctx->pass == 1) {
                IPCore *core = asm_symbol(parts[0], line);
                asm_file_label_define(core, bid, (uint32_t)s_asm_secs[bid].data.len);
                core->is_defined = true;
                core->is_static = false;
            }
            s_asm_secs[bid].data.len += (size_t)sz;
            if (nparts >= 3) {
                int64_t al = 0;
                if (asm_parse_cint(parts[2], &al) && al > 0 && (uint32_t)al > s_asm_secs[bid].maxalign)
                    s_asm_secs[bid].maxalign = (uint32_t)al;
            }
            return;
        }
        if (cf_str_eq(mnemonic, CF_STR_LIT(".fill")) || cf_str_eq(mnemonic, CF_STR_LIT(".zero")) ||
            cf_str_eq(mnemonic, CF_STR_LIT(".skip")) || cf_str_eq(mnemonic, CF_STR_LIT(".space"))) {
            int64_t parts[3] = {0, 1, 0};
            int nparts = 0;
            CfStr rest = text;
            while (rest.len && nparts < 3) {
                const char *comma = memchr(rest.ptr, ',', rest.len);
                CfStr one = asm_trim(comma ? cf_str_between(rest.ptr, comma)
                                           : cf_str(rest.ptr, rest.len));
                if (!asm_parse_cint(one, &parts[nparts])) {
                    AsmExprVal ev;
                    /* pass-2 evaluation even in pass 1: backward labels and
                     * '.' are already known, forward ones defer to pass 2 */
                    if (asm_eval_expr(one, sec, 2, &ev) && ev.kind == 0) {
                        parts[nparts] = ev.num;
                    } else if (asm_eval_expr(one, sec, 2, &ev) && ev.kind == 1 &&
                               ev.sec == s_asm_cursec && !ev.pcdiff) {
                        parts[nparts] = (int64_t)ev.off + ev.add;
                    } else if (ctx->pass == 1) {
                        parts[nparts] = 0;
                    } else cf_die(line, "unsupported '%.*s' argument", CF_STR_FMT(mnemonic));
                }
                nparts++;
                if (!comma) break;
                rest = cf_str(comma + 1, rest.len - (size_t)(comma + 1 - rest.ptr));
            }
            /* .fill repeat [,size [,fill]]; .skip/.space count [,fill]:
             * remap the skip form's fill from parts[1] to parts[2] */
            {
                bool is_fill = cf_str_eq(mnemonic, CF_STR_LIT(".fill"));
                bool is_skip = cf_str_eq(mnemonic, CF_STR_LIT(".skip")) ||
                               cf_str_eq(mnemonic, CF_STR_LIT(".space"));
                if (is_skip && nparts >= 2) { parts[2] = parts[1]; parts[1] = 1; }
                else if (!is_fill || nparts < 2) parts[1] = 1;
                if (!is_fill && !is_skip) parts[2] = 0;
            }
            /* GAS ignores negative repeat counts */
            int64_t total_signed = parts[0] * parts[1];
            uint64_t total = total_signed < 0 ? 0 : (uint64_t)total_signed;
            if (ctx->pass == 2) {
                for (uint64_t i = 0; i < total; i++)
                    asmbuf_byte(&sec->data, (unsigned char)parts[2]);
            } else sec->data.len += (size_t)total;
            return;
        }
        if (cf_str_eq(mnemonic, CF_STR_LIT(".byte")) || cf_str_eq(mnemonic, CF_STR_LIT(".word")) ||
            cf_str_eq(mnemonic, CF_STR_LIT(".short")) || cf_str_eq(mnemonic, CF_STR_LIT(".long")) ||
            cf_str_eq(mnemonic, CF_STR_LIT(".quad")) || cf_str_eq(mnemonic, CF_STR_LIT(".int")) ||
            cf_str_eq(mnemonic, CF_STR_LIT(".octa")) ||
            cf_str_eq(mnemonic, CF_STR_LIT(".4byte")) || cf_str_eq(mnemonic, CF_STR_LIT(".2byte")) ||
            cf_str_eq(mnemonic, CF_STR_LIT(".1byte")) || cf_str_eq(mnemonic, CF_STR_LIT(".8byte")) ||
            cf_str_eq(mnemonic, CF_STR_LIT(".ascii")) || cf_str_eq(mnemonic, CF_STR_LIT(".asciz")) ||
            cf_str_eq(mnemonic, CF_STR_LIT(".string")) || cf_str_eq(mnemonic, CF_STR_LIT(".incbin"))) {
            int width = (cf_str_eq(mnemonic, CF_STR_LIT(".byte")) || cf_str_eq(mnemonic, CF_STR_LIT(".1byte"))) ? 1
                      : (cf_str_eq(mnemonic, CF_STR_LIT(".word")) || cf_str_eq(mnemonic, CF_STR_LIT(".short")) ||
                         cf_str_eq(mnemonic, CF_STR_LIT(".2byte"))) ? 2
                      : (cf_str_eq(mnemonic, CF_STR_LIT(".long")) || cf_str_eq(mnemonic, CF_STR_LIT(".int")) ||
                         cf_str_eq(mnemonic, CF_STR_LIT(".4byte"))) ? 4
                      : cf_str_eq(mnemonic, CF_STR_LIT(".8byte")) ? 8
                      : cf_str_eq(mnemonic, CF_STR_LIT(".quad")) ? 8
                      : cf_str_eq(mnemonic, CF_STR_LIT(".octa")) ? 16 : 0;
            if (cf_str_eq(mnemonic, CF_STR_LIT(".incbin"))) {
                CfStr pth = asm_trim(text);
                if (pth.len < 2 || pth.ptr[0] != '"')
                    cf_die(line, "unsupported '.incbin' form");
                const char *close = memchr(pth.ptr + 1, '"', pth.len - 1);
                if (!close) cf_die(line, "unterminated '.incbin' path");
                char pathbuf[512];
                size_t n = (size_t)(close - (pth.ptr + 1));
                if (n >= sizeof(pathbuf)) cf_die(line, ".incbin path too long");
                memcpy(pathbuf, pth.ptr + 1, n);
                pathbuf[n] = '\0';
                FILE *f = fopen(pathbuf, "rb");
                if (!f) cf_die(line, "cannot open '.incbin' file '%s'", pathbuf);
                if (ctx->pass == 2) {
                    unsigned char chunk[8192];
                    size_t rd;
                    while ((rd = fread(chunk, 1, sizeof(chunk), f)) > 0)
                        asmbuf_put(&sec->data, chunk, rd);
                    if (ferror(f)) cf_die(line, "cannot read '.incbin' file '%s'", pathbuf);
                } else {
                    if (fseek(f, 0, SEEK_END) != 0) cf_die(line, "cannot size '.incbin' file '%s'", pathbuf);
                    sec->data.len += (size_t)ftell(f);
                }
                fclose(f);
                return;
            }
            if (width == 0) {
                CfStr rest = text;
                while (rest.len) {
                    rest = asm_trim(rest);
                    if (!rest.len) break;
                    if (rest.ptr[0] != '"') cf_die(line, "unsupported string directive argument");
                    unsigned char sb_bytes[4096];
                    size_t sb_len = 0;
                    size_t i = 1;
                    bool closed = false;
                    while (i < rest.len) {
                        char c = rest.ptr[i++];
                        if (c == '"') { closed = true; break; }
                        unsigned char v;
                        if (c == '\\' && i < rest.len) {
                            char e = rest.ptr[i++];
                            if (e == 'n') v = '\n';
                            else if (e == 't') v = '\t';
                            else if (e == 'r') v = '\r';
                            else if (e >= '0' && e <= '7') {
                                v = (unsigned char)(e - '0');
                                for (int k = 0; k < 2 && i < rest.len &&
                                     rest.ptr[i] >= '0' && rest.ptr[i] <= '7'; k++)
                                    v = (unsigned char)(v * 8 + (rest.ptr[i++] - '0'));
                            } else if (e == 'x') {
                                v = 0;
                                while (i < rest.len && isxdigit((unsigned char)rest.ptr[i])) {
                                    char h = rest.ptr[i++];
                                    v = (unsigned char)(v * 16 + (h <= '9' ? h - '0'
                                                                     : (h | 32) - 'a' + 10));
                                }
                            } else v = (unsigned char)e;
                        } else v = (unsigned char)c;
                        if (sb_len >= sizeof(sb_bytes)) cf_die(line, "string literal too long in assembly directive");
                        sb_bytes[sb_len++] = v;
                    }
                    if (!closed) cf_die(line, "unterminated string literal");
                    bool nul = cf_str_eq(mnemonic, CF_STR_LIT(".asciz")) ||
                               cf_str_eq(mnemonic, CF_STR_LIT(".string"));
                    if (ctx->pass == 2) {
                        asmbuf_put(&sec->data, sb_bytes, sb_len);
                        if (nul) asmbuf_byte(&sec->data, 0);
                    } else sec->data.len += sb_len + (nul ? 1 : 0);
                    rest = asm_trim(cf_str(rest.ptr + i, rest.len - i));
                    if (!rest.len) break;
                    if (rest.ptr[0] != ',') cf_die(line, "expected ',' between string literals");
                    rest = cf_str(rest.ptr + 1, rest.len - 1);
                }
                return;
            }
            {
                CfStr rest = text;
                while (rest.len) {
                    const char *comma = memchr(rest.ptr, ',', rest.len);
                    CfStr one = asm_trim(comma ? cf_str_between(rest.ptr, comma)
                                               : cf_str(rest.ptr, rest.len));
                    int64_t v = 0;
                    uint64_t v128_lo = 0, v128_hi = 0;
                    CfStr sym;
                    int64_t add = 0;
                    bool have_sym = false;
                    bool ev_pcdiff = false;
                    int ev_sec2 = -1;
                    if (width == 16 && one.len > 2 && one.len <= 34 &&
                        one.ptr[0] == '0' && (one.ptr[1] == 'x' || one.ptr[1] == 'X')) {
                        uint64_t lo = 0, hi = 0;
                        bool ok128 = true;
                        for (size_t i = 2; i < one.len; i++) {
                            char h = one.ptr[i];
                            if (!isxdigit((unsigned char)h)) { ok128 = false; break; }
                            unsigned nib = (unsigned)(h <= '9' ? h - '0' : (h | 32) - 'a' + 10);
                            hi = (hi << 4) | (lo >> 60);
                            lo = (lo << 4) | nib;
                        }
                        if (!ok128)
                            cf_die(line, "unsupported data directive argument '%.*s'", CF_STR_FMT(one));
                        v128_lo = lo;
                        v128_hi = hi;
                    } else {
                        AsmExprVal ev;
                        if (!asm_eval_expr(one, sec, ctx->pass, &ev)) {
                            if (ctx->pass == 1) {
                                /* forward label difference etc.: only the
                                 * width matters in pass 1; pass 2 resolves */
                                ev = (AsmExprVal){0};
                            } else
                                cf_die(line, "unsupported data directive argument '%.*s'", CF_STR_FMT(one));
                        }
                        if (ev.kind == 0) {
                            v = ev.num;
                            v128_lo = (uint64_t)v;
                            v128_hi = 0;
                        } else {
                            if (width == 16)
                                cf_die(line, "symbolic '.octa' argument is unsupported");
                            have_sym = true;
                            sym = ev.sym;
                            add = ev.add;
                            ev_pcdiff = ev.pcdiff;
                            ev_sec2 = ev.sec2;
                        }
                    }
                    if (ctx->pass == 2) {
                        if (have_sym) {
                            int li = asm_file_label_find(sym);
                            bool defined = false;
                            int tsec = -1;
                            uint32_t toff = 0;
                            if (li >= 0) {
                                defined = true;
                                tsec = s_asm_labels[li].sec;
                                toff = s_asm_labels[li].offset;
                            } else if (asm_x86_is_numeric_ref(sym)) {
                                bool ok = false;
                                int32_t t = asm_resolve_numeric_label(sym, s_asm_cursec, (uint32_t)sec->data.len, &tsec, &ok);
                                if (ok) { defined = true; toff = (uint32_t)t; }
                                else cf_die(line, "numeric label reference '%.*s' has no target", CF_STR_FMT(sym));
                            }
                            if (defined) {
                                if (ev_pcdiff) {
                                    /* cross-section label difference: the
                                     * subtracted label must be in this
                                     * section for a PC reloc to express it */
                                    if (ev_sec2 != s_asm_cursec || width == 8 || width == 16)
                                        cf_die(line, "cross-section label difference in data directive is unsupported");
                                    uint8_t pck = width == 1 ? X86_RELOC_PC8
                                                   : width == 2 ? X86_RELOC_PC16
                                                              : X86_RELOC_PC32;
                                    int64_t pcadd = add + (int64_t)sec->data.len + width;
                                    if (ctx->object_mode) {
                                        asm_obj_reloc_add_w(s_asm_cursec, (uint32_t)sec->data.len, (CfStr){0},
                                                          tsec, toff, pck, pcadd, (uint8_t)width);
                                        asm_defer(1, s_asm_cursec, (uint32_t)sec->data.len,
                                                  s_asm_nobj_relocs - 1, width, pcadd, sym);
                                    } else {
                                        cf_asm_internal_patch(s_asm_cursec, (uint32_t)sec->data.len,
                                                              tsec, toff, pck, pcadd);
                                        asm_defer(2, s_asm_cursec, (uint32_t)sec->data.len,
                                                  s_asm_nint_patches - 1, width, pcadd, sym);
                                    }
                                    v = 0;
                                } else if (ctx->object_mode && sym.len &&
                                           !asm_x86_is_numeric_ref(sym) && sym.ptr[0] != '.') {
                                    /* named defined symbol: symbol reloc
                                     * (like GAS), not section+offset */
                                    uint8_t ak = width == 1 ? X86_RELOC_ABS8
                                                   : width == 2 ? X86_RELOC_ABS16
                                                   : width == 4 ? X86_RELOC_ABS32
                                                   : width == 8 ? X86_RELOC_ABS64 : 0;
                                    if (!ak)
                                        cf_die(line, "symbol in %d-byte data directive is unsupported", width);
                                    asm_register_extern(sym);
                                    asm_obj_reloc_add_w(s_asm_cursec, (uint32_t)sec->data.len, sym, -1, 0,
                                                      ak, add, (uint8_t)width);
                                    v = 0;
                                } else if (width == 1) {
                                    if (ctx->object_mode) {
                                        asm_obj_reloc_add_w(s_asm_cursec, (uint32_t)sec->data.len, (CfStr){0},
                                                          tsec, toff, X86_RELOC_ABS8, add, 1);
                                        asm_defer(1, s_asm_cursec, (uint32_t)sec->data.len,
                                                  s_asm_nobj_relocs - 1, 1, add, sym);
                                        v = 0;
                                    } else {
                                        cf_asm_internal_patch(s_asm_cursec, (uint32_t)sec->data.len,
                                                              tsec, toff, X86_RELOC_ABS8, add);
                                        asm_defer(2, s_asm_cursec, (uint32_t)sec->data.len,
                                                  s_asm_nint_patches - 1, 1, add, sym);
                                        v = 0;
                                    }
                                } else if (width == 2) {
                                    if (ctx->object_mode) {
                                        asm_obj_reloc_add_w(s_asm_cursec, (uint32_t)sec->data.len, (CfStr){0},
                                                          tsec, toff, X86_RELOC_ABS16, add, 2);
                                        asm_defer(1, s_asm_cursec, (uint32_t)sec->data.len,
                                                  s_asm_nobj_relocs - 1, 2, add, sym);
                                        v = 0;
                                    } else {
                                        cf_asm_internal_patch(s_asm_cursec, (uint32_t)sec->data.len,
                                                              tsec, toff, X86_RELOC_ABS16, add);
                                        asm_defer(2, s_asm_cursec, (uint32_t)sec->data.len,
                                                  s_asm_nint_patches - 1, 2, add, sym);
                                        v = 0;
                                    }
                                } else if (width == 4) {
                                    if (ctx->object_mode) {
                                        asm_obj_reloc_add(s_asm_cursec, (uint32_t)sec->data.len, (CfStr){0},
                                                          tsec, toff, X86_RELOC_ABS32, add);
                                        asm_defer(1, s_asm_cursec, (uint32_t)sec->data.len,
                                                  s_asm_nobj_relocs - 1, 4, add, sym);
                                        v = 0;
                                    } else {
                                        cf_asm_internal_patch(s_asm_cursec, (uint32_t)sec->data.len,
                                                              tsec, toff, X86_RELOC_ABS32, add);
                                        asm_defer(2, s_asm_cursec, (uint32_t)sec->data.len,
                                                  s_asm_nint_patches - 1, 4, add, sym);
                                        v = 0;
                                    }
                                } else if (width == 8) {
                                    if (ctx->object_mode) {
                                        asm_obj_reloc_add(s_asm_cursec, (uint32_t)sec->data.len, (CfStr){0},
                                                          tsec, toff, X86_RELOC_ABS64, add);
                                        asm_defer(1, s_asm_cursec, (uint32_t)sec->data.len,
                                                  s_asm_nobj_relocs - 1, 4, add, sym);
                                        v = 0;
                                    } else {
                                        cf_asm_internal_patch(s_asm_cursec, (uint32_t)sec->data.len,
                                                              tsec, toff, X86_RELOC_ABS64, add);
                                        asm_defer(2, s_asm_cursec, (uint32_t)sec->data.len,
                                                  s_asm_nint_patches - 1, 4, add, sym);
                                        v = 0;
                                    }
                                } else cf_die(line, "symbol in %d-byte data directive is unsupported", width);
                            } else {
                                if (width != 1 && width != 2 && width != 4 && width != 8)
                                    cf_die(line, "symbol in %d-byte data directive is unsupported", width);
                                if (ctx->object_mode) {
                                    if (width == 1)
                                        asm_obj_reloc_add_w(s_asm_cursec, (uint32_t)sec->data.len, sym, -1, 0,
                                                          X86_RELOC_ABS8, add, 1);
                                    else if (width == 2)
                                        asm_obj_reloc_add_w(s_asm_cursec, (uint32_t)sec->data.len, sym, -1, 0,
                                                          X86_RELOC_ABS16, add, 2);
                                    else
                                        asm_obj_reloc_add(s_asm_cursec, (uint32_t)sec->data.len, sym, -1, 0,
                                                          width == 4 ? X86_RELOC_ABS32 : X86_RELOC_ABS64,
                                                          add);
                                } else {
                                    if (s_asm_ext_count >= 8192) cf_die(line, "too many assembly extern relocations");
                                    AsmExtReloc *r = &s_asm_ext_relocs[s_asm_ext_count++];
                                    r->sec = (uint16_t)s_asm_cursec;
                                    r->patch_off = (uint32_t)sec->data.len;
                                    r->resolved = false;
                                    size_t nn = sym.len < 63 ? sym.len : 63;
                                    memcpy(r->name, sym.ptr, nn);
                                    r->name[nn] = '\0';
                                    r->kind = width == 1 ? X86_RELOC_ABS8
                                                : width == 2 ? X86_RELOC_ABS16
                                                : width == 4 ? X86_RELOC_ABS32 : X86_RELOC_ABS64;
                                    r->addend = add;
                                }
                                v = 0;
                            }
                        }
                        if (width == 16) {
                            for (int i = 0; i < 16; i++)
                                asmbuf_byte(&sec->data, (unsigned char)((i < 8 ? v128_lo >> (8 * i) : v128_hi >> (8 * (i - 8)))));
                        } else {
                            for (int i = 0; i < width; i++)
                                asmbuf_byte(&sec->data, (unsigned char)((uint64_t)v >> (8 * i)));
                        }
                    } else sec->data.len += (uint32_t)width;
                    if (!comma) break;
                    rest = cf_str(comma + 1, rest.len - (size_t)(comma + 1 - rest.ptr));
                }
                return;
            }
        }
        cf_die(line, "unsupported assembly directive '%.*s'", CF_STR_FMT(mnemonic));
    }
    {
        X86AsmInsn insn;
        X86AsmArg args[4];
        int nargs = 0;
        uint8_t word_prefix = 0;
        if (cf_str_eq(mnemonic, CF_STR_LIT("lock"))) word_prefix = 0xF0;
        else if (cf_str_eq(mnemonic, CF_STR_LIT("rep")) ||
                 cf_str_eq(mnemonic, CF_STR_LIT("repe")) ||
                 cf_str_eq(mnemonic, CF_STR_LIT("repz"))) word_prefix = 0xF3;
        else if (cf_str_eq(mnemonic, CF_STR_LIT("repne")) ||
                 cf_str_eq(mnemonic, CF_STR_LIT("repnz"))) word_prefix = 0xF2;
        if (word_prefix) {
            CfStr inner = asm_mnemonic(&text);
            if (!inner.len) cf_die(line, "standalone assembly prefix with no instruction");
            mnemonic = inner;
        } else if (ctx->pending_prefix) {
            word_prefix = ctx->pending_prefix;
        }
        ctx->pending_prefix = 0;
        if (!asm_x86_parse_operands(text, mnemonic, args, &nargs, line, ctx->pass) ||
            !(ctx->mode == 1 ? cf_x64_asm_encode(mnemonic, args, nargs, &insn)
              : ctx->mode == 2 ? cf_x86_asm_encode16(mnemonic, args, nargs, &insn)
                               : cf_x86_asm_encode(mnemonic, args, nargs, &insn))) {
            cf_die(line, "unsupported assembly instruction '%.*s'", CF_STR_FMT(mnemonic));
        }
        if (word_prefix) {
            if (insn.len >= X86_ASM_MAX_BYTES) cf_die(line, "prefixed instruction too long");
            memmove(insn.bytes + 1, insn.bytes, insn.len);
            insn.bytes[0] = word_prefix;
            insn.len++;
            if (insn.reloc_kind) insn.reloc_off++;
        }
        if (ctx->pass == 2) {
            uint32_t field_off = (uint32_t)sec->data.len + insn.reloc_off;
            asmbuf_put(&sec->data, insn.bytes, insn.len);
            if (insn.reloc_kind) {
                int32_t target = 0;
                int tsec = -1;
                bool defined = false;
                if (insn.reloc_sym.len) {
                    if (asm_x86_is_numeric_ref(insn.reloc_sym)) {
                        bool ok = false;
                        int32_t t = asm_resolve_numeric_label(insn.reloc_sym, s_asm_cursec,
                                                               (uint32_t)sec->data.len - insn.len, &tsec, &ok);
                        if (ok) { defined = true; target = t; }
                    } else {
                        int li = asm_file_label_find(insn.reloc_sym);
                        if (li >= 0) {
                            defined = true;
                            tsec = s_asm_labels[li].sec;
                            target = (int32_t)s_asm_labels[li].offset;
                        }
                    }
                }
                uint8_t *field = sec->data.data + field_off;
                /* PC-relative mem-disp label diffs: the addend must absorb
                 * the field position so S+A-P yields the section diff */
                int64_t reloc_add = insn.reloc_imm +
                    (insn.reloc_pc_disp ? (int64_t)field_off + insn.reloc_width : 0);
                if (defined && tsec == s_asm_cursec &&
                    (insn.reloc_kind == X86_RELOC_PC32 || insn.reloc_kind == X86_RELOC_PLT32 ||
                     insn.reloc_kind == X86_RELOC_PC16)) {
                    /* fold deferred until layout is final (forward refs
                     * resolve against pass-1 offsets here) */
                    asm_defer(0, s_asm_cursec, field_off, -1, insn.reloc_width,
                              reloc_add, insn.reloc_sym);
                    (void)field;
                } else if (defined) {
                    if (ctx->object_mode) {
                        /* Absolute relocs against named defined symbols use
                         * the symbol (percpu offsets fit imm32; section VA
                         * would truncate), like GAS. */
                        bool named = insn.reloc_sym.len &&
                            !asm_x86_is_numeric_ref(insn.reloc_sym) &&
                            insn.reloc_sym.ptr[0] != '.';
                        bool abs_kind = insn.reloc_kind == X86_RELOC_ABS32 ||
                                        insn.reloc_kind == X86_RELOC_ABS64 ||
                                        insn.reloc_kind == X86_RELOC_ABS16 ||
                                        insn.reloc_kind == X86_RELOC_ABS8;
                        if (named && abs_kind) {
                            asm_register_extern(insn.reloc_sym);
                            asm_obj_reloc_add_w(s_asm_cursec, field_off, insn.reloc_sym, -1, 0,
                                                insn.reloc_kind, reloc_add, insn.reloc_width);
                        } else {
                            asm_obj_reloc_add_w(s_asm_cursec, field_off, (CfStr){0}, tsec, (uint32_t)target,
                                                insn.reloc_kind, reloc_add, insn.reloc_width);
                            asm_defer(1, s_asm_cursec, field_off, s_asm_nobj_relocs - 1,
                                      insn.reloc_width, reloc_add, insn.reloc_sym);
                        }
                    } else {
                        cf_asm_internal_patch(s_asm_cursec, field_off, tsec, (uint32_t)target,
                                              insn.reloc_kind, reloc_add);
                        asm_defer(2, s_asm_cursec, field_off, s_asm_nint_patches - 1,
                                  insn.reloc_width, reloc_add, insn.reloc_sym);
                    }
                } else if (insn.reloc_sym.len) {
                    if (ctx->object_mode) {
                        asm_obj_reloc_add_w(s_asm_cursec, field_off, insn.reloc_sym, -1, 0,
                                            insn.reloc_kind, reloc_add, insn.reloc_width);
                    } else {
                        if (s_asm_ext_count >= 8192) cf_die(line, "too many assembly extern relocations");
                        AsmExtReloc *r = &s_asm_ext_relocs[s_asm_ext_count++];
                        r->sec = (uint16_t)s_asm_cursec;
                        r->patch_off = field_off;
                        r->resolved = false;
                        size_t nn = insn.reloc_sym.len < 63 ? insn.reloc_sym.len : 63;
                        memcpy(r->name, insn.reloc_sym.ptr, nn);
                        r->name[nn] = '\0';
                        r->kind = insn.reloc_kind;
                        r->addend = reloc_add;
                    }
                } else {
                    cf_die(line, "unresolved numeric/IR label in standalone assembly");
                }
            }
        } else sec->data.len += insn.len;
    }
}

static bool asm_x86_strip_comment(CfStr *text) {
    bool in_str = false, in_chr = false;
    for (size_t i = 0; i < text->len; i++) {
        char c = text->ptr[i];
        if (in_str) {
            if (c == '\\') i++;
            else if (c == '"') in_str = false;
            continue;
        }
        if (in_chr) {
            if (c == '\\') i++;
            else if (c == '\'') in_chr = false;
            continue;
        }
        if (c == '"') { in_str = true; continue; }
        if (c == '\'') { in_chr = true; continue; }
        if (c == '#') { text->len = i; return true; } /* AT&T comment to EOL */
        if (c == '/' && i + 1 < text->len && text->ptr[i + 1] == '/') { text->len = i; return true; }
        if (c == '/' && i + 1 < text->len && text->ptr[i + 1] == '*') {
            text->len = i;
            return true;
        }
    }
    return true;
}

/* Dispatch one ';'-separated piece. A piece that is a fully-quoted macro
 * argument ("call foo; movq ...") has its protecting quotes stripped and
 * its content split into statements. */
static void asm_x86_dispatch_piece(CfStr piece, AsmX86Ctx *ctx, int line) {
    /* split on ';' outside strings, then dispatch each segment;
     * a fully-quoted segment has its protecting quotes stripped and
     * its content re-dispatched (it may contain ';' separators) */
    bool in_str = false;
    size_t start = 0;
    for (size_t i = 0; i <= piece.len; i++) {
        char c = i < piece.len ? piece.ptr[i] : ';';
        if (in_str) {
            if (c == '\\') i++;
            else if (c == '"') in_str = false;
            continue;
        }
        if (c == '"') { in_str = true; continue; }
        if (c != ';') continue;
        CfStr seg = asm_trim(cf_str(piece.ptr + start, i - start));
        start = i + 1;
        if (!seg.len) continue;
        {
            /* quoted macro argument, optionally after label(s):
             * `743: "nop;999: ..."` - strip quotes in place (keeping any
             * label prefix) and re-dispatch the content */
            size_t lp_end = 0;
            for (;;) {
                size_t i2 = lp_end;
                while (i2 < seg.len && (seg.ptr[i2] == ' ' || seg.ptr[i2] == '\t')) i2++;
                size_t s = i2;
                while (i2 < seg.len && (asm_x86_ident_char(seg.ptr[i2]) || seg.ptr[i2] == '.')) i2++;
                if (i2 > s && i2 < seg.len && seg.ptr[i2] == ':') { lp_end = i2 + 1; continue; }
                lp_end = s;
                break;
            }
            CfStr rest = asm_trim(cf_str(seg.ptr + lp_end, seg.len - lp_end));
            if (rest.len >= 2 && rest.ptr[0] == '"' && rest.ptr[rest.len - 1] == '"') {
                bool simple = true;
                for (size_t k = 1; k + 1 < rest.len; k++) {
                    if (rest.ptr[k] == '\\') { k++; continue; }
                    if (rest.ptr[k] == '"') { simple = false; break; }
                }
                if (simple) {
                    /* copy (the expanded buffer is shared by both passes;
                     * in-place compaction would corrupt pass 2) */
                    AsmBuf nb = {0};
                    asmbuf_put(&nb, seg.ptr, lp_end);
                    const char *r = rest.ptr + 1;
                    const char *end = rest.ptr + rest.len - 1;
                    while (r < end) {
                        if (*r == '\\' && r + 1 < end) r++;
                        asmbuf_byte(&nb, (unsigned char)*r++);
                    }
                    asmbuf_byte(&nb, 0);
                    CfStr joined = cf_str((const char *)nb.data, nb.len - 1);
                    if (joined.len) asm_x86_dispatch_piece(joined, ctx, line);
                    continue;
                }
            }
        }
        asm_x86_statement(seg, ctx, line);
    }
}

static void asm_x86_walk(const char *source, AsmX86Ctx *ctx) {
    s_asm_stmt_seq = 0;
    s_asm_ndeferred = 0;
    for (int i = 0; i < s_asm_nnumlabels; i++) s_asm_numlabels[i].upd = false;
    ctx->cond_sp = 0;
    ctx->pending_prefix = 0;
    for (int line = 1; *source; line++) {
        const char *end = strchr(source, '\n');
        if (!end) end = source + strlen(source);
        CfStr text = asm_trim(cf_str_between(source, end));
        source = end + (*end == '\n');
        if (!text.len || text.ptr[0] == '#') continue;
        asm_x86_strip_comment(&text);
        /* ';' separates statements on macro-expanded lines */
        {
            CfStr rest = text;
            bool in_str = false;
            size_t piece_start = 0;
            for (size_t i = 0; i <= rest.len; i++) {
                char c = i < rest.len ? rest.ptr[i] : ';';
                if (in_str) {
                    if (c == '\\') i++;
                    else if (c == '"') in_str = false;
                    continue;
                }
                if (c == '"') { in_str = true; continue; }
                if (c != ';') continue;
                CfStr piece = asm_trim(cf_str(rest.ptr + piece_start, i - piece_start));
                if (piece.len) asm_x86_dispatch_piece(piece, ctx, line);
                piece_start = i + 1;
            }
        }
    }
}

static void asm_elf_put16(unsigned char *p, uint16_t v) { p[0] = (unsigned char)v; p[1] = (unsigned char)(v >> 8); }
static void asm_elf_put32(unsigned char *p, uint32_t v) {
    p[0] = (unsigned char)v; p[1] = (unsigned char)(v >> 8);
    p[2] = (unsigned char)(v >> 16); p[3] = (unsigned char)(v >> 24);
}
static void asm_elf_put64(unsigned char *p, uint64_t v) {
    asm_elf_put32(p, (uint32_t)v);
    asm_elf_put32(p + 4, (uint32_t)(v >> 32));
}

static int asm_write_elf_object(const char *path, int arch) {
    bool is64 = arch == ARCH_X64;
    int nsecs = s_asm_nsecs;
    int rela_secs[64] = {0};
    uint32_t extern_sym[MAX_EXTERNS] = {0};
    for (int i = 0; i < s_asm_nobj_relocs; i++) {
        const AsmObjReloc *rel = &s_asm_obj_relocs[i];
        rela_secs[rel->sec]++;
        if (rel->extern_id >= 0) extern_sym[rel->extern_id] = 1;
    }
    int nrela = 0;
    for (int i = 0; i < nsecs && i < 64; i++) if (rela_secs[i]) nrela++;
    int sidx_symtab = nsecs + 1, sidx_strtab = nsecs + 2, sidx_shstrtab = nsecs + 3;
    int nall = nsecs + 4 + nrela;
    typedef struct {
        const char *name;
        uint64_t value;
        uint32_t name_off;
        uint16_t shndx;
        uint8_t bind, type, other;
    } OSym;
    enum { max_symbols = 1 + sizeof(s_asm_secs) / sizeof(s_asm_secs[0]) +
                         sizeof(s_asm_labels) / sizeof(s_asm_labels[0]) + MAX_EXTERNS };
    static OSym osyms[max_symbols];
    int nosym = 1;
    for (int i = 0; i < nsecs; i++) {
        osyms[nosym++] = (OSym){.type = 3, .shndx = (uint16_t)(i + 1)};
    }
    /* ELF requires local symbols before global ones. */
    int first_global = nosym;
    for (int bind = 0; bind <= 1; bind++) {
        if (bind) first_global = nosym;
        for (int i = 0; i < s_asm_nlabels; i++) {
            const AsmFileLabel *l = &s_asm_labels[i];
            const IPCore *core = l->core;
            if (core->is_static != (bind == 0)) continue;
            uint8_t sbind = bind ? (core->weak ? 2 : 1) : 0;
            osyms[nosym++] = (OSym){.name = core->name, .value = l->offset, .bind = sbind,
                                    .shndx = (uint16_t)(l->sec + 1),
                                    .other = bind && core->visibility == VIS_HIDDEN ? 2 : 0};
        }
    }
    for (uint32_t e = 0; e < g_cf.extern_count; e++) {
        if (!extern_sym[e]) continue;
        /* A defined label with the same name wins over the UND extern
         * (absolute relocs against named defined symbols): point this
         * extern id at the defined symbol and emit no UND duplicate.
         * .set aliases (SYM_FUNC_ALIAS) resolve through their equate
         * text to the target label the same way. */
        const char *nm = g_cf.externs[e].name;
        for (int i = 0; i < s_asm_nequates; i++) {
            AsmEquate *eq = &s_asm_equates[i];
            if (!eq->is_num && !strcmp(eq->name, nm)) { nm = eq->text; break; }
        }
        uint32_t defidx = 0;
        for (int i = 1; i < nosym; i++)
            if (osyms[i].shndx != 0 && osyms[i].name &&
                !strcmp(osyms[i].name, nm)) { defidx = (uint32_t)i; break; }
        if (defidx && nm == g_cf.externs[e].name) { extern_sym[e] = defidx; continue; }
        if (defidx) {
            /* .set alias: emit a defined symbol under the alias name at
             * the target's value/section so other objects resolve. */
            extern_sym[e] = nosym;
            osyms[nosym] = osyms[defidx];
            osyms[nosym].name = g_cf.externs[e].name;
            nosym++;
            continue;
        }
        extern_sym[e] = nosym;
        osyms[nosym++] = (OSym){.name = g_cf.externs[e].name, .bind = 1};
    }
    AsmBuf strtab = {0}, shstr = {0};
    asmbuf_byte(&strtab, 0);
    for (int i = 1; i < nosym; i++) {
        if (!osyms[i].name) continue;
        osyms[i].name_off = (uint32_t)strtab.len;
        asmbuf_str(&strtab, osyms[i].name);
        asmbuf_byte(&strtab, 0);
    }
    asmbuf_byte(&shstr, 0);
    uint32_t sec_name_off[64] = {0};
    for (int i = 0; i < nsecs; i++) {
        sec_name_off[i] = (uint32_t)shstr.len;
        asmbuf_str(&shstr, s_asm_secs[i].name);
        asmbuf_byte(&shstr, 0);
    }
    uint32_t nm_symtab = (uint32_t)shstr.len;
    asmbuf_str(&shstr, ".symtab"); asmbuf_byte(&shstr, 0);
    uint32_t nm_strtab = (uint32_t)shstr.len;
    asmbuf_str(&shstr, ".strtab"); asmbuf_byte(&shstr, 0);
    uint32_t nm_shstr = (uint32_t)shstr.len;
    asmbuf_str(&shstr, ".shstrtab"); asmbuf_byte(&shstr, 0);
    uint32_t rela_name_off[64] = {0};
    for (int i = 0; i < nsecs && i < 64; i++) {
        if (!rela_secs[i]) continue;
        rela_name_off[i] = (uint32_t)shstr.len;
        asmbuf_str(&shstr, is64 ? ".rela" : ".rel");
        asmbuf_str(&shstr, s_asm_secs[i].name);
        asmbuf_byte(&shstr, 0);
    }
    AsmBuf img = {0};
    unsigned char eh[64] = {0};
    asmbuf_put(&img, eh, is64 ? 64 : 52);
    uint64_t secoff[64] = {0};
    for (int i = 0; i < nsecs; i++) {
        AsmSec *s = &s_asm_secs[i];
        secoff[i] = img.len;
        if (!s->nobits) asmbuf_put(&img, s->data.data, s->data.len);
    }
    while (img.len % (is64 ? 8 : 4)) asmbuf_byte(&img, 0);
    uint64_t symtab_off = img.len;
    for (int i = 0; i < nosym; i++) {
        OSym *s = &osyms[i];
        if (is64) {
            unsigned char ent[24] = {0};
            asm_elf_put32(ent, s->name_off);
            ent[4] = (unsigned char)((s->bind << 4) | (s->type & 0xf));
            ent[5] = s->other;
            asm_elf_put16(ent + 6, s->shndx);
            asm_elf_put64(ent + 8, s->value);
            asmbuf_put(&img, ent, 24);
        } else {
            unsigned char ent[16] = {0};
            asm_elf_put32(ent, s->name_off);
            asm_elf_put32(ent + 4, (uint32_t)s->value);
            ent[12] = (unsigned char)((s->bind << 4) | (s->type & 0xf));
            ent[13] = s->other;
            asm_elf_put16(ent + 14, s->shndx);
            asmbuf_put(&img, ent, 16);
        }
    }
    uint64_t strtab_off = img.len;
    asmbuf_put(&img, strtab.data, strtab.len);
    uint64_t shstr_off = img.len;
    asmbuf_put(&img, shstr.data, shstr.len);
    uint64_t rela_off[64] = {0};
    for (int i = 0; i < nsecs && i < 64; i++) {
        if (!rela_secs[i]) continue;
        while (img.len % (is64 ? 8 : 4)) asmbuf_byte(&img, 0);
        rela_off[i] = img.len;
        for (int r = 0; r < s_asm_nobj_relocs; r++) {
            AsmObjReloc *rec = &s_asm_obj_relocs[r];
            if (rec->sec != i) continue;
            uint32_t symidx = 0;
            int64_t addend = rec->addend;
            uint32_t eff_width = rec->width ? rec->width : 4;
            uint32_t type = 0;
            if (rec->target_sec >= 0) {
                symidx = (uint32_t)rec->target_sec + 1; /* section symbols follow STN_UNDEF */
                if (rec->kind == X86_RELOC_PC32 || rec->kind == X86_RELOC_PLT32 ||
                    rec->kind == X86_RELOC_PC16 || rec->kind == X86_RELOC_PC8)
                    addend = (int64_t)rec->target_off - (int64_t)eff_width + rec->addend;
                else
                    addend = (int64_t)rec->target_off + rec->addend;
            } else {
                symidx = extern_sym[rec->extern_id];
                if (rec->kind == X86_RELOC_PC32 || rec->kind == X86_RELOC_PLT32 ||
                    rec->kind == X86_RELOC_PC16 || rec->kind == X86_RELOC_PC8)
                    addend = rec->addend - (int64_t)eff_width;
            }
            if (is64) {
                /* ABS32 uses 32S (11) like GAS imm32: sign-extension
                 * reconstructs kernel VAs; ABS16 is 12. */
                type = rec->kind == X86_RELOC_PC32 ? 2 : rec->kind == X86_RELOC_PLT32 ? 4
                     : rec->kind == X86_RELOC_PC16 ? 13
                     : rec->kind == X86_RELOC_ABS16 ? 12
                     : rec->kind == X86_RELOC_ABS8 ? 14
                     : rec->kind == X86_RELOC_PC8 ? 15
                     : rec->kind == X86_RELOC_ABS32 ? 11 : 1;
                unsigned char ent[24] = {0};
                asm_elf_put64(ent, rec->offset);
                asm_elf_put64(ent + 8, ((uint64_t)symidx << 32) | type);
                asm_elf_put64(ent + 16, (uint64_t)addend);
                asmbuf_put(&img, ent, 24);
            } else {
                if (rec->kind == X86_RELOC_ABS64)
                    cf_die(0, "64-bit absolute relocation unsupported in 32-bit ELF object");
                type = rec->kind == X86_RELOC_PC32 ? 2 : rec->kind == X86_RELOC_PLT32 ? 4
                     : rec->kind == X86_RELOC_PC16 ? 21
                     : rec->kind == X86_RELOC_ABS16 ? 20
                     : rec->kind == X86_RELOC_ABS8 ? 22
                     : rec->kind == X86_RELOC_PC8 ? 23
                     : 1;
                /* ELF32 uses SHT_REL: 8-byte entries, addend in the field
                 * (patched below), matching GAS output for elf32-i386. */
                unsigned char ent[8] = {0};
                asm_elf_put32(ent, rec->offset);
                asm_elf_put32(ent + 4, (symidx << 8) | type);
                asmbuf_put(&img, ent, 8);
                uint32_t field = 0;
                if (rec->target_sec >= 0)
                    field = rec->target_off + (uint32_t)rec->addend -
                            (rec->kind == X86_RELOC_PC32 || rec->kind == X86_RELOC_PLT32 ||
                             rec->kind == X86_RELOC_PC16 || rec->kind == X86_RELOC_PC8 ? eff_width : 0u);
                else
                    field = (uint32_t)rec->addend -
                            (rec->kind == X86_RELOC_PC32 || rec->kind == X86_RELOC_PLT32 ||
                             rec->kind == X86_RELOC_PC16 || rec->kind == X86_RELOC_PC8 ? eff_width : 0u);
                if (eff_width == 1)
                    img.data[secoff[i] + rec->offset] = (unsigned char)field;
                else if (eff_width == 2)
                    asm_elf_put16(img.data + secoff[i] + rec->offset, (uint16_t)field);
                else
                    asm_elf_put32(img.data + secoff[i] + rec->offset, field);
            }
        }
    }
    while (img.len % (is64 ? 8 : 4)) asmbuf_byte(&img, 0);
    uint64_t shoff = img.len;
    int rela_idx = nsecs + 4;
    for (int s = 0; s < nall; s++) {
        unsigned char sh[64] = {0};
        uint32_t nm = 0, typ = 0, link = 0, info = 0;
        uint32_t align = 1;
        uint64_t flags = 0, off = 0, size = 0, entsize = 0;
        if (s >= 1 && s <= nsecs) {
            AsmSec *sec = &s_asm_secs[s - 1];
            nm = sec_name_off[s - 1];
            typ = sec->type;
            flags = sec->flags;
            off = secoff[s - 1];
            size = sec->data.len;
            align = sec->maxalign ? sec->maxalign : 1;
        } else if (s == sidx_symtab) {
            nm = nm_symtab; typ = 2; off = symtab_off;
            size = (uint64_t)nosym * (is64 ? 24 : 16);
            link = (uint32_t)sidx_strtab; info = (uint32_t)first_global;
            align = is64 ? 8 : 4; entsize = is64 ? 24 : 16;
        } else if (s == sidx_strtab) {
            nm = nm_strtab; typ = 3; off = strtab_off; size = strtab.len;
        } else if (s == sidx_shstrtab) {
            nm = nm_shstr; typ = 3; off = shstr_off; size = shstr.len;
        } else if (s >= rela_idx) {
            int si = 0, k = 0;
            for (int i = 0; i < nsecs && i < 64; i++)
                if (rela_secs[i]) { if (k == s - rela_idx) { si = i; break; } k++; }
            nm = rela_name_off[si];
            typ = is64 ? 4 : 9;
            flags = 0x40;
            off = rela_off[si];
            size = (uint64_t)rela_secs[si] * (is64 ? 24 : 8);
            link = (uint32_t)sidx_symtab; info = (uint32_t)(si + 1);
            align = is64 ? 8 : 4; entsize = is64 ? 24 : 8;
        }
        if (is64) {
            asm_elf_put32(sh, nm);
            asm_elf_put32(sh + 4, typ);
            asm_elf_put64(sh + 8, flags);
            asm_elf_put64(sh + 24, off);
            asm_elf_put64(sh + 32, size);
            asm_elf_put32(sh + 40, link);
            asm_elf_put32(sh + 44, info);
            asm_elf_put64(sh + 48, align);
            asm_elf_put64(sh + 56, entsize);
            asmbuf_put(&img, sh, 64);
        } else {
            asm_elf_put32(sh, nm);
            asm_elf_put32(sh + 4, typ);
            asm_elf_put32(sh + 8, (uint32_t)flags);
            asm_elf_put32(sh + 16, (uint32_t)off);
            asm_elf_put32(sh + 20, (uint32_t)size);
            asm_elf_put32(sh + 24, link);
            asm_elf_put32(sh + 28, info);
            asm_elf_put32(sh + 32, align);
            asm_elf_put32(sh + 36, entsize);
            asmbuf_put(&img, sh, 40);
        }
    }
    {
        unsigned char *eh = img.data;
        eh[0] = 0x7f; eh[1] = 'E'; eh[2] = 'L'; eh[3] = 'F';
        eh[4] = is64 ? 2 : 1;
        eh[5] = 1;
        eh[6] = 1;
        if (is64) {
            asm_elf_put16(eh + 16, 1);
            asm_elf_put16(eh + 18, 62);
            asm_elf_put32(eh + 20, 1);
            asm_elf_put64(eh + 40, shoff);
            asm_elf_put16(eh + 52, 64);
            asm_elf_put16(eh + 58, 64);
            asm_elf_put16(eh + 60, (uint16_t)nall);
            asm_elf_put16(eh + 62, (uint16_t)sidx_shstrtab);
        } else {
            asm_elf_put16(eh + 16, 1);
            asm_elf_put16(eh + 18, 3);
            asm_elf_put32(eh + 20, 1);
            asm_elf_put32(eh + 32, (uint32_t)shoff);
            asm_elf_put16(eh + 40, 52);
            asm_elf_put16(eh + 46, 40);
            asm_elf_put16(eh + 48, (uint16_t)nall);
            asm_elf_put16(eh + 50, (uint16_t)sidx_shstrtab);
        }
    }
    FILE *f = fopen(path, "wb");
    if (!f) return -1;
    int rc = fwrite(img.data, 1, img.len, f) == img.len ? 0 : -1;
    if (fclose(f)) rc = -1;
    free(img.data);
    free(strtab.data);
    free(shstr.data);
    return rc;
}

static void cf_assemble_x86_file(const char *source, const char *path, int arch) {
    int64_t start = cf_now_ns();
    cf_reset_ir();
    g_cf.str_used = 0;
    g_cf.parse_ns = g_cf.ir_gen_ns = g_cf.opt_ns = 0;
    g_cf.stat_nodes_live = g_cf.stat_dsp_fusions = 0;
    g_cf.diagnostic_file = path;
    bool link = cf_link_active();
    bool object_mode = !link && (g_cf.cli_flags & CLI_HOSTED_OBJ) != 0;
    cf_fabric_write_enable();

    AsmBuf stripped = {0};
    {
        bool in_str = false, in_chr = false, in_blk = false;
        int line = 1;
        for (const char *p = source; *p; p++) {
            char c = *p;
            if (in_blk) {
                if (c == '*' && p[1] == '/') { in_blk = false; asmbuf_byte(&stripped, ' '); p++; }
                else if (c == '\n') { line++; asmbuf_byte(&stripped, '\n'); }
                continue;
            }
            if (in_str) {
                asmbuf_byte(&stripped, (unsigned char)c);
                if (c == '\\' && p[1]) { asmbuf_byte(&stripped, (unsigned char)*++p); if (*p == '\n') line++; }
                else if (c == '"') in_str = false;
                else if (c == '\n') line++;
                continue;
            }
            if (in_chr) {
                asmbuf_byte(&stripped, (unsigned char)c);
                if (c == '\\' && p[1]) { asmbuf_byte(&stripped, (unsigned char)*++p); if (*p == '\n') line++; }
                else if (c == '\'') in_chr = false;
                else if (c == '\n') line++;
                continue;
            }
            if (c == '/' && p[1] == '*') { in_blk = true; asmbuf_byte(&stripped, ' '); p++; continue; }
            if (c == '"') in_str = true;
            else if (c == '\'') in_chr = true;
            else if (c == '\n') line++;
            asmbuf_byte(&stripped, (unsigned char)c);
        }
        if (in_blk) { free(stripped.data); cf_die(line, "unterminated /* comment in assembly"); }
        asmbuf_byte(&stripped, 0);
    }

    AsmLines ls = {0};
    {
        const char *p = (const char *)stripped.data;
        while (*p) {
            const char *end = strchr(p, '\n');
            if (!end) end = p + strlen(p);
            asm_lines_push(&ls, p, (size_t)(end - p));
            if (!*end) break;
            p = end + 1;
        }
    }
    free(stripped.data);
    asm_expand_macros(&ls);
    AsmBuf expanded = {0};
    for (size_t i = 0; i < ls.n; i++) {
        asmbuf_str(&expanded, ls.lines[i]);
        asmbuf_byte(&expanded, '\n');
    }
    asm_lines_free(&ls);
    asmbuf_byte(&expanded, 0);
    const char *text = (const char *)expanded.data;

    s_asm_nlabels = 0;
    s_asm_nnumlabels = 0;
    s_asm_nequates = 0;
    s_asm_nsecs = 0;
    s_asm_nint_patches = 0;
    s_asm_nobj_relocs = 0;
    s_asm_sec_sp = 0;
    s_asm_prevsec = 0;
    asm_sec_find_or_add(".text", 6, 1);
    s_asm_cursec = 0;
    AsmX86Ctx ctx = {.mode = arch == ARCH_X64 ? 1 : 0, .pass = 1, .link = link,
                    .object_mode = object_mode};
    asm_x86_walk(text, &ctx);
    uint32_t sec_base[64] = {0};
    uint32_t cursor = link ? g_cf.jit_base_off : 0;
    for (int i = 0; i < s_asm_nsecs; i++) {
        uint32_t al = s_asm_secs[i].maxalign ? s_asm_secs[i].maxalign : 1;
        if (al > 1) cursor = (cursor + al - 1) & ~(al - 1);
        sec_base[i] = cursor;
        cursor += (uint32_t)s_asm_secs[i].data.len;
    }
    memcpy(s_asm_sec_base, sec_base, sizeof(sec_base));
    ctx.pass = 2;
    s_asm_nequates = 0;
    for (int i = 0; i < s_asm_nsecs; i++)
        s_asm_secs[i].data.len = 0;
    s_asm_cursec = 0;
    asm_x86_walk(text, &ctx);
    asm_apply_deferred();
    if (object_mode) {
        const char *outpath = g_cf.asm_out_path;
        if (!outpath) cf_die(0, "standalone assembly object output path unavailable");
        if (asm_write_elf_object(outpath, arch) != 0)
            cf_die(0, "cannot write assembly object '%s'", outpath);
        g_cf.asm_object_done = true;
        uint32_t capacity = cf_jit_capacity();
        if (s_asm_secs[0].data.data && sec_base[0] + s_asm_secs[0].data.len <= capacity)
            memcpy(g_cf.jit_buf + sec_base[0], s_asm_secs[0].data.data,
                   s_asm_secs[0].data.len);
        g_cf.jit_len = cursor;
    } else {
        uint32_t capacity = cf_jit_capacity();
        for (int i = 0; i < s_asm_nsecs; i++) {
            uint32_t limit = (i + 1 < s_asm_nsecs) ? sec_base[i + 1] : capacity;
            if (sec_base[i] + s_asm_secs[i].data.len > limit)
                cf_die(0, "assembly section buffer overflow");
            if (s_asm_secs[i].data.data)
                memcpy(g_cf.jit_buf + sec_base[i], s_asm_secs[i].data.data,
                       s_asm_secs[i].data.len);
            else if (s_asm_secs[i].data.len)
                memset(g_cf.jit_buf + sec_base[i], 0, s_asm_secs[i].data.len);
        }
        for (int i = 0; i < s_asm_nint_patches; i++) {
            AsmIntPatch *pt = &s_asm_int_patches[i];
            uint32_t field = sec_base[pt->sec] + pt->field;
            uint8_t *fp = g_cf.jit_buf + field;
            uint32_t target = sec_base[pt->tsec] + pt->toff;
            if (pt->kind == X86_RELOC_PC16) {
                int64_t disp = (int64_t)target - (int64_t)field - 2 + pt->add;
                if (disp < -32768 || disp > 32767)
                    cf_die(0, "16-bit branch out of range in standalone assembly");
                uint16_t uv = (uint16_t)(int16_t)disp;
                memcpy(fp, &uv, 2);
            } else if (pt->kind == X86_RELOC_PC32 || pt->kind == X86_RELOC_PLT32) {
                int32_t disp = (int32_t)target - (int32_t)field - 4 + pt->add;
                memcpy(fp, &disp, 4);
            } else if (pt->kind == X86_RELOC_PC8) {
                int64_t disp = (int64_t)target - (int64_t)field - 1 + pt->add;
                if (disp < -128 || disp > 127)
                    cf_die(0, "8-bit branch out of range in standalone assembly");
                fp[0] = (uint8_t)(int8_t)disp;
            } else if (pt->kind == X86_RELOC_ABS8) {
                fp[0] = (uint8_t)((uintptr_t)g_cf.jit_buf + target) + (uint8_t)pt->add;
            } else if (pt->kind == X86_RELOC_ABS16) {
                uint16_t v = (uint16_t)((uintptr_t)g_cf.jit_buf + target) + (uint16_t)pt->add;
                memcpy(fp, &v, 2);
            } else if (pt->kind == X86_RELOC_ABS32) {
                uint32_t v = (uint32_t)((uintptr_t)g_cf.jit_buf + target) + (uint32_t)pt->add;
                memcpy(fp, &v, 4);
            } else if (pt->kind == X86_RELOC_ABS64) {
                uint64_t v = (uint64_t)(uintptr_t)g_cf.jit_buf + target + (uint64_t)(int64_t)pt->add;
                memcpy(fp, &v, 8);
            }
        }
        for (int i = 0; i < s_asm_ext_count; i++) {
            AsmExtReloc *r = &s_asm_ext_relocs[i];
            if (!r->resolved) {
                r->patch_off = sec_base[r->sec] + r->patch_off;
                r->resolved = true;
            }
        }
        g_cf.jit_len = cursor;
        if (!link) {
            cf_fabric_exec_enable();
            if (arch == HOST_ARCH) cf_fabric_flush_icache(g_cf.jit_buf, cursor);
        }
    }
    for (int i = 0; i < s_asm_nsecs; i++) {
        free(s_asm_secs[i].data.data);
        s_asm_secs[i].data.data = NULL;
        s_asm_secs[i].data.len = s_asm_secs[i].data.cap = 0;
    }
    s_asm_nsecs = 0;
    free(expanded.data);
    g_cf.diagnostic_file = NULL;
    for (uint32_t i = 0; i < g_cf.core_count; i++) {
        const IPCore *core = &g_cf.cores[i];
        /* Object mode: undefined cores are externs declared via
         * .globl/.hidden (e.g. linker-script symbols like _bss);
         * reloc sites register them as externs for the ELF writer. */
        if (!core->is_defined && !object_mode)
            cf_die(0, "assembly symbol '%s' has no definition", core->name);
        if (core->jit_offset < cursor && !strcmp(core->name, "main")) g_cf.main_core_id = (int32_t)i;
    }
    g_cf.compile_ns = g_cf.codegen_ns = cf_now_ns() - start;
}

void cf_assemble(const char *source, const char *path) {
    int arch = g_cf.target_arch;
    if (arch != ARCH_ARM64 && arch != ARCH_X64 && arch != ARCH_X86 && arch != ARCH_RV64 && arch != ARCH_RV32 && arch != ARCH_WASM)
        cf_die(0, "assembly requires an ARM64, x86-64, IA-32, RISC-V or Wasm target");
    if (g_cf.cli_flags & (CLI_VERILOG | CLI_BARE_METAL))
        cf_die(0, "standalone assembly is unsupported with --verilog or --bare-metal");
    const char *suffix = path ? strrchr(path, '.') : NULL;
    if (suffix && !strcmp(suffix, ".S")) cf_die(0, "assembly preprocessing is unsupported; use a .s file");
    if (arch == ARCH_X64 || arch == ARCH_X86) {
        cf_assemble_x86_file(source, path, arch);
        return;
    }
    int64_t start = cf_now_ns();
    cf_reset_ir();
    g_cf.str_used = 0;
    g_cf.parse_ns = g_cf.ir_gen_ns = g_cf.opt_ns = 0;
    g_cf.stat_nodes_live = g_cf.stat_dsp_fusions = 0;
    g_cf.diagnostic_file = path;

    bool link = cf_link_active();
    uint32_t offset = link ? g_cf.jit_base_off : 0;
    uint32_t capacity = cf_jit_capacity();
    AsmLeaf leaf = {.active = arch == ARCH_WASM};
    if (!leaf.active) cf_fabric_write_enable();
    for (int line = 1; *source; line++) {
        const char *end = strchr(source, '\n');
        if (!end) end = source + strlen(source);
        CfStr text = asm_trim(cf_str_between(source, end));
        source = end + (*end == '\n');
        if (asm_take(&text, CF_STR_LIT("#"))) continue;
        const char *comment = memchr(text.ptr, '/', text.len);
        if (comment && comment + 1 < text.ptr + text.len && comment[1] == '/')
            text.len = (size_t)(comment - text.ptr);
        if (!leaf.active && arch != ARCH_ARM64 && (comment = memchr(text.ptr, '#', text.len)))
            text.len = (size_t)(comment - text.ptr);
        while (text.len) {
            const char *sep = memchr(text.ptr, ';', text.len);
            size_t len = sep ? (size_t)(sep - text.ptr) : text.len;
            asm_file_statement(asm_trim(cf_str(text.ptr, len)), &offset, capacity, line, &leaf);
            size_t used = len + (sep != NULL);
            text.ptr += used;
            text.len -= used;
        }
    }
    if (leaf.function) cf_die(0, "missing ret in '%s'", leaf.function->name);
    for (uint32_t i = 0; i < g_cf.core_count; i++) {
        const IPCore *core = &g_cf.cores[i];
        if (!core->is_defined) cf_die(0, "assembly symbol '%s' has no definition", core->name);
        if ((leaf.active || core->jit_offset < offset) && !strcmp(core->name, "main")) g_cf.main_core_id = (int32_t)i;
    }
    if (leaf.active) {
        int64_t parsed = cf_now_ns();
        cf_codegen(start, parsed, parsed);
        g_cf.diagnostic_file = NULL;
        return;
    }
    g_cf.jit_len = offset;
    if (!link) {
        cf_fabric_exec_enable();
        if (arch == HOST_ARCH) cf_fabric_flush_icache(g_cf.jit_buf, offset);
    }
    g_cf.diagnostic_file = NULL;
    g_cf.compile_ns = g_cf.codegen_ns = cf_now_ns() - start;
}

/* ============================================================================
 * IA-32 (AT&T syntax) instruction encoder
 *
 * Covers the inline-assembly shapes the bare-metal corpus uses: port I/O,
 * control/status register moves, descriptor-table loads, MSR access, string
 * moves, interrupt and simple register/immediate ALU forms.  Operands are
 * already resolved by the frontend (constraints mapped to physical registers),
 * so this only has to pick the encoding.
 * ============================================================================ */
static void x86_emit(X86AsmInsn *out, uint8_t b) {
    if (out->len >= X86_ASM_MAX_BYTES) cf_die(0, "inline assembly instruction is too long");
    out->bytes[out->len++] = b;
}
static void x86_emit32(X86AsmInsn *out, uint32_t v) {
    for (int i = 0; i < 4; i++) x86_emit(out, (uint8_t)(v >> (8 * i)));
}
static void x86_emit16(X86AsmInsn *out, uint16_t v) {
    x86_emit(out, (uint8_t)v);
    x86_emit(out, (uint8_t)(v >> 8));
}
static void x86_emit_modrm(X86AsmInsn *out, uint8_t reg, uint8_t rm) {
    x86_emit(out, (uint8_t)(0xC0u | ((reg & 7u) << 3) | (rm & 7u)));
}
/* Record the (single) relocation descriptor for a label placeholder
 * field the caller just emitted at out->len - field_size.  Standalone
 * assembly consumes this; inline-asm callers ignore it (pendrefs). */
static void x86_note_reloc(X86AsmInsn *out, uint8_t kind, const X86AsmArg *a, uint8_t field_off) {
    if (out->reloc_kind) return;
    out->reloc_kind = kind;
    out->reloc_off = field_off;
    out->reloc_pc_disp = a && a->pc_disp;
    out->reloc_sym = (CfStr){0};
    out->reloc_irlabel = 0;
    out->reloc_imm = 0;
    if (!a) return;
    if (a->kind == X86A_IRLABEL) {
        out->reloc_irlabel = 1;
        out->reloc_imm = a->imm;
    } else if (a->kind == X86A_LABEL) {
        out->reloc_sym = a->sym;
        out->reloc_imm = a->imm;
    } else if (a->sym.len) {
        out->reloc_sym = a->sym;
        out->reloc_imm = a->imm;
    }
}

/* Encoder mode consulted by helpers that take no mode64 parameter:
 * 0 = IA-32, 1 = x86-64, 2 = .code16.  Set on every encode entry. */
static int s_enc_mode;

/* True when a MEM operand can use native 16-bit addressing in .code16:
 * 16-bit base (and index), plain bx/bp/si/di combinations, no symbol. */
static bool x86_mem16_native(const X86AsmArg *m) {
    if (s_enc_mode != 2 || !m || m->kind != X86A_MEM) return false;
    if (m->abs_disp || m->rip_rel || m->no_base || m->sym.len) return false;
    if (m->base_size != 2) return false;
    if (m->scale != 0 && m->scale != 1) return false;
    if (m->has_disp && (m->imm < -32768 || m->imm > 65535) && !m->force_disp32) return false;
    if (m->force_disp32) return false;
    if (m->has_index) {
        if (m->idx_size != 2) return false;
        unsigned b = m->reg, ix = m->idx;
        if (b > ix) { unsigned t = b; b = ix; ix = t; }
        /* valid pairs: bx+si, bx+di, bp+si, bp+di */
        return (b == 3 && (ix == 6 || ix == 7)) || (b == 5 && (ix == 6 || ix == 7));
    }
    return m->reg == 3 || m->reg == 5 || m->reg == 6 || m->reg == 7;
}

static void x86_emit_mem16(X86AsmInsn *out, uint8_t reg, const X86AsmArg *m) {
    uint8_t rm;
    if (m->has_index) {
        unsigned b = m->reg, ix = m->idx;
        if (b > ix) { unsigned t = b; b = ix; ix = t; }
        rm = (uint8_t)(b == 3 ? (ix == 6 ? 0 : 1) : (ix == 6 ? 2 : 3));
    } else {
        rm = m->reg == 3 ? 7 : m->reg == 5 ? 6 : m->reg == 6 ? 4 : 5;
    }
    int32_t disp = m->has_disp ? m->imm : 0;
    uint8_t mod;
    if (m->has_disp && (disp < -128 || disp > 127)) mod = 2;
    else if (m->has_disp || (!m->has_index && m->reg == 5)) mod = 1;
    else mod = 0;
    x86_emit(out, (uint8_t)((mod << 6) | ((reg & 7u) << 3) | rm));
    if (mod == 1) x86_emit(out, (uint8_t)disp);
    else if (mod == 2) x86_emit16(out, (uint16_t)disp);
}

/* Emit a memory ModRM(+SIB+disp) for [base + index*scale + disp]. With no
 * index/disp this is the classic [reg] form (disp8=0 forced for ebp/r13). */
static void x86_emit_mem(X86AsmInsn *out, uint8_t reg, const X86AsmArg *m) {
    if (x86_mem16_native(m)) { x86_emit_mem16(out, reg, m); return; }
    if (m->abs_disp) {
        x86_emit(out, (uint8_t)(((reg & 7u) << 3) | 4u));
        x86_emit(out, 0x25);
        if (m->sym.len) x86_note_reloc(out, m->pc_disp ? X86_RELOC_PC32 : X86_RELOC_ABS32, m, out->len);
        x86_emit32(out, (uint32_t)m->imm);
        return;
    }
    if (m->rip_rel) {
        x86_emit(out, (uint8_t)(((reg & 7u) << 3) | 5u));
        if (m->sym.len) x86_note_reloc(out, X86_RELOC_PC32, m, out->len);
        x86_emit32(out, (uint32_t)m->imm);
        return;
    }
    if (m->no_base) {
        /* ModRM(mod=0, reg, rm=4=SIB), SIB(scale, index|none, base=5), disp32. */
        x86_emit(out, (uint8_t)(((reg & 7u) << 3) | 4u));
        uint8_t scalebits = m->scale == 8 ? 3 : m->scale == 4 ? 2 : m->scale == 2 ? 1 : 0;
        uint8_t index = m->has_index ? (uint8_t)(m->idx & 7u) : 4u;
        x86_emit(out, (uint8_t)((scalebits << 6) | (index << 3) | 5u));
        if (m->sym.len) x86_note_reloc(out, m->pc_disp ? X86_RELOC_PC32 : X86_RELOC_ABS32, m, out->len);
        x86_emit32(out, (uint32_t)m->imm);
        return;
    }
    uint8_t mod;
    int32_t disp = m->has_disp ? m->imm : 0;
    /* GAS folds disp8=0 away unless the base forces it (rbp/r13) or a
     * symbolic displacement forces a disp32 field for the reloc. */
    bool need_disp = m->has_disp || (m->reg & 7u) == 5 ||
                     m->force_disp32 || m->sym.len;
    if (need_disp && (m->force_disp32 || disp < -128 || disp > 127)) mod = 2;
    else if (need_disp) mod = 1;
    else mod = 0;
    bool need_sib = m->has_index || (m->reg & 7u) == 4;
    x86_emit(out, (uint8_t)((mod << 6) | ((reg & 7u) << 3) | (need_sib ? 4u : (m->reg & 7u))));
    if (need_sib) {
        /* scale encoding is log2(scale): 1->0, 2->1, 4->2, 8->3 */
        uint8_t scalebits = m->scale == 8 ? 3 : m->scale == 4 ? 2 : m->scale == 2 ? 1 : 0;
        uint8_t index = m->has_index ? (uint8_t)(m->idx & 7u) : 4u;
        x86_emit(out, (uint8_t)((scalebits << 6) | (index << 3) | (m->reg & 7u)));
    }
    if (mod == 1) x86_emit(out, (uint8_t)disp);
    else if (mod == 2) {
        if (m->sym.len) x86_note_reloc(out, m->pc_disp ? X86_RELOC_PC32 : X86_RELOC_ABS32, m, out->len);
        x86_emit32(out, (uint32_t)disp);
    }
}
/* imm32 fit for a 32-bit operand immediate.  GAS truncates to 32 bits, so
 * C-int semantics such as ~0xfa1e0ff3 (ibt.h endbr patch: -4195822836 as
 * int64, 0x05e1f00c as u32) are accepted as their truncated value. */
static bool x86_imm32_fits(int64_t v) {
    if (v >= -2147483648LL && v <= 4294967295LL) return true;
    int64_t se = (int64_t)(int32_t)(uint32_t)v;
    return v == se - 4294967296LL;
}

/* Segment (per-operand) + operand-size + REX prefixes, in encoding order. */
static void x86_prefix(X86AsmInsn *out, bool mode64, uint8_t size, uint8_t seg,
                       const X86AsmArg *regop, const X86AsmArg *rmop) {
    if (seg) x86_emit(out, seg);
    if (mode64 && rmop && rmop->kind == X86A_MEM && rmop->addr_size == 1) x86_emit(out, 0x67);
    if (s_enc_mode == 2) {
        /* .code16 defaults: 16-bit operand/addressing.  0x67 when the mem
         * operand cannot use native 16-bit addressing; 0x66 when the
         * effective operand size is 32-bit (explicit 'l' suffix or a
         * 32-bit register operand), not for 16-bit registers. */
        if (rmop && rmop->kind == X86A_MEM && !x86_mem16_native(rmop)) x86_emit(out, 0x67);
        /* Control/debug register moves are always 32-bit and take no
         * operand-size prefix (GAS emits 0F 20/22 without 0x66). */
        if ((regop && (regop->cr || regop->dr)) || (rmop && (rmop->cr || rmop->dr)))
            return;
        uint8_t eff = size;
        if (regop && regop->kind == X86A_REG && !regop->cr && !regop->dr) eff = regop->size;
        else if (rmop && rmop->kind == X86A_REG && !rmop->cr && !rmop->dr) eff = rmop->size;
        if (eff == 0) x86_emit(out, 0x66);
        return;
    }
    if (size == 2) x86_emit(out, 0x66);
    if (mode64) {
        unsigned rex = 0x40;
        if (size == 3) rex |= 8;
        /* Byte registers spl/bpl/sil/dil (4..7) need some REX byte present
         * or they encode as the legacy high-byte registers. */
        bool need_rex = rex != 0x40;
        /* Byte-register operands need a REX byte even when the nominal
         * operand size is not 1 (movzbl %sil, %ecx: dest is 32-bit). */
        if (regop && regop->kind == X86A_REG && regop->size == 1 && !regop->high_byte && regop->reg >= 4 && regop->reg <= 7) need_rex = true;
        if (rmop && rmop->kind == X86A_REG && rmop->size == 1 && !rmop->high_byte && rmop->reg >= 4 && rmop->reg <= 7) need_rex = true;
        if (size == 1 && rmop && rmop->kind == X86A_MEM && rmop->reg >= 4 && rmop->reg <= 7) need_rex = true;
        if (regop && regop->kind == X86A_REG && regop->reg >= 8 && regop->reg < 16) rex |= 4;
        if (rmop) {
            if (rmop->kind == X86A_REG && rmop->reg >= 8 && rmop->reg < 16) rex |= 1;
            if (rmop->kind == X86A_MEM) {
                if (rmop->reg >= 8 && rmop->reg < 16) rex |= 1;
                if (rmop->has_index && rmop->idx >= 8 && rmop->idx < 16) rex |= 2;
            }
        }
        if (need_rex || rex != 0x40) x86_emit(out, (uint8_t)rex);
    }
}
static bool x86_is_seg_reg(const X86AsmArg *a) {
    return a && a->kind == X86A_REG && a->reg >= 16 && a->reg < 22;
}

/* Condition-code suffix to opcode index 0..15 (o,no,b,ae,e,ne,be,a,s,ns,
 * p,np,l,ge,le,g), accepting the usual aliases (z=e, nz=ne, c=b, ...). */
static int x86_cc_index(CfStr cc) {
    static const char *const names[] = {
        "o", "no", "b", "ae", "e", "ne", "be", "a",
        "s", "ns", "p", "np", "l", "ge", "le", "g",
    };
    static const struct { const char *alias; int code; } aliases[] = {
        {"c", 2}, {"nae", 2}, {"nb", 3}, {"nc", 3}, {"z", 4}, {"nz", 5},
        {"na", 6}, {"nbe", 7}, {"pe", 10}, {"po", 11}, {"nge", 12},
        {"nl", 13}, {"ng", 14}, {"nle", 15},
    };
    for (unsigned i = 0; i < 16; i++)
        if (cf_str_eq(cc, cf_str_cstr(names[i]))) return (int)i;
    for (unsigned i = 0; i < sizeof(aliases) / sizeof(aliases[0]); i++)
        if (cf_str_eq(cc, cf_str_cstr(aliases[i].alias))) return aliases[i].code;
    return -1;
}

static bool x86_asm_is(CfStr m, const char *name) {
    size_t n = strlen(name);
    return m.len == n && !memcmp(m.ptr, name, n);
}

/* SSE (xmm) encodings used by kernel .S files (vDSO ChaCha).  AT&T
 * operand order: src in args[0], dst in args[1] for loads/binary ops;
 * stores take the xmm source in args[0]. */
static bool x86_asm_encode_sse(CfStr mnemonic, const X86AsmArg *args, unsigned nargs,
                               X86AsmInsn *out, bool mode64) {
    const X86AsmArg *a0 = nargs > 0 ? &args[0] : NULL;
    const X86AsmArg *a1 = nargs > 1 ? &args[1] : NULL;
    const X86AsmArg *a2 = nargs > 2 ? &args[2] : NULL;
    CfStr m = mnemonic;
    /* parity with the main impl's movabs normalization */
    if (x86_asm_is(m, "movabs")) m = CF_STR_LIT("mov");
    /* strip size suffix for the table lookups below (movaps etc. have no
     * GP size suffix; paddd/pslld end in d which is part of the name) */
    bool is_imm_shift = false;
    static const struct { const char *name; uint8_t pfx, op2; } binops[] = {
        {"movaps", 0x00, 0x28}, {"movapd", 0x66, 0x28},
        {"movups", 0x00, 0x10}, {"movupd", 0x66, 0x10},
        {"movdqa", 0x66, 0x6F}, {"movdqu", 0xF3, 0x6F},
        {"pxor", 0x66, 0xEF}, {"por", 0x66, 0xEB}, {"pand", 0x66, 0xDB},
        {"pandn", 0x66, 0xDF}, {"paddd", 0x66, 0xFE}, {"paddq", 0x66, 0xD4},
        {"paddb", 0x66, 0xFC}, {"paddw", 0x66, 0xFD},
        {"psubd", 0x66, 0xFA}, {"psubq", 0x66, 0xFB},
        {"pslld", 0x66, 0xF2}, {"psllq", 0x66, 0xF3}, {"psllw", 0x66, 0xF1},
        {"psrld", 0x66, 0xD2}, {"psrlq", 0x66, 0xD3}, {"psrlw", 0x66, 0xD1},
        {"movhlps", 0x00, 0x12}, {"movlhps", 0x00, 0x16},
        {"movlps", 0x00, 0x12}, {"movhps", 0x00, 0x16},
        {"movsldup", 0xF3, 0x12}, {"movshdup", 0xF3, 0x16},
        {"movddup", 0xF2, 0x12},
    };
    uint8_t pfx = 0, op2 = 0;
    bool store = false, found = false;
    for (unsigned i = 0; i < sizeof(binops) / sizeof(binops[0]); i++) {
        if (!x86_asm_is(m, binops[i].name)) continue;
        pfx = binops[i].pfx;
        op2 = binops[i].op2;
        found = true;
        break;
    }
    bool is_pshufd = x86_asm_is(m, "pshufd") || x86_asm_is(m, "pshufhw") ||
                     x86_asm_is(m, "pshuflw");
    if (x86_asm_is(m, "pshufd")) pfx = 0x66;
    else if (x86_asm_is(m, "pshufhw")) pfx = 0xF3;
    else if (x86_asm_is(m, "pshuflw")) pfx = 0xF2;
    bool is_movq = x86_asm_is(m, "movq");
    uint8_t shift_sub = 0, shift_op2 = 0;
    static const struct { const char *name; uint8_t op2, sub; } ishifts[] = {
        {"psrlw", 0x71, 2}, {"psraw", 0x71, 4}, {"psllw", 0x71, 6},
        {"psrld", 0x72, 2}, {"psrad", 0x72, 4}, {"pslld", 0x72, 6},
        {"psrlq", 0x73, 2}, {"psrldq", 0x73, 3}, {"psllq", 0x73, 6}, {"pslldq", 0x73, 7},
    };
    for (unsigned i = 0; i < sizeof(ishifts) / sizeof(ishifts[0]); i++) {
        if (!x86_asm_is(m, ishifts[i].name)) continue;
        /* immediate-count forms: pslld $imm, %xmm (AT&T order) */
        if (a0 && a0->kind == X86A_IMM && a1 && a1->xmm) {
            is_imm_shift = true;
            shift_op2 = ishifts[i].op2;
            shift_sub = ishifts[i].sub;
            pfx = 0x66;
            found = true;
        }
        break;
    }
    if (!found && !is_pshufd && !is_movq) return false;
    if (!a0) return false;
    /* direction: store when a0 is xmm reg and a1 is memory (movaps etc.) */
    if (!is_imm_shift && !is_pshufd && !is_movq && a0->kind == X86A_REG && a0->xmm &&
        a1 && a1->kind == X86A_MEM) {
        store = true;
        if (x86_asm_is(m, "movaps") || x86_asm_is(m, "movapd")) op2 |= 1;
        else if (x86_asm_is(m, "movups") || x86_asm_is(m, "movupd")) op2 |= 1;
        else if (x86_asm_is(m, "movdqa")) op2 = 0x7F;
        else if (x86_asm_is(m, "movdqu")) op2 = 0x7F;
        else if (x86_asm_is(m, "movlps")) op2 = 0x13;
        else if (x86_asm_is(m, "movhps")) op2 = 0x17;
        else return false;
    }
    /* REX (no W except movq gp<->xmm which sets it below) */
    unsigned rex = 0x40;
    const X86AsmArg *regop = store ? a0 : a1;
    const X86AsmArg *rmop = store ? a1 : a0;
    if (is_pshufd && a0 && a0->kind == X86A_IMM && a2) { regop = a2; rmop = a1; }
    if (mode64) {
        if (regop && regop->kind == X86A_REG && regop->reg >= 8 && regop->reg < 16) rex |= 4;
        if (rmop) {
            if (rmop->kind == X86A_REG && rmop->reg >= 8 && rmop->reg < 16) rex |= 1;
            if (rmop->kind == X86A_MEM) {
                if (rmop->reg >= 8 && rmop->reg < 16) rex |= 1;
                if (rmop->has_index && rmop->idx >= 8 && rmop->idx < 16) rex |= 2;
            }
        }
        bool gp_movq = is_movq && ((a0->kind == X86A_REG && !a0->xmm) || (a1 && a1->kind == X86A_REG && !a1->xmm));
        if (gp_movq) rex |= 8;
    }
    if (is_movq) {
        bool rexw = false;
        if (a0->xmm && a1 && a1->kind == X86A_MEM) { pfx = 0x66; op2 = 0xD6; regop = a0; rmop = a1; }
        else if (a0->kind == X86A_MEM && a1 && a1->xmm) { pfx = 0xF3; op2 = 0x7E; regop = a1; rmop = a0; }
        else if (a0->kind == X86A_REG && !a0->xmm && a1 && a1->xmm) { pfx = 0x66; op2 = 0x6E; regop = a1; rmop = a0; rexw = true; }
        else if (a0->xmm && a1 && a1->kind == X86A_REG && !a1->xmm) { pfx = 0x66; op2 = 0x7E; regop = a0; rmop = a1; rexw = true; }
        else if (a0->xmm && a1 && a1->xmm) { pfx = 0x66; op2 = 0xD6; regop = a0; rmop = a1; }
        else return false;
        rex = 0x40;
        if (mode64) {
            if (rexw) rex |= 8;
            if (regop->kind == X86A_REG && regop->reg >= 8 && regop->reg < 16) rex |= 4;
            if (rmop->kind == X86A_REG && rmop->reg >= 8 && rmop->reg < 16) rex |= 1;
            if (rmop->kind == X86A_MEM) {
                if (rmop->reg >= 8 && rmop->reg < 16) rex |= 1;
                if (rmop->has_index && rmop->idx >= 8 && rmop->idx < 16) rex |= 2;
            }
        }
    }
    if (pfx) x86_emit(out, pfx);
    if (mode64 && rex != 0x40) x86_emit(out, (uint8_t)rex);
    x86_emit(out, 0x0F);
    if (is_imm_shift) {
        if (a0->imm64 < -128 || a0->imm64 > 255) return false;
        x86_emit(out, shift_op2);
        x86_emit_modrm(out, shift_sub, a1->reg);
        x86_emit(out, (uint8_t)a0->imm64);
        return true;
    }
    if (is_pshufd) {
        /* AT&T order: pshufd $imm, src, dst */
        if (!a0 || !a1 || !a2 || a0->kind != X86A_IMM) return false;
        if (a0->imm64 < -128 || a0->imm64 > 255) return false;
        x86_emit(out, 0x70);
        if (a1->kind == X86A_MEM) x86_emit_mem(out, a2->reg, a1);
        else if (a1->kind == X86A_REG) x86_emit_modrm(out, a2->reg, a1->reg);
        else return false;
        x86_emit(out, (uint8_t)a0->imm64);
        return true;
    }
    x86_emit(out, op2);
    if (!regop || !rmop) return false;
    if (rmop->kind == X86A_MEM) x86_emit_mem(out, regop->reg, rmop);
    else if (rmop->kind == X86A_REG) x86_emit_modrm(out, regop->reg, rmop->reg);
    else return false;
    return true;
}

static bool x86_asm_encode_impl(CfStr mnemonic, const X86AsmArg *args, unsigned nargs,
                                X86AsmInsn *out, int mode) {
    bool mode64 = mode == 1;
    bool mode16 = mode == 2;
    s_enc_mode = mode;
    out->len = 0;
    out->reloc_width = 4;
    out->reloc_pc_disp = false;
    if (mode16) {
        for (unsigned i = 0; i < nargs; i++)
            if ((args[i].size == 3 && !args[i].cr && !args[i].dr) || args[i].xmm) return false;
    }
    if (mode != 1) {
        /* No extended (r8-r15) registers outside 64-bit mode; GAS rejects
         * them ("bad register name") rather than encoding %rax as %eax. */
        for (unsigned i = 0; i < nargs; i++) {
            const X86AsmArg *a = &args[i];
            if (a->xmm) continue;
            if (a->kind == X86A_REG && !a->cr && !a->dr) {
                if (a->reg >= 8 && a->reg < 16) return false;
                if (mode == 0 && a->size == 3) return false;
            }
            if (a->kind == X86A_MEM) {
                if (a->reg >= 8 && a->reg < 16) return false;
                if (a->has_index && a->idx >= 8 && a->idx < 16) return false;
                if (mode == 0 && (a->base_size == 3 || a->idx_size == 3)) return false;
            }
        }
    }
    if (mode64) {
        /* Mixing a high-byte register (%ah..%bh, which forbids any REX)
         * with an operand that requires REX is an error in GAS. */
        bool has_high = false, needs_rex = false;
        for (unsigned i = 0; i < nargs; i++) {
            const X86AsmArg *a = &args[i];
            if (a->kind == X86A_REG && !a->cr && !a->dr) {
                if (a->high_byte) has_high = true;
                if ((a->reg >= 8 && a->reg < 16) || a->size == 3 ||
                    (a->size == 1 && !a->high_byte && a->reg >= 4 && a->reg <= 7))
                    needs_rex = true;
            }
            if (a->kind == X86A_MEM &&
                ((a->reg >= 8 && a->reg < 16) ||
                 (a->has_index && a->idx >= 8 && a->idx < 16)))
                needs_rex = true;
        }
        if (has_high && needs_rex) return false;
    }
    out->reloc_kind = X86_RELOC_NONE;
    out->reloc_off = 0;
    out->reloc_irlabel = 0;
    out->reloc_imm = 0;
    out->reloc_sym = (CfStr){0};
    CfStr m = mnemonic;
    bool movabs = x86_asm_is(m, "movabs") || x86_asm_is(m, "movabsq");
    if (movabs) m = CF_STR_LIT("mov");
    const X86AsmArg *a0 = nargs > 0 ? &args[0] : NULL;
    const X86AsmArg *a1 = nargs > 1 ? &args[1] : NULL;
    const X86AsmArg *a2 = nargs > 2 ? &args[2] : NULL;
    if ((a0 && a0->xmm) || (a1 && a1->xmm))
        return x86_asm_encode_sse(mnemonic, args, nargs, out, mode64);

    /* --- String operations (implicit operands, optional size suffix) --- */
    {
        static const struct { const char *name; uint8_t b, w; } strs[] = {
            {"movs", 0xA4, 0xA5}, {"stos", 0xAA, 0xAB}, {"lods", 0xAC, 0xAD},
            {"scas", 0xAE, 0xAF}, {"cmps", 0xA6, 0xA7}, {"ins", 0x6C, 0x6D},
            {"outs", 0x6E, 0x6F},
        };
        for (unsigned i = 0; i < sizeof(strs) / sizeof(strs[0]); i++) {
            size_t n = strlen(strs[i].name);
            /* With register operands these mnemonics are the movsx/movzx
             * sign/zero-extend forms (movsb/movsw/movsl), not string ops. */
            bool reg_op = (a0 && a0->kind == X86A_REG) || (a1 && a1->kind == X86A_REG);
            if (reg_op) break;
            if (m.len == n && !memcmp(m.ptr, strs[i].name, n)) {
                x86_emit(out, strs[i].w); return true;
            }
            if (m.len == n + 1 && !memcmp(m.ptr, strs[i].name, n)) {
                char sfx = m.ptr[n];
                /* Only b/w/l/q are size suffixes; anything else (e.g. the
                 * 'x' in movsx/movsxd) is a different instruction entirely. */
                if (sfx != 'b' && sfx != 'w' && sfx != 'l' && sfx != 'q') continue;
                uint8_t sz = sfx == 'b' ? 1 : sfx == 'w' ? 2 : sfx == 'q' ? 3 : 0;
                if (mode16 ? sz == 0 : sz == 2) x86_emit(out, 0x66);
                if (mode64 && sz == 3) x86_emit(out, 0x48);
                x86_emit(out, sz == 1 ? strs[i].b : strs[i].w);
                return true;
            }
        }
    }

    /* setcc/setb and cmovb: the trailing 'b' is the condition, not a size. */
    if (m.len >= 4 && !memcmp(m.ptr, "set", 3)) {
        int ci = x86_cc_index(cf_str(m.ptr + 3, m.len - 3));
        if (ci >= 0) {
            unsigned i = (unsigned)ci;
            if (!a0) return false;
            if (a0->kind == X86A_REG) {
                x86_prefix(out, mode64, 1, 0, NULL, a0);
                x86_emit(out, 0x0F); x86_emit(out, (uint8_t)(0x90 + i));
                x86_emit_modrm(out, 0, a0->reg);
                return true;
            }
            if (a0->kind == X86A_MEM) {
                x86_prefix(out, mode64, 1, a0->seg, NULL, a0);
                x86_emit(out, 0x0F); x86_emit(out, (uint8_t)(0x90 + i));
                x86_emit_mem(out, 0, a0);
                return true;
            }
            return false;
        }
    }
    if (x86_asm_is(m, "cmovb")) {
        if (!a0 || !a1) return false;
        if (a0->kind == X86A_REG && a1->kind == X86A_REG) {
            x86_prefix(out, mode64, a1->size, 0, a1, a0);
            x86_emit(out, 0x0F); x86_emit(out, 0x42);
            x86_emit_modrm(out, a1->reg, a0->reg);
            return true;
        }
        if (a0->kind == X86A_MEM && a1->kind == X86A_REG) {
            x86_prefix(out, mode64, a1->size, a0->seg, a1, a0);
            x86_emit(out, 0x0F); x86_emit(out, 0x42);
            x86_emit_mem(out, a1->reg, a0);
            return true;
        }
        return false;
    }

    /* cmpxchg8b/16b carry a size digit that must not be suffix-stripped. */
    if (x86_asm_is(m, "cmpxchg8b") || x86_asm_is(m, "cmpxchg16b")) {
        if (!a0 || a0->kind != X86A_MEM) return false;
        x86_prefix(out, mode64, x86_asm_is(m, "cmpxchg16b") && mode64 ? 3 : 0, a0->seg, NULL, a0);
        x86_emit(out, 0x0F); x86_emit(out, 0xC7);
        x86_emit_mem(out, 1, a0);
        return true;
    }

    /* --- jmp/jcc/call before suffix stripping: "call" ends in 'l' and
     * "jb" in 'b', which the strip below would mangle. --- */
    if (!movabs && m.len >= 2 && m.ptr[0] == 'j' && !x86_asm_is(m, "jmp") && !x86_asm_is(m, "jmpq")) {
        int ci = x86_cc_index(cf_str(m.ptr + 1, m.len - 1));
        if (ci >= 0 && a0 && (a0->kind == X86A_LABEL || a0->kind == X86A_IRLABEL)) {
            x86_emit(out, 0x0F); x86_emit(out, (uint8_t)(0x80 + ci));
            if (mode16) {
                x86_emit16(out, 0);
                x86_note_reloc(out, X86_RELOC_PC16, a0, (uint8_t)(out->len - 2));
                out->reloc_width = 2;
            } else {
                x86_emit32(out, 0);
                x86_note_reloc(out, X86_RELOC_PC32, a0, (uint8_t)(out->len - 4));
            }
            return true;
        }
    }
    if ((x86_asm_is(m, "ljmp") || x86_asm_is(m, "ljmpl") || x86_asm_is(m, "ljmpw")) &&
        a0 && a0->kind == X86A_MEM) {
        /* Far jump through memory: FF /5 (ljmpl *mem in reboot.c). */
        bool w16 = x86_asm_is(m, "ljmpw") || (x86_asm_is(m, "ljmp") && mode16);
        x86_prefix(out, mode64, w16 ? 2 : 0, a0->seg, NULL, a0);
        x86_emit(out, 0xFF);
        x86_emit_mem(out, 5, a0);
        return true;
    }
    if ((x86_asm_is(m, "lcall") || x86_asm_is(m, "lcalll") || x86_asm_is(m, "lcallw")) &&
        a0 && a0->kind == X86A_MEM) {
        /* Far call through memory: FF /3 (lcallw *mem in pm.c). */
        bool w16 = x86_asm_is(m, "lcallw") || (x86_asm_is(m, "lcall") && mode16);
        x86_prefix(out, mode64, w16 ? 2 : 0, a0->seg, NULL, a0);
        x86_emit(out, 0xFF);
        x86_emit_mem(out, 3, a0);
        return true;
    }
    if (x86_asm_is(m, "ljmpw") || x86_asm_is(m, "ljmpl") ||
        (x86_asm_is(m, "ljmp") && a0 && a0->kind == X86A_IMM)) {
        /* Far jump immediate: EA offset, seg.  AT&T order $seg, $target. */
        if (!a0 || !a1 || a0->kind != X86A_IMM) return false;
        if (a1->kind != X86A_LABEL && a1->kind != X86A_IRLABEL && a1->kind != X86A_IMM) return false;
        bool w16 = x86_asm_is(m, "ljmpw") || (mode16 && !x86_asm_is(m, "ljmpl"));
        if (mode16 && !w16) x86_emit(out, 0x66);
        if (!mode16 && w16) x86_emit(out, 0x66);
        x86_emit(out, 0xEA);
        if (w16) {
            if (a1->kind == X86A_IMM) {
                x86_emit16(out, (uint16_t)a1->imm64);
            } else {
                x86_emit16(out, 0);
                x86_note_reloc(out, X86_RELOC_ABS16, a1, (uint8_t)(out->len - 2));
                out->reloc_width = 2;
            }
        } else {
            if (a1->kind == X86A_IMM) {
                x86_emit32(out, (uint32_t)a1->imm64);
            } else {
                x86_emit32(out, 0);
                x86_note_reloc(out, X86_RELOC_ABS32, a1, (uint8_t)(out->len - 4));
            }
        }
        x86_emit16(out, (uint16_t)a0->imm64);
        return true;
    }
    if (x86_asm_is(m, "jmp") || x86_asm_is(m, "call") ||
        x86_asm_is(m, "jmpq") || x86_asm_is(m, "callq")) {
        if (!a0) return false;
        bool call = x86_asm_is(m, "call") || x86_asm_is(m, "callq");
        if ((a0->kind == X86A_LABEL || a0->kind == X86A_IRLABEL)) {
            x86_emit(out, call ? 0xE8 : 0xE9);
            if (mode16) {
                x86_emit16(out, 0);
                x86_note_reloc(out, X86_RELOC_PC16, a0, (uint8_t)(out->len - 2));
                out->reloc_width = 2;
            } else {
                x86_emit32(out, 0);
                x86_note_reloc(out, call ? X86_RELOC_PLT32 : X86_RELOC_PC32, a0,
                               (uint8_t)(out->len - 4));
            }
            return true;
        }
        if (a0->kind == X86A_REG) {
            x86_prefix(out, mode64, 3, 0, NULL, a0);
            x86_emit(out, 0xFF);
            x86_emit_modrm(out, call ? 2 : 4, a0->reg);
            return true;
        }
        if (a0->kind == X86A_MEM) {
            x86_prefix(out, mode64, 3, a0->seg, NULL, a0);
            x86_emit(out, 0xFF);
            x86_emit_mem(out, call ? 2 : 4, a0);
            return true;
        }
        return false;
    }

    /* fnstsw %ax is the register form (DF E0); the memory form is DF /7
     * in the x87 table below. */
    if ((x86_asm_is(m, "fnstsw") || x86_asm_is(m, "fstsw")) &&
        (nargs == 0 || (nargs == 1 && a0 && a0->kind == X86A_REG && a0->reg == 0))) {
        if (x86_asm_is(m, "fstsw")) x86_emit(out, 0x9B);   /* WAIT prefix (GAS fstsw) */
        x86_emit(out, 0xDF); x86_emit(out, 0xE0); return true;
    }

    /* x87 register operands (%st / %st(i), regs 32+i): single-operand forms
     * operate on ST(i) with ST as the other side; two-operand pop forms are
     * AT&T order (source %st, destination %st(i)). */
    if (a0 && a0->kind == X86A_REG && a0->reg >= 32 && a0->reg < 40) {
        uint8_t i = (uint8_t)(a0->reg - 32);
        if (nargs == 1) {
            static const struct { const char *name; uint8_t op, base; } xr1[] = {
                {"fld", 0xD9, 0xC0}, {"fxch", 0xD9, 0xC8},
                {"fst", 0xDD, 0xD0}, {"fstp", 0xDD, 0xD8}, {"ffree", 0xDD, 0xC0},
                {"fadd", 0xD8, 0xC0}, {"fmul", 0xD8, 0xC8}, {"fcom", 0xD8, 0xD0}, {"fcomp", 0xD8, 0xD8},
                {"fsub", 0xD8, 0xE0}, {"fsubr", 0xD8, 0xE8}, {"fdiv", 0xD8, 0xF0}, {"fdivr", 0xD8, 0xF8},
                {"fucom", 0xDD, 0xE0}, {"fucomp", 0xDD, 0xE8},
                {"fucomip", 0xDF, 0xE8}, {"fcomip", 0xDF, 0xF0},
            };
            for (unsigned t = 0; t < sizeof(xr1) / sizeof(xr1[0]); t++)
                if (x86_asm_is(m, xr1[t].name)) {
                    x86_emit(out, xr1[t].op);
                    x86_emit(out, (uint8_t)(xr1[t].base + i));
                    return true;
                }
            return false;
        }
        if (nargs == 2 && a1 && a1->kind == X86A_REG && a1->reg >= 32 && a1->reg < 40) {
            uint8_t dst = (uint8_t)(a1->reg - 32);
            if (i == 0) {
                if (x86_asm_is(m, "faddp"))  { x86_emit(out, 0xDE); x86_emit(out, (uint8_t)(0xC0 + dst)); return true; }
                if (x86_asm_is(m, "fmulp"))  { x86_emit(out, 0xDE); x86_emit(out, (uint8_t)(0xC8 + dst)); return true; }
                if (x86_asm_is(m, "fsubp"))  { x86_emit(out, 0xDE); x86_emit(out, (uint8_t)(0xE0 + dst)); return true; }
                if (x86_asm_is(m, "fsubrp")) { x86_emit(out, 0xDE); x86_emit(out, (uint8_t)(0xE8 + dst)); return true; }
                if (x86_asm_is(m, "fdivp"))  { x86_emit(out, 0xDE); x86_emit(out, (uint8_t)(0xF0 + dst)); return true; }
                if (x86_asm_is(m, "fdivrp")) { x86_emit(out, 0xDE); x86_emit(out, (uint8_t)(0xF8 + dst)); return true; }
            }
            return false;
        }
        if (nargs == 2 && a1 && a1->kind == X86A_REG && a1->reg == 32) {
            if (x86_asm_is(m, "fucomip")) { x86_emit(out, 0xDF); x86_emit(out, (uint8_t)(0xE8 + i)); return true; }
            if (x86_asm_is(m, "fcomip"))  { x86_emit(out, 0xDF); x86_emit(out, (uint8_t)(0xF0 + i)); return true; }
            return false;
        }
        return false;
    }
    if (x86_asm_is(m, "fcompp") && nargs == 0) { x86_emit(out, 0xDE); x86_emit(out, 0xD9); return true; }

    /* x87 fld/fst/fstp: suffixes are part of the mnemonic (fldl = DD /0
     * m64, fldt = DB /5 m80, bare fld = D9 /0 m32); handle pre-strip. */
    {
        static const struct { const char *name; uint8_t op, sub; } xf[] = {
            {"fld", 0xD9, 0}, {"flds", 0xD9, 0}, {"fldl", 0xDD, 0}, {"fldt", 0xDB, 5},
            {"fst", 0xD9, 2}, {"fsts", 0xD9, 2}, {"fstp", 0xD9, 3}, {"fstps", 0xD9, 3},
            {"fstpl", 0xDD, 3}, {"fstpt", 0xDB, 7},
            {"fnsave", 0xDD, 6}, {"frstor", 0xDD, 4},
            {"fadds", 0xD8, 0}, {"fmuls", 0xD8, 1}, {"fcoms", 0xD8, 2}, {"fcomps", 0xD8, 3},
            {"fsubs", 0xD8, 4}, {"fsubrs", 0xD8, 5}, {"fdivs", 0xD8, 6}, {"fdivrs", 0xD8, 7},
            {"faddl", 0xDC, 0}, {"fmull", 0xDC, 1}, {"fcoml", 0xDC, 2}, {"fcompl", 0xDC, 3},
            {"fsubl", 0xDC, 4}, {"fsubrl", 0xDC, 5}, {"fdivl", 0xDC, 6}, {"fdivrl", 0xDC, 7},
            {"fild", 0xDF, 0}, {"filds", 0xDF, 0}, {"fildl", 0xDB, 0}, {"fildq", 0xDF, 5}, {"fildll", 0xDF, 5},
            {"fist", 0xDF, 2}, {"fists", 0xDF, 2}, {"fistl", 0xDB, 2}, {"fistq", 0xDF, 3}, {"fistll", 0xDF, 3},
            {"fistp", 0xDF, 3}, {"fistps", 0xDF, 3}, {"fistpl", 0xDB, 3}, {"fistpq", 0xDF, 7}, {"fistpll", 0xDF, 7},
            {"fnstsw", 0xDD, 7}, {"fstsw", 0xDD, 7},
            {"fnstcw", 0xD9, 7}, {"fstcw", 0xD9, 7}, {"fldcw", 0xD9, 5},
            {"fnstenv", 0xD9, 6}, {"fstenv", 0xD9, 6},
        };
        for (unsigned i = 0; i < sizeof(xf) / sizeof(xf[0]); i++) {
            if (!x86_asm_is(m, xf[i].name)) continue;
            if (!a0 || a0->kind != X86A_MEM) return false;
            /* fstcw/fstenv/fstsw (no 'n') carry a WAIT prefix in GAS. */
            if (!strcmp(xf[i].name, "fstcw") || !strcmp(xf[i].name, "fstenv") ||
                !strcmp(xf[i].name, "fstsw")) x86_emit(out, 0x9B);
            x86_prefix(out, mode64, s_enc_mode == 2 ? 2 : 0, a0->seg, NULL, a0);
            x86_emit(out, xf[i].op);
            x86_emit_mem(out, xf[i].sub, a0);
            return true;
        }
    }

    /* prefetchw ends in 'w'; handle before stripping (0F 0D /1). */
    if (x86_asm_is(m, "prefetchw")) {
        if (!a0) return false;
        x86_emit(out, 0x0F); x86_emit(out, 0x0D);
        if (a0->kind == X86A_MEM) x86_emit_mem(out, 1, a0);
        else if (a0->kind == X86A_REG) x86_emit_modrm(out, 1, a0->reg);
        else return false;
        return true;
    }

    /* verw ends in 'w' but is not size-suffixed; handle before stripping. */
    if (x86_asm_is(m, "verw")) {
        if (!a0) return false;
        x86_emit(out, 0x0F); x86_emit(out, 0x00);
        if (a0->kind == X86A_REG) x86_emit_modrm(out, 5, a0->reg);
        else if (a0->kind == X86A_MEM) x86_emit_mem(out, 5, a0);
        else return false;
        return true;
    }

    /* xlatb: 'b' is not a size suffix (implicit operand). */
    if (x86_asm_is(m, "xlatb") || x86_asm_is(m, "xlat")) {
        if (a0 && a0->kind == X86A_MEM) {
            if (a0->seg) x86_emit(out, a0->seg);
        } else if (a0) return false;
        x86_emit(out, 0xD7);
        return true;
    }

    /* arpl ends in 'l' but carry no size suffix; handle before stripping
     * (not supported in 64-bit mode, like GAS). */
    if (x86_asm_is(m, "arpl")) {
        if (mode64) return false;
        if (!a0 || !a1 || a0->kind != X86A_REG ||
            (a1->kind != X86A_MEM && a1->kind != X86A_REG)) return false;
        x86_prefix(out, mode64, 0, a1->kind == X86A_MEM ? a1->seg : 0, a0, a1);
        x86_emit(out, 0x63);
        if (a1->kind == X86A_MEM) x86_emit_mem(out, a0->reg, a1);
        else x86_emit_modrm(out, a0->reg, a1->reg);
        return true;
    }

    /* lsl/lar end in 'l' but carry no size suffix; handle before stripping.
     * LSL/LAR r16, r/m16: 0F 03 /r and 0F 02 /r (dest is the reg operand). */
    if (x86_asm_is(m, "lsl") || x86_asm_is(m, "lar")) {
        if (!a0 || !a1 || a1->kind != X86A_REG ||
            (a0->kind != X86A_MEM && a0->kind != X86A_REG)) return false;
        x86_prefix(out, mode64, a1->size, a0->kind == X86A_MEM ? a0->seg : 0, a1, a0);
        x86_emit(out, 0x0F);
        x86_emit(out, x86_asm_is(m, "lar") ? 0x02 : 0x03);
        if (a0->kind == X86A_MEM) x86_emit_mem(out, a1->reg, a0);
        else x86_emit_modrm(out, a1->reg, a0->reg);
        return true;
    }

    /* Optional size suffix. */
    uint8_t size = 0;
    bool had_suffix = false;
    if (m.len > 1 && !x86_asm_is(m, "sbb") && !x86_asm_is(m, "sub") && !x86_asm_is(m, "mul") &&
        !(m.len >= 5 && !memcmp(m.ptr, "cmov", 4)) &&
        !x86_asm_is(m, "syscall") && !x86_asm_is(m, "vmcall") && !x86_asm_is(m, "vmmcall") &&
        !x86_asm_is(m, "imul") && !x86_asm_is(m, "shl") && !x86_asm_is(m, "sal") &&
        !x86_asm_is(m, "rol") && !x86_asm_is(m, "rcl") && !x86_asm_is(m, "cbw") &&
        !x86_asm_is(m, "clwb")) {
        char last = m.ptr[m.len - 1];
        if (last == 'b') { size = 1; m.len--; had_suffix = true; }
        else if (last == 'w') { size = 2; m.len--; had_suffix = true; }
        else if (last == 'l') { size = 0; m.len--; had_suffix = true; }
        else if (last == 'q' && mode64) { size = 3; m.len--; had_suffix = true; }
    }
    /* No suffix: GAS infers operand size from the destination register
     * operand (last by AT&T convention), falling back to earlier
     * register operands (byte/word regs select 8/16-bit forms, e.g.
     * cmp %dil, %sil; shift counts in %cl do not size the operation). */
    if (!had_suffix && size == 0) {
        const X86AsmArg *ops[3] = {a2, a1, a0};
        for (int oi = 0; oi < 3; oi++) {
            const X86AsmArg *op = ops[oi];
            if (op && op->kind == X86A_REG && !op->cr && !op->dr) {
                size = op->size;
                break;
            }
        }
    }

    /* --- No-operand instructions --- */
    if (x86_asm_is(m, "pusha") || x86_asm_is(m, "popa")) {
        if (mode64) return false;
        /* operand size: pusha/pushaw word, pushal doubleword; in .code16
         * the 66 prefix flips to 32-bit, in 32-bit mode to 16-bit */
        bool want66 = mode16 ? (had_suffix && size == 0) : (had_suffix && size == 2);
        if (want66) x86_emit(out, 0x66);
        x86_emit(out, x86_asm_is(m, "pusha") ? 0x60 : 0x61);
        return true;
    }
    if (x86_asm_is(m, "nop"))    { x86_emit(out, 0x90); return true; }
    if (x86_asm_is(m, "clc"))    { x86_emit(out, 0xF8); return true; }
    if (x86_asm_is(m, "stc"))    { x86_emit(out, 0xF9); return true; }
    if (x86_asm_is(m, "cmc"))    { x86_emit(out, 0xF5); return true; }
    if (x86_asm_is(m, "cld"))    { x86_emit(out, 0xFC); return true; }
    if (x86_asm_is(m, "std"))    { x86_emit(out, 0xFD); return true; }
    if (x86_asm_is(m, "cli"))    { x86_emit(out, 0xFA); return true; }
    if (x86_asm_is(m, "sti"))    { x86_emit(out, 0xFB); return true; }
    if (x86_asm_is(m, "hlt"))    { x86_emit(out, 0xF4); return true; }
    if (x86_asm_is(m, "pause"))  { x86_emit(out, 0xF3); x86_emit(out, 0x90); return true; }
    if (x86_asm_is(m, "cpuid"))  { x86_emit(out, 0x0F); x86_emit(out, 0xA2); return true; }
    if (x86_asm_is(m, "rdtsc"))  { x86_emit(out, 0x0F); x86_emit(out, 0x31); return true; }
    if (x86_asm_is(m, "rdtscp")) { x86_emit(out, 0x0F); x86_emit(out, 0x01); x86_emit(out, 0xF9); return true; }
    if (x86_asm_is(m, "ud2"))    { x86_emit(out, 0x0F); x86_emit(out, 0x0B); return true; }
    if (x86_asm_is(m, "rdpmc"))  { x86_emit(out, 0x0F); x86_emit(out, 0x33); return true; }
    if (x86_asm_is(m, "vmcall"))   { x86_emit(out, 0x0F); x86_emit(out, 0x01); x86_emit(out, 0xC1); return true; }
    if (x86_asm_is(m, "vmlaunch")) { x86_emit(out, 0x0F); x86_emit(out, 0x01); x86_emit(out, 0xC2); return true; }
    if (x86_asm_is(m, "vmresume")) { x86_emit(out, 0x0F); x86_emit(out, 0x01); x86_emit(out, 0xC3); return true; }
    if (x86_asm_is(m, "vmmcall"))  { x86_emit(out, 0x0F); x86_emit(out, 0x01); x86_emit(out, 0xD9); return true; }
    if (x86_asm_is(m, "vmxoff"))   { x86_emit(out, 0x0F); x86_emit(out, 0x01); x86_emit(out, 0xC4); return true; }
    if (x86_asm_is(m, "fwait"))    { x86_emit(out, 0x9B); return true; }
    if (x86_asm_is(m, "xgetbv"))   { x86_emit(out, 0x0F); x86_emit(out, 0x01); x86_emit(out, 0xD0); return true; }
    if (x86_asm_is(m, "xsetbv"))   { x86_emit(out, 0x0F); x86_emit(out, 0x01); x86_emit(out, 0xD1); return true; }
    if (x86_asm_is(m, "emms"))     { x86_emit(out, 0x0F); x86_emit(out, 0x77); return true; }
    if (x86_asm_is(m, "femms"))    { x86_emit(out, 0x0F); x86_emit(out, 0x0E); return true; }
    if (x86_asm_is(m, "cbw"))    { x86_emit(out, 0x66); x86_emit(out, 0x98); return true; }
    if (x86_asm_is(m, "cwde"))   { x86_emit(out, 0x98); return true; }
    if (x86_asm_is(m, "cdqe"))   { if (mode64) x86_emit(out, 0x48); x86_emit(out, 0x98); return true; }
    if (x86_asm_is(m, "fninit") || x86_asm_is(m, "finit")) { x86_emit(out, 0xDB); x86_emit(out, 0xE3); return true; }
    if (x86_asm_is(m, "fnclex") || x86_asm_is(m, "fclex")) { x86_emit(out, 0xDB); x86_emit(out, 0xE2); return true; }
    if (x86_asm_is(m, "int3"))   { x86_emit(out, 0xCC); return true; }
    if (x86_asm_is(m, "rdmsr"))  { x86_emit(out, 0x0F); x86_emit(out, 0x32); return true; }
    if (x86_asm_is(m, "wrmsr"))  { x86_emit(out, 0x0F); x86_emit(out, 0x30); return true; }
    if (x86_asm_is(m, "wbinvd")) { x86_emit(out, 0x0F); x86_emit(out, 0x09); return true; }
    if (x86_asm_is(m, "pushf") || x86_asm_is(m, "pushfq"))  { if ((mode16 && had_suffix && size == 0) || (!mode16 && had_suffix && size == 2)) x86_emit(out, 0x66); x86_emit(out, 0x9C); return true; }
    if (x86_asm_is(m, "popf") || x86_asm_is(m, "popfq"))   { if ((mode16 && had_suffix && size == 0) || (!mode16 && had_suffix && size == 2)) x86_emit(out, 0x66); x86_emit(out, 0x9D); return true; }
    if (x86_asm_is(m, "lret"))   { if (mode64 && size == 3) x86_emit(out, 0x48); else if ((mode16 && had_suffix && size == 0) || (!mode16 && size == 2)) x86_emit(out, 0x66); x86_emit(out, 0xCB); return true; }
    if (x86_asm_is(m, "leave"))  { x86_emit(out, 0xC9); return true; }
    if (x86_asm_is(m, "lahf"))   { x86_emit(out, 0x9F); return true; }
    if (x86_asm_is(m, "sahf"))   { x86_emit(out, 0x9E); return true; }
    if (x86_asm_is(m, "enter")) {
        if (!a0 || !a1 || a0->kind != X86A_IMM || a1->kind != X86A_IMM) return false;
        x86_emit(out, 0xC8);
        x86_emit16(out, (uint16_t)a0->imm64);
        x86_emit(out, (uint8_t)a1->imm64);
        return true;
    }
    if (x86_asm_is(m, "ret") && nargs == 0) { if ((mode16 && had_suffix && size == 0) || (!mode16 && size == 2)) x86_emit(out, 0x66); x86_emit(out, 0xC3); return true; }
    if (x86_asm_is(m, "ret") && nargs == 1 && a0 && a0->kind == X86A_IMM) {
        if ((mode16 && had_suffix && size == 0) || (!mode16 && size == 2)) x86_emit(out, 0x66);
        x86_emit(out, 0xC2); x86_emit16(out, (uint16_t)a0->imm64); return true;
    }
    if (x86_asm_is(m, "iret"))   { if (size == 3) x86_emit(out, 0x48); x86_emit(out, 0xCF); return true; }
    if (x86_asm_is(m, "syscall")){ x86_emit(out, 0x0F); x86_emit(out, 0x05); return true; }
    if (x86_asm_is(m, "sysret")) { if (size == 3) x86_emit(out, 0x48); x86_emit(out, 0x0F); x86_emit(out, 0x07); return true; }
    if (x86_asm_is(m, "sysenter")){ x86_emit(out, 0x0F); x86_emit(out, 0x34); return true; }
    if (x86_asm_is(m, "sysexit")){ if (size == 3) x86_emit(out, 0x48); x86_emit(out, 0x0F); x86_emit(out, 0x35); return true; }
    if (x86_asm_is(m, "swapgs")) { x86_emit(out, 0x0F); x86_emit(out, 0x01); x86_emit(out, 0xF8); return true; }
    if (x86_asm_is(m, "monitor")){ x86_emit(out, 0x0F); x86_emit(out, 0x01); x86_emit(out, 0xC8); return true; }
    if (x86_asm_is(m, "mwait"))  { x86_emit(out, 0x0F); x86_emit(out, 0x01); x86_emit(out, 0xC9); return true; }
    if (x86_asm_is(m, "clac"))   { x86_emit(out, 0x0F); x86_emit(out, 0x01); x86_emit(out, 0xCA); return true; }
    if (x86_asm_is(m, "stac"))   { x86_emit(out, 0x0F); x86_emit(out, 0x01); x86_emit(out, 0xCB); return true; }
    if (x86_asm_is(m, "lfence")) { x86_emit(out, 0x0F); x86_emit(out, 0xAE); x86_emit(out, 0xE8); return true; }
    if (x86_asm_is(m, "mfence")) { x86_emit(out, 0x0F); x86_emit(out, 0xAE); x86_emit(out, 0xF0); return true; }
    if (x86_asm_is(m, "sfence")) { x86_emit(out, 0x0F); x86_emit(out, 0xAE); x86_emit(out, 0xF8); return true; }
    if (x86_asm_is(m, "endbr64")){ x86_emit(out, 0xF3); x86_emit(out, 0x0F); x86_emit(out, 0x1E); x86_emit(out, 0xFA); return true; }
    if (x86_asm_is(m, "endbr32")){ x86_emit(out, 0xF3); x86_emit(out, 0x0F); x86_emit(out, 0x1E); x86_emit(out, 0xFB); return true; }

    /* --- Port I/O --- */
    if (x86_asm_is(m, "in") || x86_asm_is(m, "out")) {
        if (size == 3) return false;
        bool in = x86_asm_is(m, "in");
        const X86AsmArg *port = in ? a0 : a1;
        if (!port) return false;
        if (size == 2) x86_emit(out, 0x66);
        if (port->kind == X86A_IMM) {
            if (port->imm64 < 0 || port->imm64 > 255) return false;
            x86_emit(out, (uint8_t)(in ? (size == 1 ? 0xE4 : 0xE5) : (size == 1 ? 0xE6 : 0xE7)));
            x86_emit(out, (uint8_t)port->imm64);
        } else {
            x86_emit(out, (uint8_t)(in ? (size == 1 ? 0xEC : 0xED) : (size == 1 ? 0xEE : 0xEF)));
        }
        return true;
    }

    /* --- Interrupt --- */
    if (x86_asm_is(m, "int")) {
        if (!a0 || a0->kind != X86A_IMM) return false;
        if (a0->imm64 < -128 || a0->imm64 > 255) return false;
        x86_emit(out, 0xCD); x86_emit(out, (uint8_t)a0->imm64);
        return true;
    }
    if (x86_asm_is(m, "int3")) { x86_emit(out, 0xCC); return true; }

    /* --- push / pop --- */
    if (x86_asm_is(m, "push") || x86_asm_is(m, "pop")) {
        bool push = x86_asm_is(m, "push");
        if (!a0) return false;
        if (a0->kind == X86A_LABEL && a0->abs_disp) {
            /* pushq $1f: imm32 placeholder patched by the caller's pendref.
             * pushw $sym: imm16 placeholder (66 prefix outside .code16). */
            if (!push) return false;
            if (size == 2) {
                x86_prefix(out, mode64, size, 0, NULL, NULL);
                x86_emit(out, 0x68); x86_emit16(out, 0);
                x86_note_reloc(out, X86_RELOC_ABS16, a0, (uint8_t)(out->len - 2));
                out->reloc_width = 2;
                return true;
            }
            x86_emit(out, 0x68); x86_emit32(out, 0);
            x86_note_reloc(out, a0->pc_disp ? X86_RELOC_PC32 : X86_RELOC_ABS32, a0, (uint8_t)(out->len - 4));
            return true;
        }
        if (a0->kind == X86A_IMM) {
            if (!push) return false;
            if (size == 2) {
                if (a0->imm64 < -32768 || a0->imm64 > 65535) return false;
                x86_prefix(out, mode64, size, 0, NULL, NULL);
                if (!a0->force_disp32 && a0->imm64 >= -128 && a0->imm64 <= 127) {
                    x86_emit(out, 0x6A); x86_emit(out, (uint8_t)a0->imm64);
                } else {
                    x86_emit(out, 0x68); x86_emit16(out, (uint16_t)a0->imm64);
                }
                return true;
            }
            if (!a0->force_disp32 && a0->imm64 >= -128 && a0->imm64 <= 127) {
                if (mode16 && had_suffix && size == 0) x86_emit(out, 0x66);
                x86_emit(out, 0x6A); x86_emit(out, (uint8_t)a0->imm64);
            } else if (mode16 && a0->imm64 >= -32768 && a0->imm64 <= 65535) {
                x86_emit(out, 0x68); x86_emit16(out, (uint16_t)a0->imm64);
            } else if (mode16 && a0->imm64 >= -2147483648LL && a0->imm64 <= 2147483647LL) {
                x86_emit(out, 0x66);
                x86_emit(out, 0x68); x86_emit32(out, (uint32_t)a0->imm64);
            } else if (a0->imm64 >= -2147483648LL && a0->imm64 <= 2147483647LL) {
                x86_emit(out, 0x68); x86_emit32(out, (uint32_t)a0->imm64);
            } else return false;
            return true;
        }
        if (x86_is_seg_reg(a0)) {
            /* push/pop segment register: es/cs/ss/ds one-byte opcodes,
             * fs/gs 0F A0-A9 forms; word-sized (66 in 32-bit default). */
            if (mode16 && size == 0 && had_suffix) return false;
            if (mode64) return false;
            x86_prefix(out, mode64, (mode16 && size == 0) ? 2 : size, 0, NULL, NULL);
            unsigned sg = a0->reg - 16;
            if (sg >= 4) {
                x86_emit(out, 0x0F);
                x86_emit(out, (uint8_t)((push ? 0xA0 : 0xA1) + (sg - 4) * 8));
            } else {
                if (!push && sg == 1) return false; /* pop cs invalid */
                x86_emit(out, (uint8_t)(sg == 0 ? (push ? 0x06 : 0x07)
                                     : sg == 1 ? 0x0E
                                     : sg == 2 ? (push ? 0x16 : 0x17)
                                               : (push ? 0x1E : 0x1F)));
            }
            return true;
        }
        if (a0->cr || a0->dr) return false;
        if (a0->kind == X86A_REG) {
            /* push/pop default to 64-bit operands in 64-bit mode: no REX.W
             * (x86_prefix still adds REX.B for r8-r15 and 66 for word). */
            x86_prefix(out, mode64, a0->size == 2 ? 2 : 0, a0->seg, NULL, a0);
            x86_emit(out, (uint8_t)((push ? 0x50 : 0x58) + (a0->reg & 7)));
            return true;
        }
        if (a0->kind == X86A_MEM) {
            x86_prefix(out, mode64, size, a0->seg, NULL, a0);
            if (push) { x86_emit(out, 0xFF); x86_emit_mem(out, 6, a0); }
            else { x86_emit(out, 0x8F); x86_emit_mem(out, 0, a0); }
            return true;
        }
        return false;
    }

    /* --- imul r, r --- */
    if (CF_STR_PREFIX_LIT(m.ptr, m.len, "imul") &&
        (m.len == 4 || (m.len == 5 && (m.ptr[4] == 'b' || m.ptr[4] == 'w' ||
                                       m.ptr[4] == 'l' || m.ptr[4] == 'q')))) {
        uint8_t isz = m.len == 5 ? (m.ptr[4] == 'b' ? 1 : m.ptr[4] == 'w' ? 2
                                  : m.ptr[4] == 'q' ? 3 : 0) : size;
        if (m.len == 5 && m.ptr[4] == 'q' && !mode64) return false;
        if (nargs == 1 && a0 && (a0->kind == X86A_REG || a0->kind == X86A_MEM)) {
            x86_prefix(out, mode64, isz, a0->kind == X86A_MEM ? a0->seg : 0, NULL, a0);
            x86_emit(out, isz == 1 ? 0xF6 : 0xF7);
            if (a0->kind == X86A_MEM) x86_emit_mem(out, 5, a0);
            else x86_emit_modrm(out, 5, a0->reg);
            return true;
        }
        if (nargs == 2 && a0 && a1 && a0->kind == X86A_REG && a1->kind == X86A_REG) {
            x86_prefix(out, mode64, isz, 0, a1, a0);
            x86_emit(out, 0x0F); x86_emit(out, 0xAF);
            x86_emit_modrm(out, a1->reg, a0->reg);
            return true;
        }
        /* imul imm, r/m[, reg] : 69 /r id, ib sign-extended when it fits */
        if (a0 && a0->kind == X86A_IMM) {
            const X86AsmArg *src = nargs == 3 ? a1 : a1;
            const X86AsmArg *dst = nargs == 3 ? a2 : a1;
            if (!src || !dst || dst->kind != X86A_REG) return false;
            if (a0->kind == X86A_IMM && src->kind == X86A_IMM) return false;
            if (!x86_imm32_fits(a0->imm64) && !(a0->imm64 >= -128 && a0->imm64 <= 127)) return false;
            x86_prefix(out, mode64, isz, src->kind == X86A_MEM ? src->seg : 0,
                       dst, src);
            if (a0->imm64 >= -128 && a0->imm64 <= 127) {
                x86_emit(out, 0x6B);
                if (src->kind == X86A_MEM) x86_emit_mem(out, dst->reg, src);
                else x86_emit_modrm(out, dst->reg, src->reg);
                x86_emit(out, (uint8_t)a0->imm64);
            } else {
                x86_emit(out, 0x69);
                if (src->kind == X86A_MEM) x86_emit_mem(out, dst->reg, src);
                else x86_emit_modrm(out, dst->reg, src->reg);
                if (isz == 2) x86_emit16(out, (uint16_t)a0->imm64);
                else x86_emit32(out, (uint32_t)a0->imm64);
            }
            return true;
        }
        return false;
    }

    /* --- mov --- */
    if (x86_asm_is(m, "mov")) {
        if (!a0 || !a1) return false;
        if (x86_is_seg_reg(a0) || x86_is_seg_reg(a1)) {
            const X86AsmArg *seg = a0->kind == X86A_REG && x86_is_seg_reg(a0) ? a0 : a1;
            const X86AsmArg *gp = seg == a0 ? a1 : a0;
            if (!seg || gp->kind != X86A_REG || gp->cr || gp->dr) return false;
            x86_prefix(out, mode64, size, 0, NULL, gp);
            /* 8C /r: MOV r/m, Sreg (read seg); 8E /r: MOV Sreg, r/m (write). */
            x86_emit(out, (uint8_t)(seg == a0 ? 0x8Cu : 0x8Eu));
            x86_emit_modrm(out, (uint8_t)(seg->reg - 16), gp->reg);
            return true;
        }
        if (a1->kind == X86A_REG && (a1->cr || a1->dr || a0->cr || a0->dr)) {
            const X86AsmArg *sp = (a0->cr || a0->dr) ? a0 : a1;
            const X86AsmArg *gp = sp == a0 ? a1 : a0;
            if (gp->kind != X86A_REG) return false;
            if (s_enc_mode != 2) x86_prefix(out, mode64, size, 0, NULL, gp);
            x86_emit(out, 0x0F);
            x86_emit(out, (uint8_t)(sp->dr ? (sp == a0 ? 0x21u : 0x23u) : (sp == a0 ? 0x20u : 0x22u)));
            x86_emit_modrm(out, sp->dr ? sp->drno : sp->crno, gp->reg);
            return true;
        }
        if (movabs && a0->kind == X86A_IMM && a1->kind == X86A_REG) {
            x86_prefix(out, mode64, 3, 0, NULL, a1);
            x86_emit(out, (uint8_t)(0xB8 + (a1->reg & 7)));
            for (int i = 0; i < 8; i++) x86_emit(out, (uint8_t)(a0->imm64 >> (8 * i)));
            return true;
        }
        if (a0->kind == X86A_LABEL && a0->abs_disp && a1->kind == X86A_REG) {
            /* movq $1f, %reg: imm32 placeholder patched by the caller's pendref. */
            if (movabs) {
                x86_prefix(out, mode64, 3, 0, NULL, a1);
                x86_emit(out, (uint8_t)(0xB8 + (a1->reg & 7)));
                out->reloc_kind = X86_RELOC_ABS64;
                out->reloc_off = out->len;
                out->reloc_sym = a0->sym;
                out->reloc_irlabel = 0;
                out->reloc_imm = a0->imm;
                for (int i = 0; i < 8; i++) x86_emit(out, 0);
                return true;
            }
            if (mode64 && size == 3) {
                x86_prefix(out, mode64, 3, 0, NULL, a1);
                x86_emit(out, 0xC7); x86_emit_modrm(out, 0, a1->reg);
                x86_emit32(out, 0);
                x86_note_reloc(out, a0->pc_disp ? X86_RELOC_PC32 : X86_RELOC_ABS32, a0, (uint8_t)(out->len - 4));
                return true;
            }
            if (size == 2) {
                x86_prefix(out, mode64, size, 0, NULL, a1);
                x86_emit(out, (uint8_t)(0xB8 + (a1->reg & 7)));
                x86_emit16(out, 0);
                x86_note_reloc(out, X86_RELOC_ABS16, a0, (uint8_t)(out->len - 2));
                out->reloc_width = 2;
                return true;
            }
            if (size == 0) {
                x86_prefix(out, mode64, size, 0, NULL, a1);
                x86_emit(out, (uint8_t)(0xB8 + (a1->reg & 7)));
                x86_emit32(out, 0);
                x86_note_reloc(out, a0->pc_disp ? X86_RELOC_PC32 : X86_RELOC_ABS32, a0, (uint8_t)(out->len - 4));
                return true;
            }
            return false;
        }
        if (a0->kind == X86A_IMM && a1->kind == X86A_REG) {
            if (mode64 && size == 3) {
                if ((int64_t)a0->imm64 < -2147483648LL || (int64_t)a0->imm64 > 2147483647LL) {
                    /* imm64 does not fit imm32: movabs (GAS behaviour for
                     * plain mov with a 64-bit immediate; runtime_const_ptr
                     * placeholders rely on the 10-byte movabs layout). */
                    x86_prefix(out, mode64, 3, 0, NULL, a1);
                    x86_emit(out, (uint8_t)(0xB8 + (a1->reg & 7)));
                    for (int i = 0; i < 8; i++) x86_emit(out, (uint8_t)(a0->imm64 >> (8 * i)));
                    return true;
                }
                x86_prefix(out, mode64, 3, 0, NULL, a1);
                x86_emit(out, 0xC7); x86_emit_modrm(out, 0, a1->reg);
                x86_emit32(out, (uint32_t)a0->imm);
                return true;
            }
            if (size == 1 && (a0->imm64 < -128 || a0->imm64 > 255)) return false;
            if (size == 2 && (a0->imm64 < -32768 || a0->imm64 > 65535)) return false;
            if (size == 0 && !x86_imm32_fits(a0->imm64)) return false;
            if (a1->reg == 0 && size == 0 && !mode64 && !mode16) { x86_emit(out, 0xB8); x86_emit32(out, (uint32_t)a0->imm); return true; }
            x86_prefix(out, mode64, size, 0, NULL, a1);
            x86_emit(out, (uint8_t)((size == 1 ? 0xB0 : 0xB8) + (a1->reg & 7)));
            if (size == 1) x86_emit(out, (uint8_t)a0->imm64);
            else if (size == 2) x86_emit16(out, (uint16_t)a0->imm64);
            else x86_emit32(out, (uint32_t)a0->imm64);
            return true;
        }
        if (a0->kind == X86A_REG && a1->kind == X86A_REG) {
            if (a0->size != a1->size) return false;
            x86_prefix(out, mode64, size, 0, a0, a1);
            x86_emit(out, (uint8_t)(size == 1 ? 0x88 : 0x89));
            x86_emit_modrm(out, a0->reg, a1->reg);
            return true;
        }
        if (a0->kind == X86A_MEM && a1->kind == X86A_REG) {
            /* Moffs form for accumulator loads from a bare absolute address
             * that GAS encodes as moffs64 (0x80000000..INT64_MAX). */
            if (mode64 && a0->abs_disp && a1->reg == 0 && !a0->seg &&
                (uint64_t)a0->imm64 >= 0x80000000ULL &&
                (int64_t)(int32_t)(uint32_t)a0->imm64 != a0->imm64) {
                if (a1->size == 2) x86_emit(out, 0x66);
                if (a1->size == 3) x86_emit(out, 0x48);
                x86_emit(out, a1->size == 1 ? 0xA0 : 0xA1);
                for (int i = 0; i < 8; i++) x86_emit(out, (uint8_t)((uint64_t)a0->imm64 >> (8 * i)));
                return true;
            }
            uint8_t esz = (size != 0 || had_suffix) ? size : a1->size;
            x86_prefix(out, mode64, esz, a0->seg, a1, a0);
            x86_emit(out, (uint8_t)(esz == 1 ? 0x8A : 0x8B));
            x86_emit_mem(out, a1->reg, a0);
            return true;
        }
        if (a0->kind == X86A_REG && a1->kind == X86A_MEM) {
            if (mode64 && a1->abs_disp && a0->reg == 0 && !a1->seg &&
                (uint64_t)a1->imm64 >= 0x80000000ULL &&
                (int64_t)(int32_t)(uint32_t)a1->imm64 != a1->imm64) {
                if (a0->size == 2) x86_emit(out, 0x66);
                if (a0->size == 3) x86_emit(out, 0x48);
                x86_emit(out, a0->size == 1 ? 0xA2 : 0xA3);
                for (int i = 0; i < 8; i++) x86_emit(out, (uint8_t)((uint64_t)a1->imm64 >> (8 * i)));
                return true;
            }
            uint8_t esz = (size != 0 || had_suffix) ? size : a0->size;
            x86_prefix(out, mode64, esz, a1->seg, a0, a1);
            x86_emit(out, (uint8_t)(esz == 1 ? 0x88 : 0x89));
            x86_emit_mem(out, a0->reg, a1);
            return true;
        }
        if (a0->kind == X86A_IMM && a1->kind == X86A_MEM) {
            if (size == 1) { if (a0->imm64 < -128 || a0->imm64 > 255) return false; }
            else if (size == 2) { if (a0->imm64 < -32768 || a0->imm64 > 65535) return false; }
            else if (!x86_imm32_fits(a0->imm64)) return false;
            x86_prefix(out, mode64, size, a1->seg, NULL, a1);
            x86_emit(out, (uint8_t)(size == 1 ? 0xC6 : 0xC7));
            x86_emit_mem(out, 0, a1);
            if (size == 1) x86_emit(out, (uint8_t)a0->imm64);
            else if (size == 2) x86_emit16(out, (uint16_t)a0->imm64);
            else x86_emit32(out, (uint32_t)a0->imm64);
            return true;
        }
        return false;
    }

    /* --- lea --- */
    if (x86_asm_is(m, "lea")) {
        if (!a0 || !a1 || a0->kind != X86A_MEM || a1->kind != X86A_REG) return false;
        uint8_t esz = (size != 0 || had_suffix) ? size : a1->size;
        x86_prefix(out, mode64, esz, a0->seg, a1, a0);
        x86_emit(out, 0x8D);
        x86_emit_mem(out, a1->reg, a0);
        return true;
    }

    /* --- movzx / movsx --- */
    if (m.len >= 4 && (!memcmp(m.ptr, "movz", 4) || !memcmp(m.ptr, "movs", 4))) {
        if (!a0 || !a1 || a1->kind != X86A_REG ||
            (a0->kind != X86A_REG && a0->kind != X86A_MEM)) return false;
        bool zero = !memcmp(m.ptr, "movz", 4);
        char skind = m.len >= 5 ? m.ptr[4] : 0;
        int srcsz;
        if (skind == 'b') srcsz = 1;
        else if (skind == 'w') srcsz = 2;
        else if (skind == 'l') srcsz = 4;                            /* movsxl/movslq */
        else if (!skind) srcsz = size == 2 ? 2 : size == 1 ? 1 : 4;  /* bare movzb/movzw post-strip */
        else if (m.len >= 6 && m.ptr[5] == 'd') srcsz = 4;       /* movsxd */
        else if (a0->kind == X86A_REG) srcsz = a0->size == 1 ? 1 : a0->size == 2 ? 2 : 4;
        else if (had_suffix && size == 1) srcsz = 1;             /* movzxb/movsxb */
        else if (had_suffix && size == 2) srcsz = 2;             /* movzxw/movsxw */
        else if (had_suffix && size == 0) srcsz = 4;             /* movsxl */
        else srcsz = 1;                                          /* GAS mem default: byte */
        uint8_t opcode;
        uint8_t dsize = a1->size;
        if (!zero && srcsz == 4) {
            opcode = 0x63;                                       /* movsxd (any dest size) */
        } else {
            opcode = zero ? (srcsz == 1 ? 0xB6 : 0xB7) : (srcsz == 1 ? 0xBE : 0xBF);
        }
        x86_prefix(out, mode64, dsize, a0->kind == X86A_MEM ? a0->seg : 0, a1, a0);
        if (opcode != 0x63) x86_emit(out, 0x0F);
        x86_emit(out, opcode);
        if (a0->kind == X86A_MEM) x86_emit_mem(out, a1->reg, a0);
        else x86_emit_modrm(out, a1->reg, a0->reg);
        return true;
    }

    /* --- bsf/bsr/tzcnt/lzcnt/popcnt: 0F Ax /r, F3 prefix for tzcnt/lzcnt/popcnt --- */
    {
        static const struct { const char *name; uint8_t op; bool f3; } bitops[] = {
            {"bsf", 0xBC, false}, {"bsr", 0xBD, false},
            {"tzcnt", 0xBC, true}, {"lzcnt", 0xBD, true},
            {"popcnt", 0xB8, true},
        };
        for (unsigned i = 0; i < sizeof(bitops) / sizeof(bitops[0]); i++) {
            if (!x86_asm_is(m, bitops[i].name)) continue;
            if (!a0 || !a1 || a1->kind != X86A_REG) return false;
            if (bitops[i].f3) x86_emit(out, 0xF3);
            x86_prefix(out, mode64, size, a0->kind == X86A_MEM ? a0->seg : 0, a1, a0);
            x86_emit(out, 0x0F); x86_emit(out, bitops[i].op);
            if (a0->kind == X86A_MEM) x86_emit_mem(out, a1->reg, a0);
            else if (a0->kind == X86A_REG) x86_emit_modrm(out, a1->reg, a0->reg);
            else return false;
            return true;
        }
    }

    /* --- movnti (MOVNTI mem, reg: 0F C3 /r) --- */
    if (x86_asm_is(m, "movnti")) {
        if (!a0 || !a1 || a0->kind != X86A_REG || a1->kind != X86A_MEM) return false;
        x86_prefix(out, mode64, size, a1->seg, a0, a1);
        x86_emit(out, 0x0F); x86_emit(out, 0xC3);
        x86_emit_mem(out, a0->reg, a1);
        return true;
    }

    /* --- ALU: add/or/adc/sbb/and/sub/xor/cmp --- */
    {
        static const struct { const char *name; uint8_t base; } alu[] = {
            {"add", 0}, {"or", 1}, {"adc", 2}, {"sbb", 3},
            {"and", 4}, {"sub", 5}, {"xor", 6}, {"cmp", 7},
        };
        for (unsigned i = 0; i < sizeof(alu) / sizeof(alu[0]); i++) {
            if (!x86_asm_is(m, alu[i].name)) continue;
            if (!a0 || !a1) return false;
            uint8_t sub = alu[i].base;
            if (a0->kind == X86A_REG && a1->kind == X86A_REG) {
                if (a0->size != a1->size) return false;
                x86_prefix(out, mode64, size, 0, a0, a1);
                x86_emit(out, (uint8_t)((size == 1 ? 0x00 : 0x01) | (sub << 3)));
                x86_emit_modrm(out, a0->reg, a1->reg);
                return true;
            }
            if ((a0->kind == X86A_IMM || a0->kind == X86A_LABEL || a0->kind == X86A_IRLABEL) && a1->kind == X86A_REG) {
                x86_prefix(out, mode64, size, 0, NULL, a1);
                if (a0->kind != X86A_IMM) {
                    if (size == 1) {
                        x86_emit(out, 0x80); x86_emit_modrm(out, sub, a1->reg);
                        x86_emit(out, 0);
                        x86_note_reloc(out, X86_RELOC_ABS8, a0, (uint8_t)(out->len - 1));
                        out->reloc_width = 1;
                    } else if (size == 2) {
                        x86_emit(out, 0x81); x86_emit_modrm(out, sub, a1->reg);
                        x86_emit16(out, 0);
                        x86_note_reloc(out, X86_RELOC_ABS16, a0, (uint8_t)(out->len - 2));
                        out->reloc_width = 2;
                    } else {
                        x86_emit(out, 0x81); x86_emit_modrm(out, sub, a1->reg);
                        x86_emit32(out, 0);
                        x86_note_reloc(out, a0->pc_disp ? X86_RELOC_PC32 : X86_RELOC_ABS32, a0, (uint8_t)(out->len - 4));
                    }
                } else if (size == 1) {
                    if (a0->imm64 < -128 || a0->imm64 > 255) return false;
                    if (a1->reg == 0) {
                        x86_emit(out, (uint8_t)((sub << 3) | 4));
                    } else {
                        x86_emit(out, 0x80); x86_emit_modrm(out, sub, a1->reg);
                    }
                    x86_emit(out, (uint8_t)a0->imm64);
                } else if (a1->reg == 0 && !a0->force_disp32 &&
                           !(a0->imm64 >= -128 && a0->imm64 <= 127)) {
                    /* accumulator form with imm16/imm32 (GAS choice) */
                    if (size == 2) {
                        if (a0->imm64 < -32768 || a0->imm64 > 65535) return false;
                    } else if (!x86_imm32_fits(a0->imm64)) return false;
                    x86_emit(out, (uint8_t)((sub << 3) | 5));
                    if (size == 2) x86_emit16(out, (uint16_t)a0->imm64);
                    else x86_emit32(out, (uint32_t)a0->imm64);
                } else if (!a0->force_disp32 && a0->imm64 >= -128 && a0->imm64 <= 127) {
                    x86_emit(out, 0x83); x86_emit_modrm(out, sub, a1->reg); x86_emit(out, (uint8_t)a0->imm64);
                } else if (mode16 && size == 2 && (a0->imm64 < -32768 || a0->imm64 > 65535)) {
                    return false;
                } else if (x86_imm32_fits(a0->imm64)) {
                    x86_emit(out, 0x81); x86_emit_modrm(out, sub, a1->reg);
                    if (size == 2) x86_emit16(out, (uint16_t)a0->imm64);
                    else x86_emit32(out, (uint32_t)a0->imm64);
                } else return false;
                return true;
            }
            if (a0->kind == X86A_MEM && a1->kind == X86A_REG) {
                x86_prefix(out, mode64, size, a0->seg, a1, a0);
                x86_emit(out, (uint8_t)((size == 1 ? 0x02 : 0x03) | (sub << 3)));
                x86_emit_mem(out, a1->reg, a0);
                return true;
            }
            if (a0->kind == X86A_REG && a1->kind == X86A_MEM) {
                x86_prefix(out, mode64, size, a1->seg, a0, a1);
                x86_emit(out, (uint8_t)((size == 1 ? 0x00 : 0x01) | (sub << 3)));
                x86_emit_mem(out, a0->reg, a1);
                return true;
            }
            if ((a0->kind == X86A_IMM || a0->kind == X86A_LABEL || a0->kind == X86A_IRLABEL) && a1->kind == X86A_MEM) {
                x86_prefix(out, mode64, size, a1->seg, NULL, a1);
                if (a0->kind != X86A_IMM && size == 1) {
                    x86_emit(out, 0x80); x86_emit_mem(out, sub, a1);
                    x86_emit(out, 0);
                    x86_note_reloc(out, X86_RELOC_ABS8, a0, (uint8_t)(out->len - 1));
                    out->reloc_width = 1;
                    return true;
                }
                if (a0->kind != X86A_IMM) {
                    x86_emit(out, 0x81); x86_emit_mem(out, sub, a1);
                    if (size == 2) {
                        x86_emit16(out, 0);
                        x86_note_reloc(out, X86_RELOC_ABS16, a0, (uint8_t)(out->len - 2));
                        out->reloc_width = 2;
                    } else {
                        x86_emit32(out, 0);
                        x86_note_reloc(out, a0->pc_disp ? X86_RELOC_PC32 : X86_RELOC_ABS32, a0, (uint8_t)(out->len - 4));
                    }
                } else if (size == 1) {
                    if (a0->imm64 < -128 || a0->imm64 > 255) return false;
                    x86_emit(out, 0x80); x86_emit_mem(out, sub, a1); x86_emit(out, (uint8_t)a0->imm64);
                } else if (!a0->force_disp32 && a0->imm64 >= -128 && a0->imm64 <= 127) {
                    x86_emit(out, 0x83); x86_emit_mem(out, sub, a1); x86_emit(out, (uint8_t)a0->imm64);
                } else if (mode16 && size == 2 && (a0->imm64 < -32768 || a0->imm64 > 65535)) {
                    return false;
                } else if (x86_imm32_fits(a0->imm64)) {
                    x86_emit(out, 0x81); x86_emit_mem(out, sub, a1);
                    if (size == 2) x86_emit16(out, (uint16_t)a0->imm64);
                    else x86_emit32(out, (uint32_t)a0->imm64);
                } else return false;
                return true;
            }
            return false;
        }
    }

    /* --- test --- */
    if (x86_asm_is(m, "test")) {
        if (!a0 || !a1) return false;
        if (a0->kind == X86A_REG && a1->kind == X86A_REG && a0->size != a1->size) return false;
        if (a0->kind == X86A_REG && a1->kind == X86A_REG) {
            x86_prefix(out, mode64, size, 0, a0, a1);
            x86_emit(out, size == 1 ? 0x84 : 0x85);
            x86_emit_modrm(out, a0->reg, a1->reg);
            return true;
        }
        if (a0->kind == X86A_MEM && a1->kind == X86A_REG) {
            x86_prefix(out, mode64, size, a0->seg, a1, a0);
            x86_emit(out, size == 1 ? 0x84 : 0x85);
            x86_emit_mem(out, a1->reg, a0);
            return true;
        }
        if (a0->kind == X86A_REG && a1->kind == X86A_MEM) {
            x86_prefix(out, mode64, size, a1->seg, a0, a1);
            x86_emit(out, size == 1 ? 0x84 : 0x85);
            x86_emit_mem(out, a0->reg, a1);
            return true;
        }
        if (a0->kind == X86A_IMM && a1->kind == X86A_REG) {
            if (size == 1) { if (a0->imm64 < -128 || a0->imm64 > 255) return false; }
            else if (size == 2) { if (a0->imm64 < -32768 || a0->imm64 > 65535) return false; }
            else if (a0->imm64 < -2147483648LL || a0->imm64 > 2147483647LL) return false;
            x86_prefix(out, mode64, size, 0, NULL, a1);
            if (a1->reg == 0) {
                x86_emit(out, size == 1 ? 0xA8 : 0xA9);
            } else {
                x86_emit(out, size == 1 ? 0xF6 : 0xF7); x86_emit_modrm(out, 0, a1->reg);
            }
            if (size == 1) x86_emit(out, (uint8_t)a0->imm64);
            else if (size == 2) x86_emit16(out, (uint16_t)a0->imm64);
            else x86_emit32(out, (uint32_t)a0->imm64);
            return true;
        }
        if (a0->kind == X86A_IMM && a1->kind == X86A_MEM) {
            if (size == 1) { if (a0->imm64 < -128 || a0->imm64 > 255) return false; }
            else if (size == 2) { if (a0->imm64 < -32768 || a0->imm64 > 65535) return false; }
            else if (a0->imm64 < -2147483648LL || a0->imm64 > 2147483647LL) return false;
            x86_prefix(out, mode64, size, a1->seg, NULL, a1);
            x86_emit(out, size == 1 ? 0xF6 : 0xF7); x86_emit_mem(out, 0, a1);
            if (size == 1) x86_emit(out, (uint8_t)a0->imm64);
            else if (size == 2) x86_emit16(out, (uint16_t)a0->imm64);
            else x86_emit32(out, (uint32_t)a0->imm64);
            return true;
        }
        return false;
    }

    /* --- xchg --- */
    if (x86_asm_is(m, "xchg")) {
        if (!a0 || !a1) return false;
        if (a0->kind == X86A_REG && a1->kind == X86A_REG) {
            if (a0->size != a1->size) return false;
            if (size != 1 && (a0->reg == 0 || a1->reg == 0)) {
                /* accumulator short form (GAS): 90+rd with 66/REX.W as needed */
                const X86AsmArg *other = a0->reg == 0 ? a1 : a0;
                x86_prefix(out, mode64, size, 0, NULL, other);
                x86_emit(out, (uint8_t)(0x90 + (other->reg & 7)));
                return true;
            }
            x86_prefix(out, mode64, size, 0, a0, a1);
            x86_emit(out, size == 1 ? 0x86 : 0x87);
            x86_emit_modrm(out, a0->reg, a1->reg);
            return true;
        }
        if (a0->kind == X86A_REG && a1->kind == X86A_MEM) {
            x86_prefix(out, mode64, size, a1->seg, a0, a1);
            x86_emit(out, size == 1 ? 0x86 : 0x87);
            x86_emit_mem(out, a0->reg, a1);
            return true;
        }
        if (a0->kind == X86A_MEM && a1->kind == X86A_REG) {
            x86_prefix(out, mode64, size, a0->seg, a1, a0);
            x86_emit(out, size == 1 ? 0x86 : 0x87);
            x86_emit_mem(out, a1->reg, a0);
            return true;
        }
        return false;
    }

    /* --- unary group: neg/not/mul/imul/div/idiv (F6/F7), inc/dec (FE/FF) --- */
    {
        static const struct { const char *name; uint8_t sub; } grp[] = {
            {"neg", 3}, {"not", 2}, {"mul", 4}, {"div", 6}, {"idiv", 7},
        };
        for (unsigned i = 0; i < sizeof(grp) / sizeof(grp[0]); i++) {
            if (!x86_asm_is(m, grp[i].name)) continue;
            if (!a0) return false;
            if (a0->kind == X86A_REG) {
                x86_prefix(out, mode64, size, 0, NULL, a0);
                x86_emit(out, size == 1 ? 0xF6 : 0xF7);
                x86_emit_modrm(out, grp[i].sub, a0->reg);
                return true;
            }
            if (a0->kind == X86A_MEM) {
                x86_prefix(out, mode64, size, a0->seg, NULL, a0);
                x86_emit(out, size == 1 ? 0xF6 : 0xF7);
                x86_emit_mem(out, grp[i].sub, a0);
                return true;
            }
            return false;
        }
        if (x86_asm_is(m, "inc") || x86_asm_is(m, "dec")) {
            if (!a0) return false;
            uint8_t sub = x86_asm_is(m, "inc") ? 0 : 1;
            if (a0->kind == X86A_REG) {
                if (mode16 && a0->size == 2) {
                    x86_emit(out, (uint8_t)((sub ? 0x48 : 0x40) + (a0->reg & 7)));
                    return true;
                }
                if (mode16 && a0->size == 0) {
                    x86_emit(out, 0x66);
                    x86_emit(out, (uint8_t)((sub ? 0x48 : 0x40) + (a0->reg & 7)));
                    return true;
                }
                x86_prefix(out, mode64, size, 0, NULL, a0);
                x86_emit(out, size == 1 ? 0xFE : 0xFF);
                x86_emit_modrm(out, sub, a0->reg);
                return true;
            }
            if (a0->kind == X86A_MEM) {
                x86_prefix(out, mode64, size, a0->seg, NULL, a0);
                x86_emit(out, size == 1 ? 0xFE : 0xFF);
                x86_emit_mem(out, sub, a0);
                return true;
            }
            return false;
        }
    }

    /* --- shld/shrd: AT&T imm/cl, src, dst: 0F A4/A5 imm8, 0F AC/AD cl --- */
    if (x86_asm_is(m, "shld") || x86_asm_is(m, "shrd")) {
        if (!a0 || !a1 || !a2) return false;
        bool shrd = x86_asm_is(m, "shrd");
        uint8_t op = shrd ? 0xAC : 0xA4;
        const X86AsmArg *dst = a2;
        if (a0->kind == X86A_IMM) {
            x86_prefix(out, mode64, size, dst->kind == X86A_MEM ? dst->seg : 0, a1, dst);
            x86_emit(out, 0x0F); x86_emit(out, op);
            if (dst->kind == X86A_MEM) x86_emit_mem(out, a1->reg, dst);
            else if (dst->kind == X86A_REG) x86_emit_modrm(out, a1->reg, dst->reg);
            else return false;
            if (a0->imm64 < -128 || a0->imm64 > 255) return false;
            x86_emit(out, (uint8_t)a0->imm64);
            return true;
        }
        if (a0->kind == X86A_REG && a0->reg == 1 && a0->size == 1) {   /* %cl form */
            x86_prefix(out, mode64, size, dst->kind == X86A_MEM ? dst->seg : 0, a1, dst);
            x86_emit(out, 0x0F); x86_emit(out, (uint8_t)(op + 1));
            if (dst->kind == X86A_MEM) x86_emit_mem(out, a1->reg, dst);
            else if (dst->kind == X86A_REG) x86_emit_modrm(out, a1->reg, dst->reg);
            else return false;
            return true;
        }
        return false;
    }

    /* --- shifts: rol/ror/rcl/rcr/shl/shr/sar --- */
    {
        static const struct { const char *name; uint8_t sub; } sh[] = {
            {"rol", 0}, {"ror", 1}, {"rcl", 2}, {"rcr", 3},
            {"shl", 4}, {"shr", 5}, {"sal", 4}, {"sar", 7},
        };
        for (unsigned i = 0; i < sizeof(sh) / sizeof(sh[0]); i++) {
            if (!x86_asm_is(m, sh[i].name)) continue;
            if (nargs == 1 && a0 && (a0->kind == X86A_REG || a0->kind == X86A_MEM)) {
                /* shift by 1: shrl %edx */
                x86_prefix(out, mode64, size, a0->kind == X86A_MEM ? a0->seg : 0, NULL, a0);
                x86_emit(out, size == 1 ? 0xD0 : 0xD1);
                if (a0->kind == X86A_MEM) x86_emit_mem(out, sh[i].sub, a0);
                else x86_emit_modrm(out, sh[i].sub, a0->reg);
                return true;
            }
            if (!a0 || !a1) return false;
            const X86AsmArg *dst = a1;
            if (a0->kind == X86A_IMM) {
                if (a0->imm64 < -128 || a0->imm64 > 255) return false;
                if (dst->kind == X86A_REG) {
                    x86_prefix(out, mode64, size, 0, NULL, dst);
                    x86_emit(out, size == 1 ? 0xC0 : 0xC1);
                    x86_emit_modrm(out, sh[i].sub, dst->reg);
                    x86_emit(out, (uint8_t)a0->imm64);
                    return true;
                }
                if (dst->kind == X86A_MEM) {
                    x86_prefix(out, mode64, size, dst->seg, NULL, dst);
                    x86_emit(out, size == 1 ? 0xC0 : 0xC1);
                    x86_emit_mem(out, sh[i].sub, dst);
                    x86_emit(out, (uint8_t)a0->imm64);
                    return true;
                }
                return false;
            }
            if (a0->kind == X86A_REG && a0->reg == 1 && a0->size == 1) {   /* %cl form */
                if (dst->kind == X86A_REG) {
                    x86_prefix(out, mode64, size, 0, NULL, dst);
                    x86_emit(out, size == 1 ? 0xD2 : 0xD3);
                    x86_emit_modrm(out, sh[i].sub, dst->reg);
                    return true;
                }
                if (dst->kind == X86A_MEM) {
                    x86_prefix(out, mode64, size, dst->seg, NULL, dst);
                    x86_emit(out, size == 1 ? 0xD2 : 0xD3);
                    x86_emit_mem(out, sh[i].sub, dst);
                    return true;
                }
            }
            return false;
        }
    }

    /* --- bit ops: bt/bts/btr/btc --- */
    {
        static const struct { const char *name; uint8_t reg_op, imm_sub; } bt[] = {
            {"bt", 0xA3, 4}, {"bts", 0xAB, 5}, {"btr", 0xB3, 6}, {"btc", 0xBB, 7},
        };
        for (unsigned i = 0; i < sizeof(bt) / sizeof(bt[0]); i++) {
            if (!x86_asm_is(m, bt[i].name)) continue;
            if (!a0 || !a1) return false;
            if (a0->kind == X86A_IMM) {
                if (a1->kind == X86A_REG) {
                    x86_prefix(out, mode64, size, 0, NULL, a1);
                    if (a0->imm64 < -128 || a0->imm64 > 255) return false;
                    x86_emit(out, 0x0F); x86_emit(out, 0xBA);
                    x86_emit_modrm(out, bt[i].imm_sub, a1->reg);
                    x86_emit(out, (uint8_t)a0->imm64);
                    return true;
                }
                if (a1->kind == X86A_MEM) {
                    x86_prefix(out, mode64, size, a1->seg, NULL, a1);
                    if (a0->imm64 < -128 || a0->imm64 > 255) return false;
                    x86_emit(out, 0x0F); x86_emit(out, 0xBA);
                    x86_emit_mem(out, bt[i].imm_sub, a1);
                    x86_emit(out, (uint8_t)a0->imm64);
                    return true;
                }
                return false;
            }
            if (a0->kind == X86A_REG && a1->kind == X86A_REG) {
                x86_prefix(out, mode64, size, 0, a0, a1);
                x86_emit(out, 0x0F); x86_emit(out, bt[i].reg_op);
                x86_emit_modrm(out, a0->reg, a1->reg);
                return true;
            }
            if (a0->kind == X86A_REG && a1->kind == X86A_MEM) {
                x86_prefix(out, mode64, size, a1->seg, a0, a1);
                x86_emit(out, 0x0F); x86_emit(out, bt[i].reg_op);
                x86_emit_mem(out, a0->reg, a1);
                return true;
            }
            return false;
        }
    }

    /* --- xadd / cmpxchg --- */
    if (x86_asm_is(m, "xadd") || x86_asm_is(m, "cmpxchg")) {
        bool xadd = x86_asm_is(m, "xadd");
        if (!a0 || !a1) return false;
        uint8_t opcode = xadd ? (size == 1 ? 0xC0 : 0xC1) : (size == 1 ? 0xB0 : 0xB1);
        if (a0->kind == X86A_REG && a1->kind == X86A_REG) {
            x86_prefix(out, mode64, size, 0, a0, a1);
            x86_emit(out, 0x0F); x86_emit(out, opcode);
            x86_emit_modrm(out, a0->reg, a1->reg);
            return true;
        }
        if (a0->kind == X86A_REG && a1->kind == X86A_MEM) {
            x86_prefix(out, mode64, size, a1->seg, a0, a1);
            x86_emit(out, 0x0F); x86_emit(out, opcode);
            x86_emit_mem(out, a0->reg, a1);
            return true;
        }
        if (a0->kind == X86A_MEM && a1->kind == X86A_REG) {
            x86_prefix(out, mode64, size, a0->seg, a1, a0);
            x86_emit(out, 0x0F); x86_emit(out, opcode);
            x86_emit_mem(out, a1->reg, a0);
            return true;
        }
        return false;
    }
    if (x86_asm_is(m, "cmpxchg8b") || x86_asm_is(m, "cmpxchg16b")) {
        if (!a0 || a0->kind != X86A_MEM) return false;
        x86_prefix(out, mode64, size, a0->seg, NULL, a0);
        x86_emit(out, 0x0F); x86_emit(out, 0xC7);
        x86_emit_mem(out, 1, a0);
        return true;
    }

    /* --- crc32: F2 [66] [REX] 0F 38 F0/F1 (dest-sized, source-sized) --- */
    if (x86_asm_is(m, "crc32")) {
        if (!a0 || !a1 || a1->kind != X86A_REG || a1->cr || a1->dr) return false;
        uint8_t dsz = a1->size;
        if (dsz == 1 || dsz == 2) return false;
        uint8_t ssz;
        if (had_suffix) ssz = size;
        else if (a0->kind == X86A_REG) ssz = a0->size;
        else ssz = dsz == 3 ? 3 : 0;
        if (ssz == 2) x86_emit(out, 0x66);
        x86_emit(out, 0xF2);
        x86_prefix(out, mode64, dsz, a0->kind == X86A_MEM ? a0->seg : 0, a1, a0);
        x86_emit(out, 0x0F); x86_emit(out, 0x38);
        x86_emit(out, ssz == 1 ? 0xF0 : 0xF1);
        if (a0->kind == X86A_MEM) x86_emit_mem(out, a1->reg, a0);
        else if (a0->kind == X86A_REG) x86_emit_modrm(out, a1->reg, a0->reg);
        else return false;
        return true;
    }

    /* --- cmovcc --- */
    if (m.len >= 5 && !memcmp(m.ptr, "cmov", 4)) {
        CfStr cc = cf_str(m.ptr + 4, m.len - 4);
        int ci = x86_cc_index(cc);
        uint8_t csz = size;
        if (ci < 0 && cc.len >= 2) {
            char last = cc.ptr[cc.len - 1];
            if (last == 'b' || last == 'w' || last == 'l' || last == 'q') {
                int ci2 = x86_cc_index(cf_str(cc.ptr, cc.len - 1));
                if (ci2 >= 0) {
                    ci = ci2;
                    csz = last == 'b' ? 1 : last == 'w' ? 2 : last == 'q' ? 3 : 0;
                }
            }
        }
        if (ci >= 0) {
            unsigned i = (unsigned)ci;
                if (!a0 || !a1) return false;
                if (a0->kind == X86A_REG && a1->kind == X86A_REG) {
                    x86_prefix(out, mode64, csz, 0, a1, a0);
                    x86_emit(out, 0x0F); x86_emit(out, (uint8_t)(0x40 + i));
                    x86_emit_modrm(out, a1->reg, a0->reg);
                    return true;
                }
                if (a0->kind == X86A_MEM && a1->kind == X86A_REG) {
                    x86_prefix(out, mode64, csz, a0->seg, a1, a0);
                    x86_emit(out, 0x0F); x86_emit(out, (uint8_t)(0x40 + i));
                    x86_emit_mem(out, a1->reg, a0);
                    return true;
                }
                return false;
            }
        return false;
    }

    /* --- setcc --- */
    if (m.len >= 4 && !memcmp(m.ptr, "set", 3)) {
        int ci = x86_cc_index(cf_str(m.ptr + 3, m.len - 3));
        if (ci >= 0) {
            unsigned i = (unsigned)ci;
                if (!a0) return false;
                if (a0->kind == X86A_REG) {
                    x86_prefix(out, mode64, 1, 0, NULL, a0);
                    x86_emit(out, 0x0F); x86_emit(out, (uint8_t)(0x90 + i));
                    x86_emit_modrm(out, 0, a0->reg);
                    return true;
                }
                if (a0->kind == X86A_MEM) {
                    x86_prefix(out, mode64, 1, a0->seg, NULL, a0);
                    x86_emit(out, 0x0F); x86_emit(out, (uint8_t)(0x90 + i));
                    x86_emit_mem(out, 0, a0);
                    return true;
                }
                return false;
            }
        return false;
    }

    /* --- bswap --- */
    if (x86_asm_is(m, "bswap")) {
        if (!a0 || a0->kind != X86A_REG) return false;
        x86_prefix(out, mode64, size, 0, NULL, a0);
        x86_emit(out, 0x0F); x86_emit(out, (uint8_t)(0xC8 + (a0->reg & 7)));
        return true;
    }

    /* --- fxsave / fxrstor / xsave / xrstor / clflush (0F AE /n, mem) --- */
    {
        static const struct { const char *name; uint8_t sub, p66; } fx[] = {
            {"fxsave", 0, 0}, {"fxrstor", 1, 0}, {"xsave", 4, 0}, {"xrstor", 5, 0},
            {"clflush", 7, 0}, {"clwb", 6, 1}, {"clflushopt", 7, 1},
            {"ldmxcsr", 2, 0}, {"stmxcsr", 3, 0},
        };
        /* 64-bit forms: REX.W + 0F AE /n (e.g. fxsave64 in Vinix). */
        {
            static const struct { const char *name; uint8_t sub; } fx64[] = {
                {"fxsave64", 0}, {"fxrstor64", 1}, {"xsave64", 4}, {"xrstor64", 5},
                {"fxsaveq", 0}, {"fxrstorq", 1},
            };
            for (unsigned i = 0; i < sizeof(fx64) / sizeof(fx64[0]); i++) {
                if (!x86_asm_is(m, fx64[i].name)) continue;
                if (!a0 || a0->kind != X86A_MEM) return false;
                x86_prefix(out, mode64, 3, a0->seg, NULL, a0);
                x86_emit(out, 0x0F); x86_emit(out, 0xAE);
                x86_emit_mem(out, fx64[i].sub, a0);
                return true;
            }
        }
        for (unsigned i = 0; i < sizeof(fx) / sizeof(fx[0]); i++) {
            if (!x86_asm_is(m, fx[i].name)) continue;
            if (!a0 || a0->kind != X86A_MEM) return false;
            if (fx[i].p66) x86_emit(out, 0x66);
            x86_prefix(out, mode64, size, a0->seg, NULL, a0);
            x86_emit(out, 0x0F); x86_emit(out, 0xAE);
            x86_emit_mem(out, fx[i].sub, a0);
            return true;
        }
    }

    /* --- VMX: vmclear/vmptrld/vmptrst/vmxon (0F C7 /n, m64) --- */
    {
        static const struct { const char *name; uint8_t sub, prefix; } vmx[] = {
            {"vmclear", 6, 0x66}, {"vmptrld", 6, 0}, {"vmptrst", 7, 0}, {"vmxon", 6, 0xF3},
        };
        for (unsigned i = 0; i < sizeof(vmx) / sizeof(vmx[0]); i++) {
            if (!x86_asm_is(m, vmx[i].name)) continue;
            if (!a0 || a0->kind != X86A_MEM) return false;
            if (vmx[i].prefix) x86_emit(out, vmx[i].prefix);
            x86_prefix(out, mode64, size, a0->seg, NULL, a0);
            x86_emit(out, 0x0F); x86_emit(out, 0xC7);
            x86_emit_mem(out, vmx[i].sub, a0);
            return true;
        }
    }

    /* --- invept / invvpid (66 0F 38 80/81 /r: reg, m128) --- */
    if (x86_asm_is(m, "invept") || x86_asm_is(m, "invvpid")) {
        const X86AsmArg *mem = NULL, *reg = NULL;
        if (nargs != 2) return false;
        for (unsigned i = 0; i < 2; i++) {
            if (args[i].kind == X86A_MEM) mem = &args[i];
            else if (args[i].kind == X86A_REG) reg = &args[i];
        }
        if (!mem || !reg) return false;
        x86_emit(out, 0x66);
        x86_prefix(out, mode64, 0, mem->seg, reg, mem);
        x86_emit(out, 0x0F); x86_emit(out, 0x38);
        x86_emit(out, x86_asm_is(m, "invept") ? 0x80 : 0x81);
        x86_emit_mem(out, reg->reg, mem);
        return true;
    }

    /* --- vmread / vmwrite (0F 78/79 /r: src reg field, dst rm) --- */
    if (x86_asm_is(m, "vmread") || x86_asm_is(m, "vmwrite")) {
        if (nargs != 2) return false;
        const X86AsmArg *src = &args[0], *dst = &args[1];
        if (src->kind != X86A_REG) return false;
        if (dst->kind != X86A_MEM && dst->kind != X86A_REG) return false;
        x86_prefix(out, mode64, size, dst->kind == X86A_MEM ? dst->seg : 0, src, dst);
        x86_emit(out, 0x0F);
        x86_emit(out, x86_asm_is(m, "vmread") ? 0x78 : 0x79);
        if (dst->kind == X86A_MEM) x86_emit_mem(out, src->reg, dst);
        else x86_emit_modrm(out, src->reg, dst->reg);
        return true;
    }

    /* --- nop r/m (hint nop) --- */
    if (x86_asm_is(m, "nop") && a0) {
        if (a0->kind == X86A_REG) {
            x86_prefix(out, mode64, size, 0, NULL, a0);
            x86_emit(out, 0x0F); x86_emit(out, 0x1F);
            x86_emit_modrm(out, 0, a0->reg);
            return true;
        }
        if (a0->kind == X86A_MEM) {
            x86_prefix(out, mode64, size, a0->seg, NULL, a0);
            x86_emit(out, 0x0F); x86_emit(out, 0x1F);
            x86_emit_mem(out, 0, a0);
            return true;
        }
        return false;
    }

    /* --- invlpg (m) --- */
    if (x86_asm_is(m, "invlpg")) {
        if (!a0) return false;
        x86_emit(out, 0x0F); x86_emit(out, 0x01);
        if (a0->kind == X86A_MEM) { x86_emit_mem(out, 7, a0); return true; }
        if (a0->kind == X86A_REG) { x86_emit_modrm(out, 7, a0->reg); return true; }
        return false;
    }

    /* --- lgdt / lidt / sgdt / sidt (m) --- */
    {
        static const struct { const char *name; uint8_t sub; } dt[] = {
            {"sgdt", 0}, {"sidt", 1}, {"lgdt", 2}, {"lidt", 3},
        };
        for (unsigned i = 0; i < sizeof(dt) / sizeof(dt[0]); i++) {
            if (!x86_asm_is(m, dt[i].name)) continue;
            if (!a0) return false;
            x86_prefix(out, mode64, size, a0->seg, NULL, a0);
            x86_emit(out, 0x0F); x86_emit(out, 0x01);
            if (a0->kind == X86A_MEM) x86_emit_mem(out, dt[i].sub, a0);
            else if (a0->kind == X86A_REG) x86_emit_modrm(out, dt[i].sub, a0->reg);
            else return false;
            return true;
        }
    }

    /* --- jmp / jcc / call --- */
    if (!movabs && m.len >= 2 && m.ptr[0] == 'j' && !x86_asm_is(m, "jmp") && !x86_asm_is(m, "jmpq")) {
        int ci = x86_cc_index(cf_str(m.ptr + 1, m.len - 1));
        if (ci >= 0 && a0 && (a0->kind == X86A_LABEL || a0->kind == X86A_IRLABEL)) {
            x86_emit(out, 0x0F); x86_emit(out, (uint8_t)(0x80 + ci));
            if (mode16) {
                x86_emit16(out, 0);
                x86_note_reloc(out, X86_RELOC_PC16, a0, (uint8_t)(out->len - 2));
                out->reloc_width = 2;
            } else {
                x86_emit32(out, 0);
                x86_note_reloc(out, X86_RELOC_PC32, a0, (uint8_t)(out->len - 4));
            }
            return true;
        }
    }
    if ((x86_asm_is(m, "ljmp") || x86_asm_is(m, "ljmpl") || x86_asm_is(m, "ljmpw")) &&
        a0 && a0->kind == X86A_MEM) {
        /* Far jump through memory: FF /5 (ljmpl *mem in reboot.c). */
        bool w16 = (had_suffix && size == 2) || (!had_suffix && mode16);
        x86_prefix(out, mode64, w16 ? 2 : 0, a0->seg, NULL, a0);
        x86_emit(out, 0xFF);
        x86_emit_mem(out, 5, a0);
        return true;
    }
    if ((x86_asm_is(m, "lcall") || x86_asm_is(m, "lcalll") || x86_asm_is(m, "lcallw")) &&
        a0 && a0->kind == X86A_MEM) {
        /* Far call through memory: FF /3 (lcallw *mem in pm.c). */
        bool w16 = (had_suffix && size == 2) || (!had_suffix && mode16);
        x86_prefix(out, mode64, w16 ? 2 : 0, a0->seg, NULL, a0);
        x86_emit(out, 0xFF);
        x86_emit_mem(out, 3, a0);
        return true;
    }
    if (x86_asm_is(m, "ljmpw") || x86_asm_is(m, "ljmpl") ||
        (x86_asm_is(m, "ljmp") && a0 && a0->kind == X86A_IMM)) {
        /* Far jump immediate: EA offset, seg.  AT&T order $seg, $target. */
        if (!a0 || !a1 || a0->kind != X86A_IMM) return false;
        if (a1->kind != X86A_LABEL && a1->kind != X86A_IRLABEL && a1->kind != X86A_IMM) return false;
        bool w16 = x86_asm_is(m, "ljmpw") || (mode16 && !x86_asm_is(m, "ljmpl"));
        if (mode16 && !w16) x86_emit(out, 0x66);
        if (!mode16 && w16) x86_emit(out, 0x66);
        x86_emit(out, 0xEA);
        if (w16) {
            if (a1->kind == X86A_IMM) {
                x86_emit16(out, (uint16_t)a1->imm64);
            } else {
                x86_emit16(out, 0);
                x86_note_reloc(out, X86_RELOC_ABS16, a1, (uint8_t)(out->len - 2));
                out->reloc_width = 2;
            }
        } else {
            if (a1->kind == X86A_IMM) {
                x86_emit32(out, (uint32_t)a1->imm64);
            } else {
                x86_emit32(out, 0);
                x86_note_reloc(out, X86_RELOC_ABS32, a1, (uint8_t)(out->len - 4));
            }
        }
        x86_emit16(out, (uint16_t)a0->imm64);
        return true;
    }
    if (x86_asm_is(m, "jmp") || x86_asm_is(m, "call") ||
        x86_asm_is(m, "jmpq") || x86_asm_is(m, "callq")) {
        if (!a0) return false;
        bool call = x86_asm_is(m, "call") || x86_asm_is(m, "callq");
        if ((a0->kind == X86A_LABEL || a0->kind == X86A_IRLABEL)) {
            /* calll/jmpl in .code16: 66-prefixed rel32 (32-bit return
             * address discipline), plain call/jmp: rel16 word form */
            bool lform = mode16 && had_suffix && size == 0;
            if (lform) x86_emit(out, 0x66);
            x86_emit(out, call ? 0xE8 : 0xE9);
            if (lform) {
                x86_emit32(out, 0);
                x86_note_reloc(out, X86_RELOC_PC32, a0, (uint8_t)(out->len - 4));
            } else if (mode16) {
                x86_emit16(out, 0);
                x86_note_reloc(out, X86_RELOC_PC16, a0, (uint8_t)(out->len - 2));
                out->reloc_width = 2;
            } else {
                x86_emit32(out, 0);
                x86_note_reloc(out, call ? X86_RELOC_PLT32 : X86_RELOC_PC32, a0,
                               (uint8_t)(out->len - 4));
            }
            return true;
        }
        if (a0->kind == X86A_REG) {
            x86_prefix(out, mode64, 3, 0, NULL, a0);
            x86_emit(out, 0xFF);
            x86_emit_modrm(out, call ? 2 : 4, a0->reg);
            return true;
        }
        if (a0->kind == X86A_MEM) {
            x86_prefix(out, mode64, 3, a0->seg, NULL, a0);
            x86_emit(out, 0xFF);
            x86_emit_mem(out, call ? 2 : 4, a0);
            return true;
        }
        return false;
    }

    /* --- rdrand/rdseed reg: 0F C7 /6, /7 --- */
    if (x86_asm_is(m, "rdrand") || x86_asm_is(m, "rdseed")) {
        if (!a0 || a0->kind != X86A_REG) return false;
        x86_prefix(out, mode64, size, 0, NULL, a0);
        x86_emit(out, 0x0F); x86_emit(out, 0xC7);
        x86_emit_modrm(out, x86_asm_is(m, "rdseed") ? 7 : 6, a0->reg);
        return true;
    }

    /* --- invpcid mem, reg: 66 0F 38 82 /r (AT&T order) --- */
    if (x86_asm_is(m, "invpcid")) {
        if (!a0 || !a1 || a0->kind != X86A_MEM || a1->kind != X86A_REG) return false;
        x86_emit(out, 0x66);
        x86_prefix(out, mode64, 0, a0->seg, a1, a0);
        x86_emit(out, 0x0F); x86_emit(out, 0x38); x86_emit(out, 0x82);
        x86_emit_mem(out, a1->reg, a0);
        return true;
    }
    /* --- rdfsbase/wrfsbase/rdgsbase/wrgsbase: F3 0F AE /0..3 --- */
    {
        static const struct { const char *name; uint8_t sub; } fsg[] = {
            {"rdfsbase", 0}, {"rdgsbase", 1}, {"wrfsbase", 2}, {"wrgsbase", 3},
        };
        for (unsigned i = 0; i < sizeof(fsg) / sizeof(fsg[0]); i++) {
            if (!x86_asm_is(m, fsg[i].name)) continue;
            if (!a0 || a0->kind != X86A_REG) return false;
            x86_emit(out, 0xF3);
            x86_prefix(out, mode64, size, 0, NULL, a0);
            x86_emit(out, 0x0F); x86_emit(out, 0xAE);
            x86_emit_modrm(out, fsg[i].sub, a0->reg);
            return true;
        }
    }
    /* --- umonitor/umwait/tpause: 0F AE /0 mem, F2 /2, F3 /3 --- */
    if (x86_asm_is(m, "umonitor") || x86_asm_is(m, "umwait") || x86_asm_is(m, "tpause")) {
        if (!a0) return false;
        if (x86_asm_is(m, "umwait")) x86_emit(out, 0xF2);
        else if (x86_asm_is(m, "tpause")) x86_emit(out, 0xF3);
        x86_emit(out, 0x0F); x86_emit(out, 0xAE);
        uint8_t sub = x86_asm_is(m, "umwait") ? 2 : x86_asm_is(m, "tpause") ? 3 : 0;
        if (a0->kind == X86A_MEM) x86_emit_mem(out, sub, a0);
        else if (a0->kind == X86A_REG) x86_emit_modrm(out, sub, a0->reg);
        else return false;
        return true;
    }

    /* --- prefetch: 0F 18 /n (prefetchnta/t0/t1/t2/wt1), 0F 0D /1 (prefetchw) --- */
    {
        static const struct { const char *name; uint8_t op, sub; } pf[] = {
            {"prefetchw", 0x0D, 1}, {"prefetchnta", 0x18, 0},
            {"prefetcht0", 0x18, 1}, {"prefetcht1", 0x18, 2},
            {"prefetcht2", 0x18, 3}, {"prefetchwt1", 0x18, 7},
        };
        for (unsigned i = 0; i < sizeof(pf) / sizeof(pf[0]); i++) {
            if (!x86_asm_is(m, pf[i].name)) continue;
            if (!a0) return false;
            x86_emit(out, 0x0F); x86_emit(out, pf[i].op);
            if (a0->kind == X86A_MEM) x86_emit_mem(out, pf[i].sub, a0);
            else if (a0->kind == X86A_REG) x86_emit_modrm(out, pf[i].sub, a0->reg);
            else return false;
            return true;
        }
    }

    /* --- ltr / str / lldt / sldt --- */
    {
        static const struct { const char *name; uint8_t sub; } ld[] = {
            {"sldt", 0}, {"str", 1}, {"lldt", 2}, {"ltr", 3}, {"verr", 4},
        };
        for (unsigned i = 0; i < sizeof(ld) / sizeof(ld[0]); i++) {
            if (!x86_asm_is(m, ld[i].name)) continue;
            if (!a0) return false;
            x86_emit(out, 0x0F); x86_emit(out, 0x00);
            if (a0->kind == X86A_REG) x86_emit_modrm(out, ld[i].sub, a0->reg);
            else if (a0->kind == X86A_MEM) x86_emit_mem(out, ld[i].sub, a0);
            else return false;
            return true;
        }
    }

    return false;
}

bool cf_x86_asm_encode(CfStr mnemonic, const X86AsmArg *args, unsigned nargs, X86AsmInsn *out) {
    return x86_asm_encode_impl(mnemonic, args, nargs, out, 0);
}

bool cf_x64_asm_encode(CfStr mnemonic, const X86AsmArg *args, unsigned nargs, X86AsmInsn *out) {
    return x86_asm_encode_impl(mnemonic, args, nargs, out, 1);
}

bool cf_x86_asm_encode16(CfStr mnemonic, const X86AsmArg *args, unsigned nargs, X86AsmInsn *out) {
    return x86_asm_encode_impl(mnemonic, args, nargs, out, 2);
}
