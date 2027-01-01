#include "holyc.h"
#include "assembly.h"

#include <ctype.h>
#include <strings.h>

static bool is(HcToken *t, const char *s) {
    return t && t->str && t->kind != TK_STR && !strcmp(t->str, s);
}

AholyAsm *hc_asm_parse(Aholyc *cc, HcToken **rest, int id) {
    HcToken *start = *rest;
    if (!is(start->next, "{")) hc_error_tok(cc, start, "expected '{' after asm");
    AholyAsm *block = hc_xcalloc(cc, 1, sizeof(*block));
    block->tok = start;
    block->id = id;
    block->begin = start->next->next;
    HcToken *t = start->next->next;
    for (; !is(t, "}"); t = t->next) {
        if (t->kind == TK_EOF) hc_error_tok(cc, start, "unterminated asm block");
        if (is(t, "&") && t->next->kind == TK_ID) {
            AholyAsmOperand *a = hc_xcalloc(cc, 1, sizeof(*a));
            a->name = t->next->str;
            a->tok = t;
            if (block->operand_tail) block->operand_tail->next = a;
            else block->operands = a;
            block->operand_tail = a;
        }
    }
    block->end = t;
    *rest = is(t->next, ";") ? t->next->next : t->next;
    return block;
}

typedef struct HcAsmCode {
    struct HcAsmCode *next;
    HcToken *tok;
    AsmInsn ins, extra;
    const char *target;
    int offset;
} HcAsmCode;

typedef struct Label {
    struct Label *next;
    const char *name;
    int offset;
} Label;

typedef struct {
    const char *name;
    HcObj *local;
    bool used;
} ArgReg;

static const char *const x64_regs[] = {
    "rax", "rcx", "rdx", "rbx", "rsp", "rbp", "rsi", "rdi",
    "r8", "r9", "r10", "r11", "r12", "r13", "r14", "r15"
};

static int regno(const char *s) {
    if (cf_abi_arch() == ARCH_X64) {
        for (int i = 0; i < 16; i++)
            if (!strcmp(s, x64_regs[i])) return i;
    } else if (cf_abi_arch() == ARCH_ARM64) {
        if (*s == 'x' && isdigit((unsigned char)s[1])) {
            char *end;
            long r = strtol(s + 1, &end, 10);
            if (!*end && r <= 30) return (int)r;
        }
    } else if (*s && s[1] >= '0' && s[1] <= '7' && !s[2]) {
        int n = s[1] - '0';
        if (*s == 'a') return 10 + n;
        if (*s == 't' && n <= 6) return n < 3 ? 5 + n : 25 + n;
    }
    return -1;
}

/* These leaf routines cannot save registers in a compiler-generated frame.
 * Only accept destinations that the calling convention lets them clobber. */
static void check_destination(Aholyc *cc, HcToken *t, const char *op, const char *operands) {
    if (!strcmp(op, "str")) return;
    char dest[8];
    size_t n = strcspn(operands, ",");
    if (!n || n >= sizeof(dest)) return;
    memcpy(dest, operands, n);
    dest[n] = 0;
    if (cf_abi_arch() == ARCH_ARM64 && *dest == 'w') *dest = 'x';
    int r = regno(dest);
    if (r < 0) return;
    bool saved = cf_abi_arch() == ARCH_ARM64 ? r >= 18 :
        cf_abi_arch() == ARCH_X64 && ((r >= 3 && r <= (cf_target_windows() ? 7 : 5)) || r >= 12);
    if (saved) hc_error_tok(cc, t, "asm cannot clobber reserved register '%s'", dest);
}

static int arg_registers(ArgReg *regs) {
    static const char *const arm[] = {"x0","x1","x2","x3","x4","x5","x6","x7"};
    static const char *const rv[] = {"a0","a1","a2","a3","a4","a5","a6","a7"};
    static const char *const sysv[] = {"rdi","rsi","rdx","rcx","r8","r9"};
    static const char *const win[] = {"rcx","rdx","r8","r9"};
    bool x64 = cf_abi_arch() == ARCH_X64;
    const char *const *names = x64 ? (cf_target_windows() ? win : sysv) :
        cf_abi_arch() == ARCH_ARM64 ? arm : rv;
    int n = x64 ? (cf_target_windows() ? 4 : 6) : 8;
    for (int i = 0; i < n; i++) regs[i].name = names[i];
    return n;
}

/* Choose address arguments only from registers the block does not mention. */
/* AUDIT[ORANGE] HOLYC-17 (source): narrow inline-asm ISA; x64 sub-reg alias blind spot in bind_locals */
static int bind_locals(Aholyc *cc, AholyAsm *block, ArgReg *regs) {
    int count = arg_registers(regs);
    for (HcToken *t = block->begin; t != block->end; t = t->next) {
        if (t->kind != TK_ID) continue;
        for (int i = 0; i < count; i++) {
            const char *r = regs[i].name;
            if (!strcasecmp(t->str, r) ||
                (*r == 'x' && tolower((unsigned char)*t->str) == 'w' && !strcmp(t->str+1, r+1)) ||
                (!strcmp(r, "rcx") && !strcasecmp(t->str, "syscall")))
                regs[i].used = true;
        }
    }
    int nargs = 0;
    for (AholyAsmOperand *a = block->operands; a; a = a->next) {
        int i = 0;
        while (i < count && (regs[i].used || (regs[i].local && regs[i].local != a->var))) i++;
        if (i == count) hc_error_tok(cc, a->tok, "no free argument register for '&%s'", a->name);
        regs[i].local = a->var;
        a->index = i;
        if (nargs <= i) nargs = i + 1;
    }
    return nargs;
}

static bool immediate(const char *s, int min, int max, int *out) {
    if (*s == '#') s++;
    char *end;
    long long n = strtoll(s, &end, 10);
    if (end == s || *end || n < min || n > max) return false;
    *out = (int)n;
    return true;
}

static int base_reg(const char *s) {
    char reg[8];
    int n = 0;
    if (sscanf(s, "[%7[a-z0-9]]%n", reg, &n) == 1 && n && !s[n]) return regno(reg);
    return -1;
}

static AsmInsn arm64_insn(HcAsmCode *c, const char *op, char **args, int count) {
    int imm;
    if (count == 1 && !strcmp(op, "svc") && immediate(args[0], 0, 65535, &imm))
        return (AsmInsn){0xd4000001u | (imm << 5), 4};
    if (count == 1 && (!strcmp(op, "b.ne") || !strcmp(op, "b.eq"))) {
        c->target = args[0];
        return (AsmInsn){0x54000000u | (op[2] == 'n'), 4};
    }
    int rd = regno(args[0]);
    if (rd < 0) return (AsmInsn){0};
    if (count == 2 && (!strcmp(op, "ldr") || !strcmp(op, "str"))) {
        int rn = base_reg(args[1]);
        if (rn >= 0) return (AsmInsn){(*op == 'l' ? 0xf9400000u : 0xf9000000u) | rn << 5 | rd, 4};
    }
    if (count == 3 && (!strcmp(op, "add") || !strcmp(op, "sub") ||
                       !strcmp(op, "adds") || !strcmp(op, "subs"))) {
        int rn = regno(args[1]);
        if (rn >= 0 && immediate(args[2], 0, 4095, &imm)) {
            uint32_t bits = *op == 'a' ? 0x91000000u : 0xd1000000u;
            if (op[3]) bits |= 0x20000000u;
            return (AsmInsn){bits | imm << 10 | rn << 5 | rd, 4};
        }
    }
    return (AsmInsn){0};
}

static AsmInsn x64_insn(HcAsmCode *c, const char *op, char **args, int count) {
    if (!count && !strcmp(op, "syscall")) return (AsmInsn){0x050f, 2};
    if (count == 1 && (!strcmp(op,"jnz") || !strcmp(op,"jne") ||
                       !strcmp(op,"jz") || !strcmp(op,"je"))) {
        c->target = args[0];
        return (AsmInsn){op[1] == 'n' ? 0x75u : 0x74u, 2};
    }
    if (count != 2) return (AsmInsn){0};
    int dst = regno(args[0]), src = regno(args[1]), imm;
    if (!strcmp(op, "mov") || !strcmp(op, "movq")) {
        if (dst >= 0 && immediate(args[1], INT32_MIN, INT32_MAX, &imm)) {
            c->extra = (AsmInsn){(uint32_t)imm, 4};
            return (AsmInsn){0xc0c748u | (dst >> 3) | ((dst & 7) << 16), 3};
        }
        bool store = dst < 0;
        int r = store ? src : dst;
        int base = store ? base_reg(args[0]) : src >= 0 ? src : base_reg(args[1]);
        bool direct = dst >= 0 && src >= 0;
        if (r >= 0 && base >= 0 && (direct || ((base & 7) != 4 && (base & 7) != 5))) {
            uint32_t rex = 0x48 | (r >> 3) << 2 | (base >> 3);
            int modrm = (direct ? 0xc0 : 0) | (r & 7) << 3 | (base & 7);
            return (AsmInsn){rex | (store ? 0x8900 : 0x8b00) | modrm << 16, 3};
        }
    }
    if (dst >= 0 && (!strcmp(op, "addq") || !strcmp(op, "subq") ||
                     !strcmp(op, "add") || !strcmp(op, "sub")) && immediate(args[1], -128, 127, &imm)) {
        uint32_t bits = *op == 'a' ? 0xc08348 : 0xe88348;
        return (AsmInsn){bits | (dst >> 3) | (dst & 7) << 16 | (uint32_t)imm << 24, 4};
    }
    return (AsmInsn){0};
}

static AsmInsn rv64_insn(HcAsmCode *c, const char *op, char **args, int count) {
    if (!count && !strcmp(op, "ecall")) return (AsmInsn){0x73, 4};
    int rd = regno(args[0]), imm;
    if (rd < 0) return (AsmInsn){0};
    if (count == 2 && (!strcmp(op, "bnez") || !strcmp(op, "beqz"))) {
        c->target = args[1];
        return (AsmInsn){(op[1] == 'n' ? 0x1063u : 0x63u) | rd << 15, 4};
    }
    if ((count == 2 && !strcmp(op, "li")) || (count == 3 && !strcmp(op, "addi"))) {
        int rs = count == 2 ? 0 : regno(args[1]);
        if (rs >= 0 && immediate(args[count-1], -2048, 2047, &imm))
            return (AsmInsn){(uint32_t)imm << 20 | rs << 15 | rd << 7 | 0x13, 4};
    }
    if (count == 2 && (!strcmp(op, "ld") || !strcmp(op, "sd"))) {
        char base[8];
        int n = 0;
        if (sscanf(args[1], "0(%7[a-z0-9])%n", base, &n) == 1 && n && !args[1][n]) {
            int rs = regno(base);
            if (rs >= 0) return (AsmInsn){(uint32_t)rs << 15 |
                (*op == 'l' ? 0x3003 | rd << 7 : 0x3023 | rd << 20), 4};
        }
    }
    return (AsmInsn){0};
}

static Label *lookup(Label *list, const char *name) {
    for (; list; list = list->next) if (!strcmp(list->name, name)) return list;
    return NULL;
}

static void fix_branch(Aholyc *cc, HcAsmCode *c, Label *labels) {
    Label *label = lookup(labels, c->target);
    if (!label) hc_error_tok(cc, c->tok, "unknown asm label '%s'", c->target);
    int d = label->offset - c->offset;
    if (cf_abi_arch() == ARCH_X64) {
        d -= 2;
        if (d < -128 || d > 127) hc_error_tok(cc, c->tok, "short branch out of range");
        c->ins.bits |= (uint32_t)(uint8_t)d << 8;
    } else if (cf_abi_arch() == ARCH_ARM64) {
        if (d < -1048576 || d >= 1048576) hc_error_tok(cc, c->tok, "branch out of range");
        c->ins.bits |= ((uint32_t)(d / 4) & 0x7ffff) << 5;
    } else {
        if (d < -4096 || d >= 4096) hc_error_tok(cc, c->tok, "branch out of range");
        uint32_t u = (uint32_t)d;
        c->ins.bits |= (u & 0x1000) << 19 | (u & 0x7e0) << 20 | (u & 0x1e) << 7 | (u & 0x800) >> 4;
    }
}

static void append(Aholyc *cc, HcToken *t, char *out, size_t cap, const char *s) {
    size_t i = strlen(out);
    if (!s || i + strlen(s) >= cap) hc_error_tok(cc, t, "invalid or oversized asm operand");
    while (*s) out[i++] = tolower((unsigned char)*s++);
    out[i] = 0;
}

/* Reconstitute one instruction after macro expansion. Separators may be
 * newlines or semicolons. Treat @@ labels as private to this block. */
static bool encode(Aholyc *cc, AholyAsm *block, ArgReg *regs, bool module) {
    HcAsmCode **tail = &block->code;
    Label *labels = NULL;
    AholyAsmOperand *local = block->operands;
    bool fixed = true, ends_ret = false;
    int offset = 0;
    for (HcToken *t = block->begin; t != block->end;) {
        if (is(t, ";")) { t = t->next; continue; }
        HcToken *start = t;
        char name[128] = "", operands[256] = "";
        if (is(t, "@") && is(t->next, "@")) {
            t = t->next->next;
            if (t->kind != TK_ID || !is(t->next, ":")) hc_error_tok(cc, t, "expected @@label:");
            append(cc, t, name, sizeof(name), "@@");
            append(cc, t, name, sizeof(name), t->str);
            if (lookup(labels, name)) hc_error_tok(cc, t, "duplicate asm label '%s'", name);
            Label *l = hc_xmalloc(cc, sizeof(*l));
            *l = (Label){labels, hc_xstrdup(cc, name), offset};
            labels = l;
            t = t->next->next;
            ends_ret = false;
            continue;
        }
        if (t->kind != TK_ID && t->kind != TK_KEYWORD) hc_error_tok(cc, t, "expected assembly mnemonic");
        append(cc, t, name, sizeof(name), t->str);
        t = t->next;
        if (is(t, ".")) {
            append(cc, t, name, sizeof(name), ".");
            t = t->next;
            if (t->kind != TK_ID) hc_error_tok(cc, t, "expected assembly condition");
            append(cc, t, name, sizeof(name), t->str);
            t = t->next;
        }
        while (t != block->end && !is(t, ";") && t->line == start->line) {
            if (local && local->tok == t) {
                const char *r = regs[local->index].name;
                local = local->next;
                t = t->next->next;
                if (cf_abi_arch() == ARCH_X64 && is(t, "[") && t->next->str &&
                    !strcasecmp(t->next->str, "rbp") && is(t->next->next, "]")) {
                    append(cc, t, operands, sizeof(operands), "[");
                    append(cc, t, operands, sizeof(operands), r);
                    append(cc, t, operands, sizeof(operands), "]");
                    t = t->next->next->next;
                } else append(cc, t, operands, sizeof(operands), r);
                continue;
            }
            if (t->kind == TK_STR) hc_error_tok(cc, t, "unexpected string in asm");
            const char *s = t->kind == TK_NUM || t->kind == TK_CHR ?
                hc_xasprintf(cc, "%lld", (long long)t->ival) : t->str;
            append(cc, t, operands, sizeof(operands), s);
            t = t->next;
        }
        HcAsmCode *c = hc_xcalloc(cc, 1, sizeof(*c));
        *tail = c;
        tail = &c->next;
        c->tok = start;
        c->offset = offset;
        check_destination(cc, start, name, operands);
        ends_ret = !strcmp(name, "ret");
        CfStr mnemonic = cf_str_cstr(name), ops = cf_str_cstr(operands);
        c->ins = cf_asm_fixed(cf_abi_arch(), mnemonic, ops);
        if (!c->ins.size) {
            fixed = false;
            c->ins = cf_asm_file_insn(cf_abi_arch(), mnemonic, ops);
        }
        if (!c->ins.size) {
            char *args[3] = {hc_xstrdup(cc, operands)};
            int count = *operands ? 1 : 0;
            for (char *s = args[0]; *s; s++) {
                if (*s != ',') continue;
                if (count == 3 || s == args[0] || !s[1] || s[1] == ',')
                    hc_error_tok(cc, start, "invalid asm operand list");
                *s = 0;
                args[count++] = s + 1;
            }
            if (cf_abi_arch() == ARCH_ARM64) c->ins = arm64_insn(c, name, args, count);
            else if (cf_abi_arch() == ARCH_X64) c->ins = x64_insn(c, name, args, count);
            else c->ins = rv64_insn(c, name, args, count);
            if (!c->ins.size) hc_error_tok(cc, start, "unsupported asm instruction '%s %s'", name, operands);
        }
        offset += c->ins.size + c->extra.size;
    }
    if (module && !ends_ret) hc_error_tok(cc, block->tok, "assembly function must end with RET");
    if (!fixed && !ends_ret) {
        *tail = hc_xcalloc(cc, 1, sizeof(**tail));
        (*tail)->tok = block->end;
        (*tail)->ins = cf_asm_file_insn(cf_abi_arch(), CF_STR_LIT("ret"), CF_STR_LIT(""));
    }
    for (HcAsmCode *c = block->code; c; c = c->next)
        if (c->target) fix_branch(cc, c, labels);
    return fixed;
}

void hc_asm_bind(Aholyc *cc, HcProgram *program) {
    for (AholyAsm *block = program->asms; block; block = block->next) {
        HcToken *label = block->begin;
        if (label->kind != TK_ID || !is(label->next, ":"))
            hc_error_tok(cc, label, "expected assembly function label");
        block->begin = label->next->next;
        if (is(block->begin, ":")) block->begin = block->begin->next;
        HcObj *fn = program->funcs;
        while (fn && (!fn->link_name || strcmp(label->str, fn->link_name))) fn = fn->next;
        if (!fn || !fn->is_extern || fn->body)
            hc_error_tok(cc, label, "expected a unique _extern declaration for '%s'", label->str);
        fn->is_extern = false;
        fn->body = hc_xcalloc(cc, 1, sizeof(*fn->body));
        *fn->body = (HcNode){.kind = ND_ASM, .tok = label, .as.asm_block = block};
    }
}

void hc_asm_body(HcLower *p, AholyAsm *block) {
    if (!block->code) encode(p->cc, block, NULL, true);
    for (HcAsmCode *c = block->code; c; c = c->next) {
        if (CF_DEBUG) cf_debug_location(c->tok->file, c->tok->line);
        hc_emit(p, OP_ASM_FIXED, 0, c->ins.size, WIRE_NONE, WIRE_NONE, WIRE_NONE, c->ins.bits);
        if (c->extra.size)
            hc_emit(p, OP_ASM_FIXED, 0, c->extra.size, WIRE_NONE, WIRE_NONE, WIRE_NONE, c->extra.bits);
    }
}

void hc_asm_emit(HcLower *p, AholyAsm *block) {
    ArgReg regs[8] = {0};
    int count = bind_locals(p->cc, block, regs);
    if (encode(p->cc, block, regs, false)) {
        if (block->code) hc_asm_body(p, block);
    } else {
        HcObj *locals[8];
        for (int i = 0; i < count; i++) locals[i] = regs[i].local;
        hc_asm_call(p, block, locals, count);
    }
}
