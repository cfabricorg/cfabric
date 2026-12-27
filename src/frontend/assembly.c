#include "assembly.h"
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
    if (!name.len || name.len >= CF_IDENT_SIZE || asm_digit(name))
        cf_die(line, "invalid assembly symbol '%.*s'", CF_STR_FMT(name));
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
 * section-light assembler for kernel-style .s files.  Instructions are
 * encoded by cf_x86_asm_encode/cf_x64_asm_encode; this layer adds operand
 * parsing, label resolution within the file, and relocation descriptors
 * (same-file labels patched directly, externs deferred to link finalize
 * in JIT/link mode).  Sections beyond the flat .text stream, .macro and
 * .code16 are rejected loudly until the section/encoder work lands.
 * ============================================================================ */

static bool asm_digit_char(char c) { return c >= '0' && c <= '9'; }

/* Register (or find) an extern symbol for an object-mode reloc. */
static int asm_register_extern(CfStr name) {
    for (uint32_t i = 0; i < g_cf.extern_count; i++)
        if (!strncmp(g_cf.externs[i].name, name.ptr,
                     name.len < CF_IDENT_SIZE - 1 ? name.len : CF_IDENT_SIZE - 1) &&
            g_cf.externs[i].name[(name.len < CF_IDENT_SIZE - 1 ? name.len : CF_IDENT_SIZE - 1)] == '\0' &&
            strlen(g_cf.externs[i].name) == name.len)
            return (int)i;
    if (g_cf.extern_count >= MAX_EXTERNS) cf_die(0, "too many assembly externs");
    int id = (int)g_cf.extern_count++;
    ExternFn *ef = &g_cf.externs[id];
    memset(ef, 0, sizeof(*ef));
    cf_str_terminate(ef->name, name);
    ef->ret_type = (CType){.base = TY_VOID};
    return id;
}

typedef struct { char name[64]; uint32_t offset; } AsmFileLabel;
static AsmFileLabel s_asm_labels[8192];
static int s_asm_nlabels;
static struct { int num; uint32_t offset; } s_asm_numlabels[4096];
static int s_asm_nnumlabels;
typedef struct { char name[64]; int64_t value; } AsmEquate;
static AsmEquate s_asm_equates[256];
static int s_asm_nequates;

typedef struct { uint32_t patch_off; char name[64]; uint8_t kind; int32_t addend; } AsmExtReloc;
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
        uint8_t *field = g_cf.jit_buf + r->patch_off;
        if (r->kind == X86_RELOC_PC32 || r->kind == X86_RELOC_PLT32) {
            int32_t disp = (int32_t)((char *)addr - (char *)field - 4) + r->addend;
            memcpy(field, &disp, 4);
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
    /* equate lookup */
    for (int i = 0; i < s_asm_nequates; i++)
        if (!strcmp(s_asm_equates[i].name, buf)) { *out = s_asm_equates[i].value; return true; }
    if (buf[0] == '\'') {
        /* simple char literal */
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
    long long v = strtoll(buf, &end, 0);
    if (end == buf || *end != '\0') return false;
    *out = (int64_t)v;
    return true;
}

/* Parse `[+-]ident | ident(+|-)num | num` into sym/imm.  Returns false if
 * the shape is none of those. */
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
        /* numeric local label reference like 1f/1b starts with a digit and
         * is handled by the caller via the raw text */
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
        return false; /* -sym unsupported */
    }
    return true;
}

static bool asm_reg_lookup(CfStr name, X86AsmArg *a) {
    static const char *const r64[] = {"rax","rcx","rdx","rbx","rsp","rbp","rsi","rdi"};
    static const char *const r32[] = {"eax","ecx","edx","ebx","esp","ebp","esi","edi"};
    static const char *const r16[] = {"ax","cx","dx","bx","sp","bp","si","di"};
    static const char *const r8l[] = {"al","cl","dl","bl","spl","bpl","sil","dil"};
    memset(a, 0, sizeof(*a));
    a->kind = X86A_REG;
    /* extended r8..r15 with optional d/w/b suffix */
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

static bool asm_parse_x86_operand(CfStr t, CfStr mnemonic, X86AsmArg *a, int line) {
    memset(a, 0, sizeof(*a));
    t = asm_trim(t);
    if (!t.len) return false;
    /* segment override prefix */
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
            a->imm = (int32_t)add;
            return true;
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
    /* memory / label / absolute forms */
    const char *lp = memchr(t.ptr, '(', t.len);
    if (!lp) {
        /* bare symbol or number: branch target, moffs, or absolute mem */
        int64_t v = 0;
        CfStr sym;
        int64_t add = 0;
        bool is_branch = cf_str_eq(mnemonic, CF_STR_LIT("jmp")) ||
                         cf_str_eq(mnemonic, CF_STR_LIT("call")) ||
                         (mnemonic.len && mnemonic.ptr[0] == 'j');
        if (asm_parse_sym_expr(t, &sym, &add) && sym.len) {
            if (is_branch && !a->indirect) {
                a->kind = X86A_LABEL;
                a->sym = sym;
                a->imm = (int32_t)add;
                return true;
            }
            a->kind = X86A_MEM;
            a->abs_disp = true;
            a->sym = sym;
            a->imm = (int32_t)add;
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
        const char *rp = memchr(lp, ')', t.len - (size_t)(lp - t.ptr));
        if (!rp || asm_trim(cf_str(rp + 1, t.len - (size_t)(rp + 1 - t.ptr))).len)
            return false;
        CfStr outside = asm_trim(cf_str(t.ptr, (size_t)(lp - t.ptr)));
        CfStr inside = cf_str(lp + 1, (size_t)(rp - lp - 1));
        a->kind = X86A_MEM;
        /* base/index/scale */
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
            if (parts[0].ptr[0] != '%' || !asm_reg_lookup(cf_str(parts[0].ptr + 1, parts[0].len - 1), &ba))
                return false;
            a->reg = ba.reg;
            have_base = true;
            base_is_rip = ba.reg == 5 && ba.size == 3 && parts[0].len == 4 &&
                          !memcmp(parts[0].ptr, "%rip", 4);
            if (base_is_rip) a->rip_rel = true;
        }
        if (nparts >= 2 && parts[1].len) {
            X86AsmArg ia;
            if (parts[1].ptr[0] != '%' || !asm_reg_lookup(cf_str(parts[1].ptr + 1, parts[1].len - 1), &ia))
                return false;
            a->idx = ia.reg;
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
                a->imm = (int32_t)add;
                a->has_disp = true;
                if (base_is_rip) a->rip_rel = true;
                else if (!have_base && !have_index) a->abs_disp = true;
                else if (!have_base) a->no_base = true;
            } else return false;
        }
        if (!have_base && !have_index && !a->sym.len && !a->has_disp) {
            /* (.reg) forms can't be empty; absolute disp handled above */
            if (!outside.len) return false;
        }
        if (!have_base && have_index && !a->rip_rel && !a->abs_disp) a->no_base = true;
        return true;
    }
}

static bool asm_x86_parse_operands(CfStr text, CfStr mnemonic, X86AsmArg *args, int *nargs, int line) {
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
        if (!asm_parse_x86_operand(cf_str(p, take), mnemonic, &args[*nargs], line)) return false;
        (*nargs)++;
        if (!comma) break;
        p += take + 1;
        rem -= take + 1;
    }
    return true;
}

static int asm_file_label_find(CfStr name) {
    for (int i = 0; i < s_asm_nlabels; i++)
        if (cf_str_eq(name, cf_str_cstr(s_asm_labels[i].name))) return i;
    return -1;
}

static bool asm_file_label_define(CfStr name, uint32_t offset) {
    if (asm_file_label_find(name) >= 0) return false;
    if (s_asm_nlabels >= 8192) return false;
    AsmFileLabel *l = &s_asm_labels[s_asm_nlabels++];
    size_t n = name.len < 63 ? name.len : 63;
    memcpy(l->name, name.ptr, n);
    l->name[n] = '\0';
    l->offset = offset;
    return true;
}

/* Resolve a numeric local label reference (1f/1b) to a file offset. */
static int32_t asm_resolve_numeric_label(CfStr sym, uint32_t from_rel, bool *ok) {
    *ok = false;
    if (sym.len < 2) return 0;
    char dir = sym.ptr[sym.len - 1];
    if (dir != 'f' && dir != 'b') return 0;
    int num = 0;
    for (size_t i = 0; i + 1 < sym.len; i++) {
        if (!asm_digit_char(sym.ptr[i])) return 0;
        num = num * 10 + (sym.ptr[i] - '0');
    }
    if (dir == 'f') {
        for (int i = 0; i < s_asm_nnumlabels; i++)
            if (s_asm_numlabels[i].num == num && s_asm_numlabels[i].offset > from_rel) {
                *ok = true;
                return (int32_t)s_asm_numlabels[i].offset;
            }
    } else {
        for (int i = s_asm_nnumlabels - 1; i >= 0; i--)
            if (s_asm_numlabels[i].num == num && s_asm_numlabels[i].offset <= from_rel) {
                *ok = true;
                return (int32_t)s_asm_numlabels[i].offset;
            }
    }
    return 0;
}

static bool asm_x86_is_numeric_ref(CfStr sym) {
    if (sym.len < 2) return false;
    char d = sym.ptr[sym.len - 1];
    if (d != 'f' && d != 'b') return false;
    for (size_t i = 0; i + 1 < sym.len; i++)
        if (!asm_digit_char(sym.ptr[i])) return false;
    return true;
}

static bool asm_x86_encode_stmt(CfStr mnemonic, CfStr operands, bool mode64,
                                X86AsmInsn *out, int line) {
    X86AsmArg args[4];
    int nargs = 0;
    if (!asm_x86_parse_operands(operands, mnemonic, args, &nargs, line)) return false;
    return mode64 ? cf_x64_asm_encode(mnemonic, args, nargs, out)
                  : cf_x86_asm_encode(mnemonic, args, nargs, out);
}

/* Walk one statement in pass `pass` (1 = sizes/labels, 2 = emit+patch).
 * *offset_io is an absolute jit_buf offset; rel0 is its pass-start value
 * (label offsets are stored relative to rel0). */
static void asm_x86_statement(CfStr text, bool mode64, int pass, uint32_t rel0,
                              uint32_t *offset_io, uint32_t capacity, bool link, int line) {
    uint32_t *offset = offset_io;
    /* labels (possibly several, possibly numeric) */
    for (;;) {
        const char *colon = memchr(text.ptr, ':', text.len);
        if (!colon) break;
        CfStr name = asm_trim(cf_str_between(text.ptr, colon));
        bool numeric = name.len && !memcmp(name.ptr, "", 0);
        numeric = true;
        for (size_t i = 0; i < name.len; i++)
            if (!asm_digit_char(name.ptr[i]) && name.ptr[i] != '.') { numeric = false; break; }
        if (!name.len) break;
        /* a label prefix is a single token with no spaces or parens */
        bool bad = false;
        for (size_t i = 0; i < name.len; i++)
            if (name.ptr[i] == ' ' || name.ptr[i] == '\t' || name.ptr[i] == '(' || name.ptr[i] == '%')
                bad = true;
        if (bad) break;
        uint32_t rel = *offset - rel0;
        if (numeric) {
            if (pass == 1 && s_asm_nnumlabels < 4096) {
                int num = 0;
                for (size_t i = 0; i < name.len; i++)
                    if (asm_digit_char(name.ptr[i])) num = num * 10 + (name.ptr[i] - '0');
                s_asm_numlabels[s_asm_nnumlabels].num = num;
                s_asm_numlabels[s_asm_nnumlabels].offset = rel;
                s_asm_nnumlabels++;
            }
        } else {
            IPCore *core = asm_symbol(name, line);
            core->is_defined = true;
            core->jit_offset = core->body_offset = *offset;
            if (pass == 1) asm_file_label_define(name, rel);
        }
        text = asm_trim(cf_str(colon + 1, text.len - (size_t)(colon + 1 - text.ptr)));
        if (!text.len) return;
    }
    if (!text.len) return;
    CfStr mnemonic = asm_mnemonic(&text);
    if (!mnemonic.len) return;
    /* directives */
    if (mnemonic.ptr[0] == '.') {
        if (cf_str_eq(mnemonic, CF_STR_LIT(".text"))) return;
        if (cf_str_eq(mnemonic, CF_STR_LIT(".code64")) || cf_str_eq(mnemonic, CF_STR_LIT(".code32"))) return;
        if (cf_str_eq(mnemonic, CF_STR_LIT(".code16")))
            cf_die(line, "'.code16' in standalone assembly is not yet supported");
        if (cf_str_eq(mnemonic, CF_STR_LIT(".globl")) || cf_str_eq(mnemonic, CF_STR_LIT(".global"))) {
            if (pass == 2) asm_symbol(text, line)->is_static = false;
            else { IPCore *c = asm_symbol(text, line); c->is_static = false; }
            return;
        }
        if (cf_str_eq(mnemonic, CF_STR_LIT(".local"))) {
            asm_symbol(text, line)->is_static = true;
            return;
        }
        if (cf_str_eq(mnemonic, CF_STR_LIT(".weak"))) {
            asm_symbol(text, line)->weak = true;
            return;
        }
        if (cf_str_eq(mnemonic, CF_STR_LIT(".type")) || cf_str_eq(mnemonic, CF_STR_LIT(".size")) ||
            cf_str_eq(mnemonic, CF_STR_LIT(".ltorg")) || cf_str_eq(mnemonic, CF_STR_LIT(".intel_syntax")))
            return;
        if (cf_str_eq(mnemonic, CF_STR_LIT(".equ")) || cf_str_eq(mnemonic, CF_STR_LIT(".set"))) {
            const char *comma = memchr(text.ptr, ',', text.len);
            if (!comma) cf_die(line, "unsupported '%.*s' form", CF_STR_FMT(mnemonic));
            CfStr nm = asm_trim(cf_str_between(text.ptr, comma));
            CfStr val = asm_trim(cf_str(comma + 1, text.len - (size_t)(comma + 1 - text.ptr)));
            int64_t v = 0;
            if (!asm_parse_cint(val, &v))
                cf_die(line, "unsupported non-numeric '%.*s' value", CF_STR_FMT(mnemonic));
            if (s_asm_nequates >= 256) cf_die(line, "too many assembly equates");
            AsmEquate *e = &s_asm_equates[s_asm_nequates++];
            size_t n = nm.len < 63 ? nm.len : 63;
            memcpy(e->name, nm.ptr, n);
            e->name[n] = '\0';
            e->value = v;
            return;
        }
        if (cf_str_eq(mnemonic, CF_STR_LIT(".p2align")) || cf_str_eq(mnemonic, CF_STR_LIT(".align")) ||
            cf_str_eq(mnemonic, CF_STR_LIT(".balign"))) {
            int64_t av = 0;
            if (!asm_parse_cint(text, &av) || av < 0 || av > 15)
                cf_die(line, "unsupported '%.*s' argument", CF_STR_FMT(mnemonic));
            uint32_t boundary = 1u << (unsigned)av;
            uint32_t rel = *offset - rel0;
            uint32_t pad = (boundary - (rel & (boundary - 1))) & (boundary - 1);
            if (pass == 2) {
                if (*offset + pad > capacity) cf_die(line, "assembly code buffer overflow");
                for (uint32_t i = 0; i < pad; i++) g_cf.jit_buf[(*offset)++] = 0x90;
            } else *offset += pad;
            return;
        }
        if (cf_str_eq(mnemonic, CF_STR_LIT(".fill")) || cf_str_eq(mnemonic, CF_STR_LIT(".zero")) ||
            cf_str_eq(mnemonic, CF_STR_LIT(".skip"))) {
            /* .fill count[,size[,val]] / .zero count */
            int64_t parts[3] = {0, 1, 0};
            int nparts = 0;
            CfStr rest = text;
            while (rest.len && nparts < 3) {
                const char *comma = memchr(rest.ptr, ',', rest.len);
                CfStr one = comma ? cf_str_between(rest.ptr, comma)
                                  : cf_str(rest.ptr, rest.len);
                if (!asm_parse_cint(one, &parts[nparts]))
                    cf_die(line, "unsupported '%.*s' argument", CF_STR_FMT(mnemonic));
                nparts++;
                if (!comma) break;
                rest = cf_str(comma + 1, rest.len - (size_t)(comma + 1 - rest.ptr));
            }
            if (cf_str_eq(mnemonic, CF_STR_LIT(".fill"))) {
                if (nparts < 1) parts[0] = 0;
            } else {
                parts[1] = 1;
                parts[2] = 0;
            }
            uint64_t total = (uint64_t)parts[0] * (uint64_t)parts[1];
            if (pass == 2) {
                if (*offset + total > capacity) cf_die(line, "assembly code buffer overflow");
                for (uint64_t i = 0; i < total; i++)
                    g_cf.jit_buf[(*offset)++] = (uint8_t)parts[2];
            } else *offset += (uint32_t)total;
            return;
        }
        if (cf_str_eq(mnemonic, CF_STR_LIT(".byte")) || cf_str_eq(mnemonic, CF_STR_LIT(".word")) ||
            cf_str_eq(mnemonic, CF_STR_LIT(".short")) || cf_str_eq(mnemonic, CF_STR_LIT(".long")) ||
            cf_str_eq(mnemonic, CF_STR_LIT(".quad")) || cf_str_eq(mnemonic, CF_STR_LIT(".int")) ||
            cf_str_eq(mnemonic, CF_STR_LIT(".ascii")) || cf_str_eq(mnemonic, CF_STR_LIT(".asciz")) ||
            cf_str_eq(mnemonic, CF_STR_LIT(".string")) || cf_str_eq(mnemonic, CF_STR_LIT(".incbin"))) {
            int width = cf_str_eq(mnemonic, CF_STR_LIT(".byte")) ? 1
                      : (cf_str_eq(mnemonic, CF_STR_LIT(".word")) || cf_str_eq(mnemonic, CF_STR_LIT(".short"))) ? 2
                      : (cf_str_eq(mnemonic, CF_STR_LIT(".long")) || cf_str_eq(mnemonic, CF_STR_LIT(".int"))) ? 4
                      : cf_str_eq(mnemonic, CF_STR_LIT(".quad")) ? 8 : 0;
            if (cf_str_eq(mnemonic, CF_STR_LIT(".incbin"))) {
                /* .incbin "path" */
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
                if (pass == 2) {
                    unsigned char chunk[8192];
                    size_t rd;
                    while ((rd = fread(chunk, 1, sizeof(chunk), f)) > 0) {
                        if (*offset + rd > capacity) cf_die(line, "assembly code buffer overflow");
                        memcpy(g_cf.jit_buf + *offset, chunk, rd);
                        *offset += (uint32_t)rd;
                    }
                    if (ferror(f)) cf_die(line, "cannot read '.incbin' file '%s'", pathbuf);
                } else {
                    if (fseek(f, 0, SEEK_END) != 0) cf_die(line, "cannot size '.incbin' file '%s'", pathbuf);
                    *offset += (uint32_t)ftell(f);
                }
                fclose(f);
                return;
            }
            if (width == 0) {
                /* string directives: comma-separated literals */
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
                        if (c == '\\' && i < rest.len) {
                            char e = rest.ptr[i++];
                            unsigned char v;
                            if (e == 'n') v = '\n';
                            else if (e == 't') v = '\t';
                            else if (e == 'r') v = '\r';
                            else if (e == '0' || (e >= '1' && e <= '7')) {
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
                            if (sb_len >= sizeof(sb_bytes)) cf_die(line, "string literal too long in assembly directive"); sb_bytes[sb_len++] = v;
                        } else {
                            unsigned char v = (unsigned char)c;
                            if (sb_len >= sizeof(sb_bytes)) cf_die(line, "string literal too long in assembly directive"); sb_bytes[sb_len++] = v;
                        }
                    }
                    if (!closed) cf_die(line, "unterminated string literal");
                    bool nul = cf_str_eq(mnemonic, CF_STR_LIT(".asciz")) ||
                               cf_str_eq(mnemonic, CF_STR_LIT(".string"));
                    if (pass == 2) {
                        size_t total = sb_len + (nul ? 1 : 0);
                        if (*offset + total > capacity) cf_die(line, "assembly code buffer overflow");
                        memcpy(g_cf.jit_buf + *offset, sb_bytes, sb_len);
                        *offset += (uint32_t)sb_len;
                        if (nul) g_cf.jit_buf[(*offset)++] = 0;
                    } else *offset += (uint32_t)sb_len + (nul ? 1 : 0);
                    rest = asm_trim(cf_str(rest.ptr + i, rest.len - i));
                    if (!rest.len) break;
                    if (rest.ptr[0] != ',') cf_die(line, "expected ',' between string literals");
                    rest = cf_str(rest.ptr + 1, rest.len - 1);
                }
                return;
            }
            /* numeric / symbol data */
            {
                CfStr rest = text;
                while (rest.len) {
                    const char *comma = memchr(rest.ptr, ',', rest.len);
                    CfStr one = asm_trim(comma ? cf_str_between(rest.ptr, comma)
                                               : cf_str(rest.ptr, rest.len));
                    int64_t v = 0;
                    CfStr sym;
                    int64_t add = 0;
                    bool have_sym = false;
                    uint32_t field_rel = *offset - rel0;
                    if (asm_parse_cint(one, &v)) {
                        /* number */
                    } else if (cf_str_eq(one, CF_STR_LIT("."))) {
                        v = (int64_t)(*offset - rel0);
                    } else if (asm_parse_sym_expr(one, &sym, &add) && sym.len) {
                        have_sym = true;
                    } else {
                        cf_die(line, "unsupported data directive argument '%.*s'", CF_STR_FMT(one));
                    }
                    if (pass == 2) {
                        if (*offset + (uint32_t)width > capacity)
                            cf_die(line, "assembly code buffer overflow");
                        if (have_sym) {
                            int li = asm_file_label_find(sym);
                            bool numeric_ok = false;
                            int32_t target = 0;
                            if (li >= 0) { target = (int32_t)s_asm_labels[li].offset; numeric_ok = true; }
                            else if (asm_x86_is_numeric_ref(sym)) {
                                bool ok = false;
                                target = asm_resolve_numeric_label(sym, *offset - rel0, &ok);
                                numeric_ok = ok;
                            }
                            if (numeric_ok) {
                                if (width == 4) v = (int64_t)target + add;
                                else if (width == 8) v = (int64_t)((uintptr_t)g_cf.jit_buf + rel0 + (uint32_t)target) + add;
                                else cf_die(line, "symbol in %d-byte data directive is unsupported", width);
                            } else {
                                if (!link) {
                                    if (width != 4 && width != 8)
                                        cf_die(line, "symbol in %d-byte data directive is unsupported", width);
                                    int ei = asm_register_extern(sym);
                                    cf_object_add_ref_ex(*offset,
                                        width == 4 ? CF_OBJ_ABS32_EXTERN : CF_OBJ_EXTERN_ABS64,
                                        (uint32_t)ei, 0, (int64_t)add);
                                    v = 0;
                                    goto data_emitted;
                                }
                                if (width != 4 && width != 8)
                                    cf_die(line, "symbol in %d-byte data directive is unsupported", width);
                                if (s_asm_ext_count >= 8192) cf_die(line, "too many assembly extern relocations");
                                AsmExtReloc *r = &s_asm_ext_relocs[s_asm_ext_count++];
                                r->patch_off = *offset;
                                size_t nn = sym.len < 63 ? sym.len : 63;
                                memcpy(r->name, sym.ptr, nn);
                                r->name[nn] = '\0';
                                r->kind = width == 4 ? X86_RELOC_ABS32 : X86_RELOC_ABS64;
                                r->addend = (int32_t)add;
                                v = 0;
                            }
                        }
                    data_emitted:
                        for (int i = 0; i < width; i++)
                            g_cf.jit_buf[*offset + i] = (uint8_t)((uint64_t)v >> (8 * i));
                        (void)field_rel;
                    }
                    *offset += (uint32_t)width;
                    if (!comma) break;
                    rest = cf_str(comma + 1, rest.len - (size_t)(comma + 1 - rest.ptr));
                }
                return;
            }
        }
        if (cf_str_eq(mnemonic, CF_STR_LIT(".section")) || cf_str_eq(mnemonic, CF_STR_LIT(".data")) ||
            cf_str_eq(mnemonic, CF_STR_LIT(".rodata")) || cf_str_eq(mnemonic, CF_STR_LIT(".bss")) ||
            cf_str_eq(mnemonic, CF_STR_LIT(".comm")) || cf_str_eq(mnemonic, CF_STR_LIT(".org")) ||
            cf_str_eq(mnemonic, CF_STR_LIT(".macro")) || cf_str_eq(mnemonic, CF_STR_LIT(".endm")))
            cf_die(line, "unsupported directive '%.*s' in standalone assembly (sections/macros not yet supported)",
                   CF_STR_FMT(mnemonic));
        cf_die(line, "unsupported assembly directive '%.*s'", CF_STR_FMT(mnemonic));
    }
    /* instruction */
    {
        X86AsmInsn insn;
        if (!asm_x86_encode_stmt(mnemonic, text, mode64, &insn, line))
            cf_die(line, "unsupported assembly instruction '%.*s'", CF_STR_FMT(mnemonic));
        if (pass == 2) {
            if (*offset + insn.len > capacity) cf_die(line, "assembly code buffer overflow");
            uint32_t insn_rel = *offset - rel0;
            memcpy(g_cf.jit_buf + *offset, insn.bytes, insn.len);
            if (insn.reloc_kind) {
                uint32_t field_rel = insn_rel + insn.reloc_off;
                uint32_t field_abs = rel0 + field_rel;
                int32_t target = -1;
                bool defined = false;
                if (insn.reloc_sym.len) {
                    if (asm_x86_is_numeric_ref(insn.reloc_sym)) {
                        bool ok = false;
                        target = asm_resolve_numeric_label(insn.reloc_sym, insn_rel, &ok);
                        defined = ok;
                    } else {
                        int li = asm_file_label_find(insn.reloc_sym);
                        if (li >= 0) { target = (int32_t)s_asm_labels[li].offset; defined = true; }
                    }
                }
                if (defined) {
                    if (insn.reloc_kind == X86_RELOC_PC32 || insn.reloc_kind == X86_RELOC_PLT32) {
                        int64_t disp = (int64_t)target - (int64_t)field_rel - 4 + insn.reloc_imm;
                        uint32_t uv = (uint32_t)(int32_t)disp;
                        memcpy(g_cf.jit_buf + field_abs, &uv, 4);
                    } else if (insn.reloc_kind == X86_RELOC_ABS32) {
                        if (!link) cf_die(line, "absolute label reloc in standalone asm object mode is not yet supported");
                        uint32_t uv = (uint32_t)((uintptr_t)g_cf.jit_buf + rel0 + (uint32_t)target) +
                                      (uint32_t)insn.reloc_imm;
                        memcpy(g_cf.jit_buf + field_abs, &uv, 4);
                    } else if (insn.reloc_kind == X86_RELOC_ABS64) {
                        if (!link) cf_die(line, "absolute label reloc in standalone asm object mode is not yet supported");
                        uint64_t uv = (uint64_t)(uintptr_t)g_cf.jit_buf + rel0 + (uint32_t)target +
                                      (uint64_t)(int64_t)insn.reloc_imm;
                        memcpy(g_cf.jit_buf + field_abs, &uv, 8);
                    }
                } else {
                    if (!link) {
                        int ei = asm_register_extern(insn.reloc_sym);
                        enum CfObjectTarget k = insn.reloc_kind == X86_RELOC_PLT32
                            ? CF_OBJ_PLT_EXTERN
                            : insn.reloc_kind == X86_RELOC_PC32 ? CF_OBJ_PC32_EXTERN
                            : insn.reloc_kind == X86_RELOC_ABS32 ? CF_OBJ_ABS32_EXTERN
                            : CF_OBJ_EXTERN_ABS64;
                        uint32_t ref_off = insn.reloc_kind == X86_RELOC_ABS64
                            ? field_abs : field_abs - insn.reloc_off;
                        cf_object_add_ref_ex(ref_off, k, (uint32_t)ei, 0, insn.reloc_imm);
                        *offset += insn.len;
                        return;
                    }
                    if (s_asm_ext_count >= 8192) cf_die(line, "too many assembly extern relocations");
                    AsmExtReloc *r = &s_asm_ext_relocs[s_asm_ext_count++];
                    r->patch_off = field_abs;
                    size_t nn = insn.reloc_sym.len < 63 ? insn.reloc_sym.len : 63;
                    memcpy(r->name, insn.reloc_sym.ptr, nn);
                    r->name[nn] = '\0';
                    r->kind = insn.reloc_kind;
                    r->addend = insn.reloc_imm;
                }
            }
        }
        *offset += insn.len;
    }
}

static bool asm_x86_strip_comment(CfStr *text) {
    /* semicolon and slash-slash comments to end of line (outside
     * literals), plus same-line block comments */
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
        if (c == ';') { text->len = i; return true; }
        if (c == '/' && i + 1 < text->len && text->ptr[i + 1] == '/') { text->len = i; return true; }
        if (c == '/' && i + 1 < text->len && text->ptr[i + 1] == '*') {
            const char *close = strstr(text->ptr + i + 2, "*/");
            if (!close) { text->len = i; return true; }
            /* excise the comment, joining the remainder */
            size_t tail = text->len - (size_t)(close + 2 - text->ptr);
            memmove((char *)text->ptr + i, close + 2, tail);
            text->len -= (size_t)(close + 2 - text->ptr) - i;
            i--;
            continue;
        }
    }
    return true;
}

static void asm_x86_walk(const char *source, bool mode64, int pass, uint32_t rel0,
                         uint32_t *offset, uint32_t capacity, bool link) {
    bool mode = mode64;
    /* .code64/.code32 are handled inside the directive path by re-walking:
     * mode switches change encodings, so track them here per statement. */
    for (int line = 1; *source; line++) {
        const char *end = strchr(source, '\n');
        if (!end) end = source + strlen(source);
        CfStr text = asm_trim(cf_str_between(source, end));
        source = end + (*end == '\n');
        if (!text.len || text.ptr[0] == '#') continue;
        asm_x86_strip_comment(&text);
        text = asm_trim(text);
        if (!text.len) continue;
        /* peek mnemonic for .code64/.code32 mode switches */
        {
            CfStr probe = text;
            /* skip label prefixes for the probe */
            for (;;) {
                const char *colon = memchr(probe.ptr, ':', probe.len);
                if (!colon) break;
                CfStr nm = asm_trim(cf_str_between(probe.ptr, colon));
                bool bad = false;
                for (size_t i = 0; i < nm.len; i++)
                    if (nm.ptr[i] == ' ' || nm.ptr[i] == '\t' || nm.ptr[i] == '(' || nm.ptr[i] == '%')
                        bad = true;
                if (bad || !nm.len) break;
                probe = asm_trim(cf_str(colon + 1, probe.len - (size_t)(colon + 1 - probe.ptr)));
                if (!probe.len) break;
            }
            if (probe.len >= 7 && !memcmp(probe.ptr, ".code64", 7)) mode = true;
            else if (probe.len >= 7 && !memcmp(probe.ptr, ".code32", 7)) mode = false;
        }
        asm_x86_statement(text, mode, pass, rel0, offset, capacity, link, line);
    }
}

static void cf_assemble_x86_file(const char *source, const char *path, int arch) {
    int64_t start = cf_now_ns();
    cf_reset_ir();
    g_cf.str_used = 0;
    g_cf.parse_ns = g_cf.ir_gen_ns = g_cf.opt_ns = 0;
    g_cf.stat_nodes_live = g_cf.stat_dsp_fusions = 0;
    g_cf.diagnostic_file = path;
    bool link = cf_link_active();
    uint32_t offset = link ? g_cf.jit_base_off : 0;
    uint32_t rel0 = offset;
    uint32_t capacity = cf_jit_capacity();
    s_asm_nlabels = 0;
    s_asm_nnumlabels = 0;
    s_asm_nequates = 0;
    cf_fabric_write_enable();
    asm_x86_walk(source, arch == ARCH_X64, 1, rel0, &offset, capacity, link);
    offset = rel0;
    asm_x86_walk(source, arch == ARCH_X64, 2, rel0, &offset, capacity, link);
    g_cf.jit_len = offset;
    if (!link) {
        cf_fabric_exec_enable();
        if (arch == HOST_ARCH) cf_fabric_flush_icache(g_cf.jit_buf, offset);
    }
    g_cf.diagnostic_file = NULL;
    for (uint32_t i = 0; i < g_cf.core_count; i++) {
        const IPCore *core = &g_cf.cores[i];
        if (!core->is_defined) cf_die(0, "assembly symbol '%s' has no definition", core->name);
        if (core->jit_offset < offset && !strcmp(core->name, "main")) g_cf.main_core_id = (int32_t)i;
    }
    g_cf.compile_ns = g_cf.codegen_ns = cf_now_ns() - start;
}

void cf_assemble(const char *source, const char *path) {
    int arch = g_cf.target_arch;
    if (arch != ARCH_ARM64 && arch != ARCH_X64 && arch != ARCH_RV64 && arch != ARCH_RV32 && arch != ARCH_WASM)
        cf_die(0, "assembly requires an ARM64, x86-64, RISC-V or Wasm target");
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

/* Emit a memory ModRM(+SIB+disp) for [base + index*scale + disp]. With no
 * index/disp this is the classic [reg] form (disp8=0 forced for ebp/r13). */
static void x86_emit_mem(X86AsmInsn *out, uint8_t reg, const X86AsmArg *m) {
    if (m->abs_disp) {
        x86_emit(out, (uint8_t)(((reg & 7u) << 3) | 4u));
        x86_emit(out, 0x25);
        if (m->sym.len) x86_note_reloc(out, X86_RELOC_ABS32, m, out->len);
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
        if (m->sym.len) x86_note_reloc(out, X86_RELOC_ABS32, m, out->len);
        x86_emit32(out, (uint32_t)m->imm);
        return;
    }
    uint8_t mod;
    int32_t disp = m->has_disp ? m->imm : 0;
    /* GAS folds disp8=0 away unless the base forces it (rbp/r13). */
    bool need_disp = m->has_disp && (disp != 0 || (m->reg & 7u) == 5);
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
    else if (mod == 2) x86_emit32(out, (uint32_t)disp);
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
    if (size == 2) x86_emit(out, 0x66);
    if (mode64) {
        unsigned rex = 0x40;
        if (size == 3) rex |= 8;
        /* Byte registers spl/bpl/sil/dil (4..7) need some REX byte present
         * or they encode as the legacy high-byte registers. */
        bool need_rex = rex != 0x40;
        if (size == 1) {
            if (regop && regop->kind == X86A_REG && regop->reg >= 4 && regop->reg <= 7) need_rex = true;
            if (rmop && rmop->kind == X86A_REG && rmop->reg >= 4 && rmop->reg <= 7) need_rex = true;
            if (rmop && rmop->kind == X86A_MEM && rmop->reg >= 4 && rmop->reg <= 7) need_rex = true;
        }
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

static bool x86_asm_encode_impl(CfStr mnemonic, const X86AsmArg *args, unsigned nargs,
                                X86AsmInsn *out, bool mode64) {
    out->len = 0;
    out->reloc_kind = X86_RELOC_NONE;
    out->reloc_off = 0;
    out->reloc_irlabel = 0;
    out->reloc_imm = 0;
    out->reloc_sym = (CfStr){0};
    CfStr m = mnemonic;
    bool movabs = x86_asm_is(m, "movabs");
    if (movabs) m = CF_STR_LIT("mov");
    const X86AsmArg *a0 = nargs > 0 ? &args[0] : NULL;
    const X86AsmArg *a1 = nargs > 1 ? &args[1] : NULL;
    const X86AsmArg *a2 = nargs > 2 ? &args[2] : NULL;

    /* --- String operations (implicit operands, optional size suffix) --- */
    {
        static const struct { const char *name; uint8_t b, w; } strs[] = {
            {"movs", 0xA4, 0xA5}, {"stos", 0xAA, 0xAB}, {"lods", 0xAC, 0xAD},
            {"scas", 0xAF, 0xAE}, {"cmps", 0xA6, 0xA7}, {"ins", 0x6C, 0x6D},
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
                if (sz == 2) x86_emit(out, 0x66);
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
    if (!movabs && m.len >= 2 && m.ptr[0] == 'j' && !x86_asm_is(m, "jmp")) {
        int ci = x86_cc_index(cf_str(m.ptr + 1, m.len - 1));
        if (ci >= 0 && a0 && (a0->kind == X86A_LABEL || a0->kind == X86A_IRLABEL)) {
            x86_emit(out, 0x0F); x86_emit(out, (uint8_t)(0x80 + ci));
            x86_emit32(out, 0);
            x86_note_reloc(out, X86_RELOC_PC32, a0, (uint8_t)(out->len - 4));
            return true;
        }
    }
    if (x86_asm_is(m, "ljmp")) {
        /* Far jump through memory: FF /5 (ljmpl *mem in reboot.c). */
        if (!a0 || a0->kind != X86A_MEM) return false;
        x86_prefix(out, mode64, 3, a0->seg, NULL, a0);
        x86_emit(out, 0xFF);
        x86_emit_mem(out, 5, a0);
        return true;
    }
    if (x86_asm_is(m, "jmp") || x86_asm_is(m, "call")) {
        if (!a0) return false;
        bool call = x86_asm_is(m, "call");
        if ((a0->kind == X86A_LABEL || a0->kind == X86A_IRLABEL)) {
            x86_emit(out, call ? 0xE8 : 0xE9);
            x86_emit32(out, 0);
            x86_note_reloc(out, call ? X86_RELOC_PLT32 : X86_RELOC_PC32, a0,
                           (uint8_t)(out->len - 4));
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
            {"fnstsw", 0xDF, 7}, {"fstsw", 0xDF, 7},
            {"fnstcw", 0xD9, 7}, {"fstcw", 0xD9, 7}, {"fldcw", 0xD9, 5},
            {"fnstenv", 0xD9, 6}, {"fstenv", 0xD9, 6},
        };
        for (unsigned i = 0; i < sizeof(xf) / sizeof(xf[0]); i++) {
            if (!x86_asm_is(m, xf[i].name)) continue;
            if (!a0 || a0->kind != X86A_MEM) return false;
            /* fstcw/fstenv/fstsw (no 'n') carry a WAIT prefix in GAS. */
            if (!strcmp(xf[i].name, "fstcw") || !strcmp(xf[i].name, "fstenv") ||
                !strcmp(xf[i].name, "fstsw")) x86_emit(out, 0x9B);
            x86_prefix(out, mode64, 0, a0->seg, NULL, a0);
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
    if (m.len > 1 && !x86_asm_is(m, "sbb") && !x86_asm_is(m, "sub") && !x86_asm_is(m, "cmovl") &&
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
    /* No suffix: GAS infers operand size from register operand widths. */
    if (!had_suffix && size == 0 &&
        ((a0 && a0->kind == X86A_REG && a0->size == 3) ||
         (a1 && a1->kind == X86A_REG && a1->size == 3)))
        size = 3;

    /* --- No-operand instructions --- */
    if (x86_asm_is(m, "nop"))    { x86_emit(out, 0x90); return true; }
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
    if (x86_asm_is(m, "pushf") || x86_asm_is(m, "pushfq"))  { x86_emit(out, 0x9C); return true; }
    if (x86_asm_is(m, "popf") || x86_asm_is(m, "popfq"))   { x86_emit(out, 0x9D); return true; }
    if (x86_asm_is(m, "lret"))   { if (mode64 && size == 3) x86_emit(out, 0x48); x86_emit(out, 0xCB); return true; }
    if (x86_asm_is(m, "leave"))  { x86_emit(out, 0xC9); return true; }
    if (x86_asm_is(m, "ret") && nargs == 0) { x86_emit(out, 0xC3); return true; }
    if (x86_asm_is(m, "iret"))   { if (size == 3 || (mode64 && size == 0)) x86_emit(out, 0x48); x86_emit(out, 0xCF); return true; }
    if (x86_asm_is(m, "syscall")){ x86_emit(out, 0x0F); x86_emit(out, 0x05); return true; }
    if (x86_asm_is(m, "sysret")) { x86_emit(out, 0x0F); x86_emit(out, 0x07); return true; }
    if (x86_asm_is(m, "sysenter")){ x86_emit(out, 0x0F); x86_emit(out, 0x34); return true; }
    if (x86_asm_is(m, "sysexit")){ x86_emit(out, 0x0F); x86_emit(out, 0x35); return true; }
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
            x86_emit(out, (uint8_t)(in ? 0xE4 : 0xE6));
            x86_emit(out, (uint8_t)port->imm64);
        } else {
            x86_emit(out, (uint8_t)(in ? 0xEC : 0xEE));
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
            /* pushq $1f: imm32 placeholder patched by the caller's pendref. */
            if (!push) return false;
            x86_emit(out, 0x68); x86_emit32(out, 0);
            x86_note_reloc(out, X86_RELOC_ABS32, a0, (uint8_t)(out->len - 4));
            return true;
        }
        if (a0->kind == X86A_IMM) {
            if (!push) return false;
            if (a0->imm64 >= -128 && a0->imm64 <= 127) {
                x86_emit(out, 0x6A); x86_emit(out, (uint8_t)a0->imm64);
            } else if (a0->imm64 >= -2147483648LL && a0->imm64 <= 2147483647LL) {
                x86_emit(out, 0x68); x86_emit32(out, (uint32_t)a0->imm64);
            } else return false;
            return true;
        }
        if (a0->cr || a0->dr || x86_is_seg_reg(a0)) return false;
        if (a0->kind == X86A_REG) {
            x86_prefix(out, mode64, size, a0->seg, NULL, a0);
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
    if (x86_asm_is(m, "imul")) {
        if (!a0 || !a1 || a0->kind != X86A_REG || a1->kind != X86A_REG) return false;
        x86_prefix(out, mode64, size, 0, a1, a0);
        x86_emit(out, 0x0F); x86_emit(out, 0xAF);
        x86_emit_modrm(out, a1->reg, a0->reg);
        return true;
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
            x86_prefix(out, mode64, size, 0, NULL, gp);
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
                x86_note_reloc(out, X86_RELOC_ABS32, a0, (uint8_t)(out->len - 4));
                return true;
            }
            if (size == 0) {
                x86_prefix(out, mode64, size, 0, NULL, a1);
                x86_emit(out, (uint8_t)(0xB8 + (a1->reg & 7)));
                x86_emit32(out, 0);
                x86_note_reloc(out, X86_RELOC_ABS32, a0, (uint8_t)(out->len - 4));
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
            if (a1->reg == 0 && size == 0 && !mode64) { x86_emit(out, 0xB8); x86_emit32(out, (uint32_t)a0->imm); return true; }
            x86_prefix(out, mode64, size, 0, NULL, a1);
            x86_emit(out, (uint8_t)((size == 1 ? 0xB0 : 0xB8) + (a1->reg & 7)));
            if (size == 1) x86_emit(out, (uint8_t)a0->imm64);
            else if (size == 2) x86_emit16(out, (uint16_t)a0->imm64);
            else x86_emit32(out, (uint32_t)a0->imm64);
            return true;
        }
        if (a0->kind == X86A_REG && a1->kind == X86A_REG) {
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
                x86_prefix(out, mode64, size, 0, a0, a1);
                x86_emit(out, (uint8_t)((size == 1 ? 0x00 : 0x01) | (sub << 3)));
                x86_emit_modrm(out, a0->reg, a1->reg);
                return true;
            }
            if (a0->kind == X86A_IMM && a1->kind == X86A_REG) {
                x86_prefix(out, mode64, size, 0, NULL, a1);
                if (a0->imm64 >= -128 && a0->imm64 <= 127) {
                    x86_emit(out, 0x83); x86_emit_modrm(out, sub, a1->reg); x86_emit(out, (uint8_t)a0->imm64);
                } else if (a0->imm64 >= -2147483648LL && a0->imm64 <= 2147483647LL) {
                    x86_emit(out, 0x81); x86_emit_modrm(out, sub, a1->reg); x86_emit32(out, (uint32_t)a0->imm64);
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
                x86_prefix(out, mode64, size, a0->seg, a0, a1);
                x86_emit(out, (uint8_t)((size == 1 ? 0x00 : 0x01) | (sub << 3)));
                x86_emit_mem(out, a0->reg, a1);
                return true;
            }
            if (a0->kind == X86A_IMM && a1->kind == X86A_MEM) {
                x86_prefix(out, mode64, size, a1->seg, NULL, a1);
                if (a0->imm64 >= -128 && a0->imm64 <= 127) {
                    x86_emit(out, 0x83); x86_emit_mem(out, sub, a1); x86_emit(out, (uint8_t)a0->imm64);
                } else if (a0->imm64 >= -2147483648LL && a0->imm64 <= 2147483647LL) {
                    x86_emit(out, 0x81); x86_emit_mem(out, sub, a1); x86_emit32(out, (uint32_t)a0->imm64);
                } else return false;
                return true;
            }
            return false;
        }
    }

    /* --- test --- */
    if (x86_asm_is(m, "test")) {
        if (!a0 || !a1) return false;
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
            else if (a0->imm64 < -2147483648LL || a0->imm64 > 2147483647LL) return false;
            x86_prefix(out, mode64, size, 0, NULL, a1);
            x86_emit(out, size == 1 ? 0xF6 : 0xF7); x86_emit_modrm(out, 0, a1->reg);
            if (size == 1) x86_emit(out, (uint8_t)a0->imm64); else x86_emit32(out, (uint32_t)a0->imm64);
            return true;
        }
        if (a0->kind == X86A_IMM && a1->kind == X86A_MEM) {
            if (size == 1) { if (a0->imm64 < -128 || a0->imm64 > 255) return false; }
            else if (a0->imm64 < -2147483648LL || a0->imm64 > 2147483647LL) return false;
            x86_prefix(out, mode64, size, a1->seg, NULL, a1);
            x86_emit(out, size == 1 ? 0xF6 : 0xF7); x86_emit_mem(out, 0, a1);
            if (size == 1) x86_emit(out, (uint8_t)a0->imm64); else x86_emit32(out, (uint32_t)a0->imm64);
            return true;
        }
        return false;
    }

    /* --- xchg --- */
    if (x86_asm_is(m, "xchg")) {
        if (!a0 || !a1) return false;
        if (a0->kind == X86A_REG && a1->kind == X86A_REG) {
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
            x86_emit(out, 0x0F); x86_emit(out, (uint8_t)(op + 8));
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
                    x86_emit(out, size == 1 ? 0xD0 : 0xD1);
                    x86_emit_modrm(out, sh[i].sub, dst->reg);
                    return true;
                }
                if (dst->kind == X86A_MEM) {
                    x86_prefix(out, mode64, size, dst->seg, NULL, dst);
                    x86_emit(out, size == 1 ? 0xD0 : 0xD1);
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

    /* --- cmovcc --- */
    if (m.len >= 5 && !memcmp(m.ptr, "cmov", 4)) {
        int ci = x86_cc_index(cf_str(m.ptr + 4, m.len - 4));
        if (ci >= 0) {
            unsigned i = (unsigned)ci;
                if (!a0 || !a1) return false;
                if (a0->kind == X86A_REG && a1->kind == X86A_REG) {
                    x86_prefix(out, mode64, size, 0, a1, a0);
                    x86_emit(out, 0x0F); x86_emit(out, (uint8_t)(0x40 + i));
                    x86_emit_modrm(out, a1->reg, a0->reg);
                    return true;
                }
                if (a0->kind == X86A_MEM && a1->kind == X86A_REG) {
                    x86_prefix(out, mode64, size, a0->seg, a1, a0);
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
        x86_prefix(out, mode64, size, mem->seg, NULL, mem);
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
            x86_emit(out, 0x0F); x86_emit(out, 0x01);
            if (a0->kind == X86A_MEM) x86_emit_mem(out, dt[i].sub, a0);
            else if (a0->kind == X86A_REG) x86_emit_modrm(out, dt[i].sub, a0->reg);
            else return false;
            return true;
        }
    }

    /* --- jmp / jcc / call --- */
    if (!movabs && m.len >= 2 && m.ptr[0] == 'j' && !x86_asm_is(m, "jmp")) {
        int ci = x86_cc_index(cf_str(m.ptr + 1, m.len - 1));
        if (ci >= 0 && a0 && (a0->kind == X86A_LABEL || a0->kind == X86A_IRLABEL)) {
            x86_emit(out, 0x0F); x86_emit(out, (uint8_t)(0x80 + ci));
            x86_emit32(out, 0);
            x86_note_reloc(out, X86_RELOC_PC32, a0, (uint8_t)(out->len - 4));
            return true;
        }
    }
    if (x86_asm_is(m, "ljmp")) {
        /* Far jump through memory: FF /5 (ljmpl *mem in reboot.c). */
        if (!a0 || a0->kind != X86A_MEM) return false;
        x86_prefix(out, mode64, 3, a0->seg, NULL, a0);
        x86_emit(out, 0xFF);
        x86_emit_mem(out, 5, a0);
        return true;
    }
    if (x86_asm_is(m, "jmp") || x86_asm_is(m, "call")) {
        if (!a0) return false;
        bool call = x86_asm_is(m, "call");
        if ((a0->kind == X86A_LABEL || a0->kind == X86A_IRLABEL)) {
            x86_emit(out, call ? 0xE8 : 0xE9);
            x86_emit32(out, 0);
            x86_note_reloc(out, call ? X86_RELOC_PLT32 : X86_RELOC_PC32, a0,
                           (uint8_t)(out->len - 4));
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

    /* --- invpcid mem, reg: 0F 38 F3 /r (AT&T order) --- */
    if (x86_asm_is(m, "invpcid")) {
        if (!a0 || !a1 || a0->kind != X86A_MEM || a1->kind != X86A_REG) return false;
        x86_prefix(out, mode64, size, a0->seg, a1, a0);
        x86_emit(out, 0x0F); x86_emit(out, 0x38); x86_emit(out, 0xF3);
        x86_emit_mem(out, a1->reg, a0);
        return true;
    }
    /* --- rdfsbase/wrfsbase/rdgsbase/wrgsbase: F3 0F AE /0..3 --- */
    {
        static const struct { const char *name; uint8_t sub; } fsg[] = {
            {"rdfsbase", 0}, {"wrfsbase", 1}, {"rdgsbase", 2}, {"wrgsbase", 3},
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
    return x86_asm_encode_impl(mnemonic, args, nargs, out, false);
}

bool cf_x64_asm_encode(CfStr mnemonic, const X86AsmArg *args, unsigned nargs, X86AsmInsn *out) {
    return x86_asm_encode_impl(mnemonic, args, nargs, out, true);
}
