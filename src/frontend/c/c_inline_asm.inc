/* Inline assembly is parsed here and encoded by the target emitter. */
#include "assembly.h"

static inline bool asm_is_ident_start(char c) {
    return isalpha((unsigned char)c) || c == '_' || c == '$';
}
static inline bool asm_is_ident_char(char c) {
    return isalnum((unsigned char)c) || c == '_' || c == '$';
}

/* asm goto: labels named in the trailing operand section, resolved to IR
 * label ids while the template is encoded. Populated by synth_x64_asm's
 * operand parser; consumed by x86_asm_operand's %l handling. */
static bool s_asm_goto_active;
static struct { CfStr name; uint32_t lbl_id; } s_asm_goto_labels[32];
static unsigned s_asm_goto_count;

typedef struct {
    CfStr name;
    LVal target;
    uint16_t wire;
} AsmRegister;

static CfStr asm_statement(CfStr *text) {
    while (text->len) {
        size_t length = 0;
        while (length < text->len && text->ptr[length] != '\n' && text->ptr[length] != ';') length++;
        CfStr statement = cf_str(text->ptr, length);
        size_t skip = length + (length < text->len);
        text->ptr += skip;
        text->len -= skip;
        statement = asm_trim(statement);
        if (statement.len) return statement;
    }
    return CF_STR_LIT("");
}

static AsmRegister *asm_register(CfStr *text, AsmRegister *regs, unsigned count) {
    asm_skip_space(text);
    if (!asm_take(text, CF_STR_LIT("%")))
        cf_die((int)cur_line(), "expected an inline assembly register operand");
    asm_take(text, CF_STR_LIT("x")); /* %x0 and %x[name] explicitly select 64-bit registers. */
    if (asm_take(text, CF_STR_LIT("["))) {
        const char *end = memchr(text->ptr, ']', text->len);
        if (!end) cf_die((int)cur_line(), "unterminated assembly register name");
        CfStr name = cf_str_between(text->ptr, end);
        text->ptr += name.len + 1;
        text->len -= name.len + 1;
        for (unsigned i = 0; i < count; i++)
            if (cf_str_eq(name, regs[i].name)) return &regs[i];
        cf_die((int)cur_line(), "unknown assembly register '%.*s'", CF_STR_FMT(name));
    } else if (asm_digit(*text)) {
        unsigned index = 0;
        do {
            index = index * 10u + (unsigned)(*text->ptr - '0');
            text->ptr++;
            text->len--;
            if (index >= count) cf_die((int)cur_line(), "assembly register index is out of range");
        } while (asm_digit(*text));
        return &regs[index];
    }
    cf_die((int)cur_line(), "expected a named or numbered assembly register");
    return NULL;
}

static void asm_comma(CfStr *text) {
    asm_skip_space(text);
    if (!asm_take(text, CF_STR_LIT(","))) cf_die((int)cur_line(), "expected ',' in assembly template");
}

static bool asm_clobbers(void) {
    bool memory = false;
    if (peek_kind() != TOK_COLON) return false;
    cf_token_pos++;
    if (peek_kind() == TOK_RPAREN) return false;
    for (;;) {
        CfStr clobber = asm_string();
        if (cf_str_eq(clobber, CF_STR_LIT("memory"))) memory = true;
        else if (!cf_str_eq(clobber, CF_STR_LIT("cc")))
            cf_die((int)cur_line(), "unsupported inline assembly clobber '%.*s'", CF_STR_FMT(clobber));
        if (peek_kind() != TOK_COMMA) break;
        cf_token_pos++;
    }
    return memory;
}

static void asm_emit_barrier(uint16_t input) {
    emit_node(OP_COMPILER_BARRIER, 0, 0, input, WIRE_NONE, WIRE_NONE, 0);
}

static bool asm_fixed_instruction(CfStr mnemonic, CfStr operands) {
    AsmInsn insn = cf_asm_fixed(g_cf.target_arch, mnemonic, operands);
    if (!insn.size) return false;
    emit_node(OP_ASM_FIXED, 0, insn.size, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)insn.bits);
    return true;
}

static void synth_arm64_asm_registers(CfStr text, bool is_volatile) {
    size_t text_offset = (size_t)(text.ptr - g_cf.str_pool);
    AsmRegister regs[16];
    unsigned count = 0;
    for (unsigned group = 0; group < 2; group++) {
        bool output = group == 0;
        expect_tok(TOK_COLON, output ? "':' before assembly outputs" : "':' before assembly inputs");
        while (peek_kind() != TOK_COLON && peek_kind() != TOK_RPAREN) {
            if (count == sizeof(regs) / sizeof(*regs))
                cf_die((int)cur_line(), "too many inline assembly registers");
            CfStr name = {0};
            if (peek_kind() == TOK_LBRACK) {
                cf_token_pos++;
                if (peek_kind() != TOK_IDENT) cf_die((int)cur_line(), "expected assembly register name");
                name = tok_name(cur_tok());
                cf_token_pos++;
                for (unsigned i = 0; i < count; i++)
                    if (cf_str_eq(regs[i].name, name))
                        cf_die((int)cur_line(), "duplicate assembly register '%.*s'", CF_STR_FMT(name));
                expect_tok(TOK_RBRACK, "']' after assembly register name");
            }
            CfStr constraint = asm_string();
            bool valid = output ? cf_str_eq(constraint, CF_STR_LIT("=r")) ||
                                  cf_str_eq(constraint, CF_STR_LIT("=&r"))
                                : cf_str_eq(constraint, CF_STR_LIT("r"));
            if (!valid) cf_die((int)cur_line(), "unsupported ARM64 assembly operand constraint");
            expect_tok(TOK_LPAREN, "'(' before assembly operand");
            AsmRegister *reg = &regs[count++];
            *reg = (AsmRegister){.name = name, .wire = WIRE_NONE};
            CType type;
            if (output) {
                reg->target = synth_operand_lvalue();
                if (reg->target.kind == LV_NONE || reg->target.kind == LV_BITFIELD)
                    cf_die((int)cur_line(), "assembly output requires a writable lvalue");
                type = reg->target.type;
            } else {
                ExprVal input = synth_expr();
                reg->wire = input.wire;
                type = input.type;
            }
            if (type.ptr_depth || type.is_array || (type.base != TY_I64 && type.base != TY_U64))
                cf_die((int)cur_line(), "ARM64 assembly requires a 64-bit integer operand");
            expect_tok(TOK_RPAREN, "')' after assembly operand");
            if (peek_kind() != TOK_COMMA) break;
            cf_token_pos++;
            if (peek_kind() != TOK_STR && peek_kind() != TOK_META_STR && peek_kind() != TOK_LBRACK)
                cf_die((int)cur_line(), "expected an assembly operand after ','");
        }
    }
    bool memory_clobber = asm_clobbers();
    expect_tok(TOK_RPAREN, "')' after inline assembly");

    text.ptr = g_cf.str_pool + text_offset;
    for (CfStr instruction = asm_statement(&text); instruction.len; instruction = asm_statement(&text)) {
        CfStr mnemonic = asm_mnemonic(&instruction);
        const Arm64AsmOp *op = cf_arm64_asm_op(mnemonic);
        if (!op) {
            if (!asm_fixed_instruction(mnemonic, instruction))
                cf_die((int)cur_line(), "unsupported ARM64 assembly instruction '%.*s'", CF_STR_FMT(mnemonic));
            continue;
        }
        AsmRegister *dest = asm_register(&instruction, regs, count);
        asm_comma(&instruction);
        AsmRegister *lhs = asm_register(&instruction, regs, count);
        AsmRegister *rhs = NULL;
        if (!op->unary) {
            asm_comma(&instruction);
            rhs = asm_register(&instruction, regs, count);
        }
        asm_skip_space(&instruction);
        if (instruction.len) cf_die((int)cur_line(), "unexpected text after assembly operand");
        if (!dest->target.kind || lhs->wire == WIRE_NONE || (rhs && rhs->wire == WIRE_NONE))
            cf_die((int)cur_line(), "invalid assembly register use");
        dest->wire = emit_node(OP_ARM64_ASM_REG, FLAG_PURE, 0, lhs->wire,
                               rhs ? rhs->wire : WIRE_NONE, WIRE_NONE, (int32_t)op->bits);
        if (is_volatile) asm_emit_barrier(dest->wire);
    }
    for (unsigned i = 0; i < count; i++) {
        const AsmRegister *reg = &regs[i];
        if (!reg->target.kind) continue;
        if (reg->wire == WIRE_NONE) cf_die((int)cur_line(), "assembly output was not assigned");
        if (reg->target.kind == LV_FLOP) write_flop((uint16_t)reg->target.slot, reg->wire);
        else emit_mem_store(reg->target, reg->wire);
    }
    if (memory_clobber) asm_emit_barrier(WIRE_NONE);
}

static void synth_fixed_asm(CfStr text) {
    CfStr instruction = asm_statement(&text);
    bool empty = !instruction.len;
    for (; instruction.len; instruction = asm_statement(&text)) {
        CfStr operands = instruction;
        CfStr mnemonic = asm_mnemonic(&operands);
        if (!asm_fixed_instruction(mnemonic, operands))
            cf_die((int)cur_line(), "unsupported inline assembly '%.*s'", CF_STR_FMT(instruction));
    }
    bool memory_clobber = false;
    if (peek_kind() == TOK_COLON) {
        cf_token_pos++;
        expect_tok(TOK_COLON, "':' after empty assembly outputs");
        if (empty && (peek_kind() == TOK_STR || peek_kind() == TOK_META_STR)) {
            for (;;) {
                if (!cf_str_eq(asm_string(), CF_STR_LIT("r")))
                    cf_die((int)cur_line(), "only register inputs are supported in an assembly barrier");
                expect_tok(TOK_LPAREN, "'(' before assembly input");
                ExprVal value = synth_expr();
                expect_tok(TOK_RPAREN, "')' after assembly input");
                asm_emit_barrier(value.wire);
                if (peek_kind() != TOK_COMMA) break;
                cf_token_pos++;
            }
        }
        memory_clobber = asm_clobbers();
    }
    expect_tok(TOK_RPAREN, "')' after inline assembly");
    if (empty || memory_clobber) asm_emit_barrier(WIRE_NONE);
}

/* --- IA-32 inline assembly --------------------------------------------------
 * Implements the GCC extended-asm subset the bare-metal corpus uses:
 *   "=a" "a" "b" "c" "d" "S" "D" "=r" "r" "Nd" "m" "g"  and clobbers
 *   "memory", "cc", plus explicit registers such as "ax".
 * Every input is staged into its assigned physical register, the encoded
 * instruction bytes run, and outputs are stored back.  The block is a full
 * barrier: Flop values are flushed to memory first and invalidated after, so
 * the fixed scratch/argument registers can be used freely.
 */
#define X86_ASM_MAX_OPERANDS 8

typedef struct {
    X86AsmArg arg;          /* resolved register/immediate form */
    uint8_t  reg;           /* assigned physical register */
    bool     output;
    bool     also_input;    /* read-modify-write ('+') constraint */
    bool     fixed_reg;     /* constraint pinned the register */
    bool     is_mem;        /* constraint resolved to a memory operand */
    bool     is_imm;        /* constraint resolved to an immediate operand */
    bool     imm_regvalued; /* "i" operand staged in a register (address value) */
    bool     sym_mem;       /* input "m" operand with symbolic address: encode
                               RIP-relative by name instead of staging the
                               address into a register (required inside
                               .altinstr_replacement copies, where the staged
                               register's value does not survive relocation) */
    int      flag_cc;       /* "=@cc<cond>" flag output: condition index, or -1 */
    int      tie;           /* matching constraint "N": share operand N's register, -1 = none */
    CfStr    name;          /* [name] from the constraint, if any */
    CfStr    constraint;    /* raw constraint string */
    LVal     target;        /* output lvalue */
    uint16_t wire;          /* input value */
    uint16_t addr_wire;     /* input address (memory constraints), or WIRE_NONE */
    CType    type;
} X86AsmOperand;

/* Size suffix of an AT&T mnemonic: 0 = 32-bit, 1 = byte, 2 = word, 3 = 64-bit. */
static uint8_t x86_asm_size(CfStr mnemonic) {
    if (!mnemonic.len) return 0;
    /* Trailing b/w/l that is part of the mnemonic, not a size suffix
     * (sbb, sub, imul, shl, sal, rol, rcl, cbw, clwb). */
    if (cf_str_eq(mnemonic, CF_STR_LIT("sbb")) || cf_str_eq(mnemonic, CF_STR_LIT("sub")) ||
        cf_str_eq(mnemonic, CF_STR_LIT("imul")) || cf_str_eq(mnemonic, CF_STR_LIT("shl")) ||
        cf_str_eq(mnemonic, CF_STR_LIT("sal")) || cf_str_eq(mnemonic, CF_STR_LIT("rol")) ||
        cf_str_eq(mnemonic, CF_STR_LIT("rcl")) || cf_str_eq(mnemonic, CF_STR_LIT("cbw")) ||
        cf_str_eq(mnemonic, CF_STR_LIT("clwb"))) return 0;
    char last = mnemonic.ptr[mnemonic.len - 1];
    if (last == 'b') return 1;
    if (last == 'w') return 2;
    if (last == 'q') return 3;
    return 0;
}

/* Parse one AT&T operand.  `%N`/`%%name`/`$imm`/`(%N)`/`imm`.  Operand indices
 * refer to `ops`; a literal register name resolves directly. */
/* Find an asm operand by template reference: %N (index >= 0) or %[name]. */
static int x86_asm_find_operand(const X86AsmOperand *ops, unsigned count,
                                int index, CfStr name) {
    for (unsigned i = 0; i < count; i++) {
        if (index >= 0) { if ((int)i == index) return (int)i; }
        else if (ops[i].name.len && cf_str_eq(ops[i].name, name)) return (int)i;
    }
    return -1;
}

/* Resolve a literal register word to (reg, size) or a special register.
 * Returns false when the word is not a register name. */
static bool x86_asm_literal_reg(CfStr word, X86AsmArg *out) {
    if (word.len >= 2 && word.ptr[0] == 'c' && word.ptr[1] == 'r') {
        unsigned n = 0;
        bool any = false;
        for (size_t i = 2; i < word.len; i++) {
            if (!asm_digit(cf_str(word.ptr + i, 1))) return false;
            n = n * 10u + (unsigned)(word.ptr[i] - '0');
            any = true;
        }
        if (any && n <= 15) { out->cr = true; out->crno = (uint8_t)n; out->reg = 0; return true; }
        return false;
    }
    if (word.len >= 2 && word.ptr[0] == 'd' && word.ptr[1] == 'r') {
        unsigned n = 0;
        bool any = false;
        for (size_t i = 2; i < word.len; i++) {
            if (!asm_digit(cf_str(word.ptr + i, 1))) return false;
            n = n * 10u + (unsigned)(word.ptr[i] - '0');
            any = true;
        }
        if (any && n <= 7) { out->dr = true; out->drno = (uint8_t)n; out->reg = 0; return true; }
        return false;
    }
    if (word.len >= 2 && word.ptr[0] == 'd' && word.ptr[1] == 'b') {
        unsigned n = 0;
        bool any = false;
        for (size_t i = 2; i < word.len; i++) {
            if (!asm_digit(cf_str(word.ptr + i, 1))) return false;
            n = n * 10u + (unsigned)(word.ptr[i] - '0');
            any = true;
        }
        if (any && n <= 7) { out->dr = true; out->drno = (uint8_t)n; out->reg = 0; return true; }
        return false;
    }
    static const struct { const char *n; uint8_t r, sz; } segs[] = {
        {"es", 16, 0}, {"cs", 17, 0}, {"ss", 18, 0},
        {"ds", 19, 0}, {"fs", 20, 0}, {"gs", 21, 0},
    };
    for (unsigned i = 0; i < sizeof(segs) / sizeof(segs[0]); i++)
        if (word.len == 2 && !memcmp(word.ptr, segs[i].n, 2)) {
            out->reg = segs[i].r;
            out->size = segs[i].sz;
            return true;
        }
    /* r8..r15 with optional d/w/b suffix */
    if (word.len >= 2 && word.ptr[0] == 'r' && asm_digit(cf_str(word.ptr + 1, 1))) {
        unsigned n = 0;
        size_t i = 1;
        while (i < word.len && asm_digit(cf_str(word.ptr + i, 1))) {
            n = n * 10u + (unsigned)(word.ptr[i] - '0');
            i++;
        }
        if (n >= 8 && n <= 15 && i <= word.len) {
            uint8_t sz;
            if (i == word.len) sz = 3;
            else if (i == word.len - 1 && word.ptr[i] == 'd') sz = 0;
            else if (i == word.len - 1 && word.ptr[i] == 'w') sz = 2;
            else if (i == word.len - 1 && word.ptr[i] == 'b') sz = 1;
            else return false;
            out->reg = (uint8_t)n;
            out->size = sz;
            return true;
        }
        return false;
    }
    static const struct { const char *n; uint8_t r, sz; } regs[] = {
        {"rax",0,3},{"rcx",1,3},{"rdx",2,3},{"rbx",3,3},
        {"rsp",4,3},{"rbp",5,3},{"rsi",6,3},{"rdi",7,3},
        {"eax",0,0},{"ecx",1,0},{"edx",2,0},{"ebx",3,0},
        {"esp",4,0},{"ebp",5,0},{"esi",6,0},{"edi",7,0},
        {"ax",0,2},{"cx",1,2},{"dx",2,2},{"bx",3,2},
        {"si",6,2},{"di",7,2},{"sp",4,2},{"bp",5,2},
        {"al",0,1},{"cl",1,1},{"dl",2,1},{"bl",3,1},
        {"spl",4,1},{"bpl",5,1},{"sil",6,1},{"dil",7,1},
        {"st",32,0},   /* x87 stack register st(0); st(n) suffix handled by callers */
    };
    for (unsigned i = 0; i < sizeof(regs) / sizeof(regs[0]); i++)
        if (word.len == strlen(regs[i].n) && !memcmp(word.ptr, regs[i].n, word.len)) {
            out->reg = regs[i].r;
            out->size = regs[i].sz;
            return true;
        }
    return false;
}

/* Parse a %N / %[name] / %%literal reference (text starts at '%').
 * Sets *index >= 0 for an ops reference, or fills *lit (islit) for a
 * literal register. */
static bool x86_asm_parse_ref(CfStr *text, const X86AsmOperand *ops, unsigned count,
                              int *index, X86AsmArg *lit, bool *islit) {
    *index = -1;
    *islit = false;
    if (!text->len || text->ptr[0] != '%') return false;
    text->ptr++;
    text->len--;
    if (text->len && text->ptr[0] == '%') {
        text->ptr++;
        text->len--;
        CfStr word = *text;
        size_t n = 0;
        while (n < word.len && isalnum((unsigned char)word.ptr[n])) n++;
        word.len = n;
        text->ptr += n;
        text->len -= n;
        memset(lit, 0, sizeof(*lit));
        lit->kind = X86A_REG;
        if (!x86_asm_literal_reg(word, lit))
            cf_die((int)cur_line(), "unknown assembly register '%.*s'", CF_STR_FMT(word));
        /* %st(n) x87 stack register suffix. */
        if (lit->reg == 32 && text->len >= 3 && text->ptr[0] == '(' &&
            isdigit((unsigned char)text->ptr[1]) && text->ptr[2] == ')') {
            lit->reg = (uint8_t)(32 + (text->ptr[1] - '0'));
            text->ptr += 3;
            text->len -= 3;
        }
        *islit = true;
        return true;
    }
    if (text->len && text->ptr[0] == '[') {
        text->ptr++;
        text->len--;
        const char *end = memchr(text->ptr, ']', text->len);
        if (!end) return false;
        CfStr nm = cf_str_between(text->ptr, end);
        int id = x86_asm_find_operand(ops, count, -1, nm);
        if (id < 0) cf_die((int)cur_line(), "unknown assembly operand '%.*s'", CF_STR_FMT(nm));
        text->len -= (size_t)(end + 1 - text->ptr);
        text->ptr = end + 1;
        *index = id;
        return true;
    }
    if (text->len && asm_digit(*text)) {
        unsigned id = 0;
        do {
            id = id * 10u + (unsigned)(*text->ptr - '0');
            text->ptr++;
            text->len--;
        } while (text->len && asm_digit(*text));
        if (id >= count) cf_die((int)cur_line(), "inline assembly operand %u is out of range", id);
        *index = (int)id;
        return true;
    }
    return false;
}

/* Small constant-expression parser for memory displacements
 * (`0*8(%[src])`, `8+16(%rax)`): numbers, unary +/-, parentheses, and
 * * / % + - << >> with C precedence.  Advances *text past the expression. */
static bool asm_disp_atom(CfStr *text, int64_t *out);
static bool asm_disp_expr(CfStr *text, int64_t *out, int min_prec) {
    int64_t lhs;
    if (!asm_disp_atom(text, &lhs)) return false;
    for (;;) {
        asm_skip_space(text);
        if (text->len < 2) break;
        int prec;
        int64_t (*apply)(int64_t, int64_t) = NULL;
        char op2 = 0;
        if (text->ptr[0] == '*' && text->ptr[1] != ']') { prec = 3; }
        else if (text->ptr[0] == '/' || text->ptr[0] == '%') prec = 3;
        else if (text->ptr[0] == '+' || text->ptr[0] == '-') prec = 2;
        else if (text->ptr[0] == '<' && text->ptr[1] == '<') { prec = 1; op2 = '<'; }
        else if (text->ptr[0] == '>' && text->ptr[1] == '>') { prec = 1; op2 = '>'; }
        else break;
        if (prec < min_prec) break;
        char opc = text->ptr[0];
        text->ptr += (op2 ? 2 : 1);
        text->len -= (op2 ? 2 : 1);
        int64_t rhs;
        if (!asm_disp_expr(text, &rhs, prec + 1)) return false;
        (void)apply;
        switch (opc) {
            case '*': lhs *= rhs; break;
            case '/': if (!rhs) return false; lhs /= rhs; break;
            case '%': if (!rhs) return false; lhs %= rhs; break;
            case '+': lhs += rhs; break;
            case '-': lhs -= rhs; break;
            case '<': lhs <<= rhs; break;
            case '>': lhs >>= rhs; break;
        }
    }
    *out = lhs;
    return true;
}
static bool asm_disp_atom(CfStr *text, int64_t *out) {
    asm_skip_space(text);
    if (!text->len) return false;
    if (text->ptr[0] == '(') {
        text->ptr++;
        text->len--;
        if (!asm_disp_expr(text, out, 1)) return false;
        asm_skip_space(text);
        if (!text->len || text->ptr[0] != ')') return false;
        text->ptr++;
        text->len--;
        return true;
    }
    if (text->ptr[0] == '-') {
        text->ptr++;
        text->len--;
        if (!asm_disp_atom(text, out)) return false;
        *out = -*out;
        return true;
    }
    if (text->ptr[0] == '+') { text->ptr++; text->len--; return asm_disp_atom(text, out); }
    if (text->ptr[0] == '~') {
        text->ptr++;
        text->len--;
        if (!asm_disp_atom(text, out)) return false;
        *out = ~*out;
        return true;
    }
    if (!asm_digit(*text)) return false;
    uint64_t v = 0;
    if (text->len > 2 && text->ptr[0] == '0' && (text->ptr[1] == 'x' || text->ptr[1] == 'X')) {
        text->ptr += 2;
        text->len -= 2;
        if (!text->len || !isxdigit((unsigned char)*text->ptr)) return false;
        while (text->len && isxdigit((unsigned char)*text->ptr)) {
            char c = *text->ptr++;
            text->len--;
            v = v * 16u + (c <= '9' ? (uint64_t)(c - '0') : (uint64_t)((c | 32) - 'a' + 10));
        }
    } else if (text->ptr[0] == '0' && text->len > 1 && asm_digit(cf_str(text->ptr + 1, 1))) {
        while (text->len && *text->ptr >= '0' && *text->ptr <= '7') {
            v = v * 8u + (uint64_t)(*text->ptr++ - '0');
            text->len--;
        }
    } else {
        while (text->len && asm_digit(*text)) {
            v = v * 10u + (uint64_t)(*text->ptr++ - '0');
            text->len--;
        }
    }
    *out = (int64_t)v;
    return true;
}

/* Parse one AT&T operand. `%N`/`%[name]`/`%%name`/`$imm`/`disp(...)` forms,
 * with optional %seg: prefix and %c/%x/%k/%b/%w/%q/%l/%z modifiers. */
static bool x86_asm_operand(CfStr *text, const X86AsmOperand *ops, unsigned count,
                            uint8_t size, bool is64, X86AsmArg *out) {
    memset(out, 0, sizeof(*out));
    out->size = size;
    asm_skip_space(text);
    uint8_t seg = 0;
    /* Segment prefix %fs: (written %%fs: in C strings, so it arrives
     * with the doubled percent of the template escape). */
    {
        static const struct { char lo, hi; uint8_t byte; } segs[] = {
            {'e', 's', 0x26}, {'c', 's', 0x2E}, {'s', 's', 0x36},
            {'d', 's', 0x3E}, {'f', 's', 0x64}, {'g', 's', 0x65},
        };
        for (unsigned i = 0; i < sizeof(segs) / sizeof(segs[0]); i++) {
            if (text->len >= 5 && text->ptr[0] == '%' && text->ptr[1] == '%' &&
                text->ptr[4] == ':' && text->ptr[2] == segs[i].lo && text->ptr[3] == segs[i].hi) {
                seg = segs[i].byte;
                text->ptr += 5;
                text->len -= 5;
                break;
            }
            if (text->len >= 4 && text->ptr[0] == '%' && text->ptr[3] == ':' &&
                text->ptr[1] == segs[i].lo && text->ptr[2] == segs[i].hi) {
                seg = segs[i].byte;
                text->ptr += 4;
                text->len -= 4;
                break;
            }
        }
    }
    if (!text->len) return false;

    /* Indirect form: *%reg / *(%reg) for jmp/call through an operand. */
    bool indirect = false;
    if (text->ptr[0] == '*') {
        indirect = true;
        text->ptr++;
        text->len--;
        asm_skip_space(text);
        if (!text->len) return false;
    }

    /* Single-% literal register (`%al` in io_delay's outb): GCC passes it
     * through to the assembler untouched.  Accept it when the word after
     * '%' names a register and is not a %<modifier><digit|[]> operand ref. */
    if (text->len >= 2 && text->ptr[0] == '%' && text->ptr[1] != '%') {
        size_t n = 0;
        while (1 + n < text->len && (isalnum((unsigned char)text->ptr[1 + n]) || text->ptr[1 + n] == '.'))
            n++;
        CfStr word = cf_str(text->ptr + 1, n);
        if (n && x86_asm_literal_reg(word, out)) {
            out->kind = X86A_REG;
            out->seg = seg;
            out->indirect = indirect;
            text->ptr += 1 + n;
            text->len -= 1 + n;
            if (out->reg == 32 && text->len >= 3 && text->ptr[0] == '(' &&
                isdigit((unsigned char)text->ptr[1]) && text->ptr[2] == ')') {
                out->reg = (uint8_t)(32 + (text->ptr[1] - '0'));
                text->ptr += 3;
                text->len -= 3;
            }
            return true;
        }
    }

    /* Numeric local label reference: 771b / 774f (whole operand). */
    if (asm_digit(*text)) {
        CfStr probe = *text;
        unsigned num = 0;
        while (probe.len && asm_digit(probe)) {
            num = num * 10u + (unsigned)(*probe.ptr++ - '0');
            probe.len--;
        }
        if (probe.len == 1 && (probe.ptr[0] == 'b' || probe.ptr[0] == 'f')) {
            out->kind = X86A_LABEL;
            out->reg = (uint8_t)num;
            out->imm64 = num;   /* label numbers exceed the uint8 reg field */
            out->imm = probe.ptr[0] == 'f' ? 1 : -1;
            out->indirect = indirect;
            *text = probe;
            text->ptr++;
            text->len--;
            return true;
        }
    }
    /* Bare symbol operand: `sym`, `sym+off`, `sym(%rip)`. */
    if (isalpha((unsigned char)text->ptr[0]) || text->ptr[0] == '_') {
        CfStr word = *text;
        size_t n = 0;
        while (n < word.len && asm_is_ident_char(word.ptr[n])) n++;
        CfStr sym = cf_str(word.ptr, n);
        const char *after = word.ptr + n;
        size_t alen = word.len - n;
        bool rip_suffix = alen >= 7 && !memcmp(after, "(%%rip)", 7);
        if (!rip_suffix && alen >= 6 && !memcmp(after, "(%rip)", 6)) rip_suffix = true;
        if (rip_suffix || alen == 0 || after[0] == '+' || after[0] == '-') {
            int64_t addend = 0;
            const char *q = after;
            size_t qlen = alen;
            if (!rip_suffix && qlen && (*q == '+' || *q == '-')) {
                bool neg = *q == '-';
                q++;
                qlen--;
                uint64_t v = 0;
                bool any = false;
                if (qlen >= 2 && q[0] == '0' && (q[1] == 'x' || q[1] == 'X')) {
                    q += 2;
                    qlen -= 2;
                    while (qlen && isxdigit((unsigned char)*q)) {
                        char c = *q++;
                        qlen--;
                        v = v * 16u + (c <= '9' ? (uint64_t)(c - '0') : (uint64_t)((c | 32) - 'a' + 10));
                        any = true;
                    }
                } else {
                    while (qlen && asm_digit(cf_str(q, 1))) {
                        v = v * 10u + (uint64_t)(*q++ - '0');
                        qlen--;
                        any = true;
                    }
                }
                if (any) addend = neg ? -(int64_t)v : (int64_t)v;
            } else if (rip_suffix) {
                q += after[2] == '%' ? 7 : 6;
                qlen -= after[2] == '%' ? 7 : 6;
            }
            if (qlen == 0) {
                out->kind = rip_suffix ? X86A_MEM : X86A_LABEL;
                out->sym = sym;
                out->imm = (int32_t)addend;
                out->rip_rel = rip_suffix;
                out->indirect = indirect;
                text->ptr = q;
                text->len = qlen;
                return true;
            }
        }
    }

    /* Memory form: [disp] '(' ref [',' ref scale] ')' */
    int32_t mem_disp = 0;
    bool mem_has_disp = false;
    bool mem_force_disp32 = false;
    {
        CfStr probe = *text;
        int64_t dv = 0;
        if (probe.len && (asm_digit(probe) || probe.ptr[0] == '-') && probe.ptr[0] != '%') {
            CfStr tmp = probe;
            if (asm_disp_expr(&tmp, &dv, 1)) {
                asm_skip_space(&tmp);
                if (tmp.len && tmp.ptr[0] == '(') {
                    mem_disp = (int32_t)dv;
                    mem_has_disp = true;
                    mem_force_disp32 = dv < -2147483648LL || dv > 4294967295LL;
                    *text = tmp;
                } else if (!tmp.len) {
                    /* Bare absolute address: `0x28`, `%fs:0x28`. */
                    out->kind = X86A_MEM;
                    out->seg = seg;
                    out->abs_disp = true;
                    out->imm64 = dv;
                    out->imm = (int32_t)dv;
                    out->has_disp = true;
                    out->indirect = indirect;
                    *text = tmp;
                    return true;
                }
            }
        }
    }
    if (text->len && text->ptr[0] == '(') {
        text->ptr++;
        text->len--;
        int index0 = -1, index1 = -1;
        X86AsmArg lit0, lit1;
        bool islit0 = false, islit1 = false;
        bool rip_base = false;
        bool no_base = false;
        asm_skip_space(text);
        if (text->len >= 5 && !memcmp(text->ptr, "%rip)", 5)) {
            rip_base = true;
            text->ptr += 4;
            text->len -= 4;
        } else if (text->len >= 6 && !memcmp(text->ptr, "%%rip)", 6)) {
            rip_base = true;
            text->ptr += 5;
            text->len -= 5;
        } else if (text->len && text->ptr[0] == ',') {
            no_base = true;   /* baseless SIB: (,index,scale) */
        } else if (!x86_asm_parse_ref(text, ops, count, &index0, &lit0, &islit0)) return false;
        asm_skip_space(text);
        uint8_t scale = 1;
        if (text->len && text->ptr[0] == ',') {
            text->ptr++;
            text->len--;
            asm_skip_space(text);
            {
                CfStr save_idx = *text;
                if (!x86_asm_parse_ref(text, ops, count, &index1, &lit1, &islit1)) {
                    /* (,disp) or (,scale) form: no base/index.  A bare 1/2/4/8
                     * is the scale (GAS), anything else is the displacement. */
                    *text = save_idx;
                    int64_t dv2 = 0;
                    if (!no_base || !asm_disp_expr(text, &dv2, 1)) return false;
                    if (dv2 == 1 || dv2 == 2 || dv2 == 4 || dv2 == 8) {
                        scale = (uint8_t)dv2;
                    } else {
                        mem_disp = (int32_t)dv2;
                        mem_has_disp = true;
                    }
                }
            }
            asm_skip_space(text);
            if (text->len && text->ptr[0] == ',') {
                text->ptr++;
                text->len--;
                asm_skip_space(text);
                CfStr save_sc = *text;
                int64_t sv = 0;
                if (asm_disp_expr(text, &sv, 1) && (sv == 1 || sv == 2 || sv == 4 || sv == 8)) {
                    scale = (uint8_t)sv;
                } else {
                    *text = save_sc;
                    if (!text->len || !asm_digit(*text)) return false;
                    scale = 0;
                    while (text->len && asm_digit(*text)) {
                        scale = (uint8_t)(scale * 10u + (unsigned)(*text->ptr - '0'));
                        text->ptr++;
                        text->len--;
                    }
                    if (scale != 1 && scale != 2 && scale != 4 && scale != 8) return false;
                }
            }
        }
        asm_skip_space(text);
        if (!text->len || text->ptr[0] != ')') return false;
        text->ptr++;
        text->len--;
        out->kind = X86A_MEM;
        out->seg = seg;
        out->no_base = no_base;
        out->reg = no_base ? 5 : islit0 ? lit0.reg : ops[index0].arg.reg;
        if (islit0 && (lit0.cr || lit0.dr)) return false;
        if (index1 >= 0 || islit1) {
            out->has_index = true;
            out->scale = scale;
            out->idx = islit1 ? lit1.reg : ops[index1].arg.reg;
            if (islit1 && (lit1.cr || lit1.dr)) return false;
        }
        out->imm = mem_disp;
        out->has_disp = mem_has_disp;
        out->force_disp32 = mem_force_disp32;
        out->rip_rel = rip_base;
        out->indirect = indirect;
        out->addr_size = 3;
        if (islit0 && lit0.size == 0) out->addr_size = 1;
        if (!islit0 && index0 >= 0 && ops[index0].arg.size == 0) out->addr_size = 1;
        if (islit1 && lit1.size == 0) out->addr_size = 1;
        if (!islit1 && index1 >= 0 && ops[index1].arg.size == 0) out->addr_size = 1;
        return true;
    }

    if (text->ptr[0] == '$') {
        text->ptr++;
        text->len--;
        /* Numeric label as an immediate address: $1f / $2b (iret_to_self's
         * `pushq $1f`).  The b/f suffix is not part of the number. */
        {
            CfStr probe = *text;
            unsigned num = 0;
            bool anyd = false;
            while (probe.len && asm_digit(probe)) {
                num = num * 10u + (unsigned)(*probe.ptr++ - '0');
                probe.len--;
                anyd = true;
            }
            if (anyd && probe.len >= 1 && (probe.ptr[0] == 'b' || probe.ptr[0] == 'f') &&
                (probe.len == 1 || isspace((unsigned char)probe.ptr[1]))) {
                out->kind = X86A_LABEL;
                out->imm64 = num;
                out->imm = probe.ptr[0] == 'f' ? 1 : -1;
                out->abs_disp = true;
                out->seg = seg;
                out->indirect = indirect;
                text->ptr += 1;
                text->len--;
                return true;
            }
        }
        /* Unary sign/complement prefixes: $~0xfa1e0ff3 (ibt.h endbr patch). */
        char unary[4];
        unsigned nunary = 0;
        while (text->len && (text->ptr[0] == '-' || text->ptr[0] == '~' || text->ptr[0] == '+')) {
            if (nunary < sizeof(unary)) unary[nunary++] = text->ptr[0];
            text->ptr++;
            text->len--;
        }
        uint64_t v = 0;
        bool any = false;
        if (asm_take(text, CF_STR_LIT("0x")) || asm_take(text, CF_STR_LIT("0X"))) {
            while (text->len && isxdigit((unsigned char)*text->ptr)) {
                char c = *text->ptr++;
                text->len--;
                v = v * 16u + (c <= '9' ? (uint64_t)(c - '0') : (uint64_t)((c | 32) - 'a' + 10));
                any = true;
            }
        } else {
            while (text->len && asm_digit(*text)) {
                v = v * 10u + (uint64_t)(*text->ptr++ - '0');
                text->len--;
                any = true;
            }
        }
        if (!any) return false;
        out->kind = X86A_IMM;
        out->seg = seg;
        int64_t iv = (int64_t)v;
        for (unsigned i = 0; i < nunary; i++) {
            if (unary[i] == '-') iv = -iv;
            else if (unary[i] == '~') iv = ~iv;
        }
        out->imm64 = iv;
        out->imm = (int32_t)out->imm64;
        return true;
    }

    /* %cN / %xN immediate and %k/%b/%w/%q/%l/%z sized references. */
    if (text->len >= 3 && text->ptr[0] == '%' &&
        (text->ptr[2] == '[' || asm_digit(cf_str(text->ptr + 2, 1))) &&
        strchr("cxkabwq lhz", text->ptr[1]) && text->ptr[1] != ' ') {
        /* %a is GCC's "print the address" modifier: for register-staged
         * operands the plain reference is the same token, except for
         * register-valued "i" operands, where the address becomes a
         * memory dereference through the staging register (below). */
        char mod = text->ptr[1];
        text->ptr += 2;
        text->len -= 2;
        if (mod == 'l' && s_asm_goto_active) {
            /* %l[name] / %lN: an asm-goto label operand. N counts every
             * operand (outputs and inputs first, labels last). */
            if (text->len && text->ptr[0] == '[') {
                const char *endb = memchr(text->ptr + 1, ']', text->len - 1);
                if (!endb) return false;
                CfStr nm = cf_str_between(text->ptr + 1, endb);
                for (unsigned i = 0; i < s_asm_goto_count; i++) {
                    if (cf_str_eq(s_asm_goto_labels[i].name, nm)) {
                        memset(out, 0, sizeof(*out));
                        out->kind = X86A_IRLABEL;
                        out->imm = (int32_t)s_asm_goto_labels[i].lbl_id;
                        out->seg = seg;
                        text->len -= (size_t)(endb + 1 - text->ptr);
                        text->ptr = endb + 1;
                        return true;
                    }
                }
                return false;
            }
            if (text->len && asm_digit(*text)) {
                unsigned id = 0;
                while (text->len && asm_digit(*text)) {
                    id = id * 10u + (unsigned)(*text->ptr - '0');
                    text->ptr++;
                    text->len--;
                }
                long idx = (long)id - (long)count;
                if (idx < 0 || (unsigned)idx >= s_asm_goto_count) return false;
                memset(out, 0, sizeof(*out));
                out->kind = X86A_IRLABEL;
                out->imm = (int32_t)s_asm_goto_labels[idx].lbl_id;
                out->seg = seg;
                return true;
            }
            return false;
        }
        int index = -1;
        if (text->len && text->ptr[0] == '[') {
            text->ptr++;
            text->len--;
            const char *endb = memchr(text->ptr, ']', text->len);
            if (!endb) return false;
            CfStr nm = cf_str_between(text->ptr, endb);
            index = x86_asm_find_operand(ops, count, -1, nm);
            if (index < 0) return false;
            text->len -= (size_t)(endb + 1 - text->ptr);
            text->ptr = endb + 1;
        } else if (text->len && asm_digit(*text)) {
            unsigned id = 0;
            do {
                id = id * 10u + (unsigned)(*text->ptr - '0');
                text->ptr++;
                text->len--;
            } while (text->len && asm_digit(*text));
            if (id >= count) return false;
            index = (int)id;
        } else {
            return false;
        }
        *out = ops[index].arg;
        out->seg = seg;
        if (mod == 'c' || mod == 'x') {
            /* Optional (%rip) suffix: %cN(%%rip) is either a RIP-relative
             * displacement (constant operand) or, for a register-valued
             * "i" operand staged with its address, a plain (%reg) base
             * (lea (%reg),%dst yields the address value itself). */
            bool rip_suffix = false;
            if (text->len >= 7 && !memcmp(text->ptr, "(%%rip)", 7)) rip_suffix = true;
            else if (text->len >= 6 && !memcmp(text->ptr, "(%rip)", 6)) rip_suffix = true;
            if (rip_suffix) {
                size_t adv = text->ptr[2] == '%' ? 7 : 6;
                text->ptr += adv;
                text->len -= adv;
            }
            const Node *nd = ops[index].wire != WIRE_NONE ? &g_cf.nodes[ops[index].wire] : NULL;
            if (nd && nd->op == OP_CONST) {
                out->kind = X86A_IMM;
                out->imm64 = g_cf.consts[nd->imm];
                out->imm = (int32_t)out->imm64;
                if (rip_suffix) {
                    out->kind = X86A_MEM;
                    out->rip_rel = true;
                    out->has_disp = true;
                }
                return true;
            }
            if (nd && !rip_suffix && (nd->op == OP_CORE_ADDR || nd->op == OP_GLOB_ADDR)) {
                /* Symbolic "i" operand printed with %c: GCC substitutes the
                 * symbol name, so `call %c[func]` is a direct call.  Keeping
                 * the staged register makes it register-indirect through a
                 * caller-saved register that an earlier call in the same
                 * template clobbers (run_on_irqstack: call irq_enter_rcu
                 * before call %c[__func] -- the kernel jumped through
                 * irq_enter_rcu's leftover RAX instead of __common_interrupt). */
                const char *nm = NULL;
                if (nd->op == OP_CORE_ADDR) {
                    if (!nd->aux && nd->imm >= 0 && nd->imm < (int32_t)g_cf.core_count)
                        nm = g_cf.cores[nd->imm].name;
                    else if (nd->aux == 1 && nd->imm >= 0 && nd->imm < (int32_t)g_cf.extern_count)
                        nm = g_cf.externs[nd->imm].name;
                } else {
                    int32_t gi = cf_global_at_offset((uint32_t)nd->imm);
                    if (gi >= 0) nm = g_cf.globals[gi].name;
                }
                if (nm && nm[0]) {
                    out->kind = X86A_LABEL;
                    out->sym = cf_str_cstr(nm);
                    out->rip_rel = false;
                    out->abs_disp = false;
                    out->has_disp = false;
                    out->has_index = false;
                    return true;
                }
            }
            if (rip_suffix) {
                out->kind = X86A_MEM;
                out->has_disp = false;
                out->has_index = false;
            }
            return true;
        }
        if (mod == 'a' && ops[index].imm_regvalued && out->kind == X86A_REG) {
            /* %a on a register-valued "i" operand: GCC substitutes the
             * constant address textually, which the assembler reads as a
             * memory operand.  The staged register holds that address, so
             * encode a plain dereference through it (testb %[bitnum],
             * %a[cap_byte] in _static_cpu_has must test the capability
             * byte in memory, not the low byte of its address). */
            out->kind = X86A_MEM;
            out->has_index = false;
            out->has_disp = false;
            out->rip_rel = false;
            out->abs_disp = false;
        }
        if (mod != 'a')
            out->size = mod == 'b' || mod == 'h' ? 1 : mod == 'w' ? 2 : mod == 'q' ? 3
                      : mod == 'z' && is64 ? 3 : 0;
        return true;
    }

    /* Plain %N / %[name] / %%literal reference. */
    {
        int index;
        X86AsmArg lit;
        bool islit;
        if (!x86_asm_parse_ref(text, ops, count, &index, &lit, &islit)) return false;
        if (islit) {
            *out = lit;
            out->kind = X86A_REG;
            out->seg = seg;
            out->indirect = indirect;
            if (lit.cr || lit.dr || lit.reg >= 16) out->size = size;
            else out->size = lit.size;
            return true;
        }
        *out = ops[index].arg;
        out->seg = seg;
        out->indirect = indirect;
        if (size) out->size = size;
        return true;
    }
}

static int x86_flag_cc_index(const char *s, size_t len);
static bool x86_template_uses_paren(CfStr text, unsigned idx, CfStr name);
static uint16_t synth_lvalue_address(LVal lv);

/* IA-32 extended asm.  Same operand model as synth_x64_asm -- named
 * operands, matching constraints, memory constraints ("m"/"+m") carried as
 * memory operands whose base is the staged address register, flag outputs
 * ("=@cc<cond>") -- but the template is encoded statement by statement into
 * one byte buffer so numeric local labels (`1:`, `1f`, `1b`) can be resolved
 * after all statements are encoded. */
/* Soft error path for synth_x86_asm: a body that compact_object will discard
 * (an unreferenced static inline definition) tolerates inline asm that this
 * encoder cannot represent, instead of aborting the whole translation unit. */
static jmp_buf s_x86_asm_jmp;
static bool s_x86_asm_soft;

static void x86_asm_fail(const char *fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (s_x86_asm_soft) longjmp(s_x86_asm_jmp, 1);
    cf_die(0, "%s", buf);
}

static void synth_x86_asm(CfStr text, bool is_volatile) {
    bool saved_soft = s_x86_asm_soft;
    jmp_buf saved_jmp;
    memcpy(&saved_jmp, &s_x86_asm_jmp, sizeof(jmp_buf));
    s_x86_asm_soft = cf_synth_body_pruned;
    if (cf_synth_body_pruned && setjmp(s_x86_asm_jmp)) {
        s_x86_asm_soft = saved_soft;
        memcpy(&s_x86_asm_jmp, &saved_jmp, sizeof(jmp_buf));
        return;
    }
    char *clean = malloc(text.len + 1);
    if (!clean) x86_asm_fail("out of memory in IA-32 inline asm");
    {
        size_t w = 0;
        bool in_str = false;
        for (size_t i = 0; i < text.len; i++) {
            char ch = text.ptr[i];
            if (in_str) {
                clean[w++] = ch;
                if (ch == '\\' && i + 1 < text.len) clean[w++] = text.ptr[++i];
                else if (ch == '"') in_str = false;
                continue;
            }
            if (ch == '"') { in_str = true; clean[w++] = ch; continue; }
            if (ch == '/' && i + 1 < text.len && text.ptr[i + 1] == '*') {
                i += 2;
                while (i + 1 < text.len && !(text.ptr[i] == '*' && text.ptr[i + 1] == '/')) i++;
                i++;
                clean[w++] = ' ';
                continue;
            }
            clean[w++] = ch;
        }
        clean[w] = '\0';
        text = cf_str(clean, w);
    }

    X86AsmOperand ops[X86_ASM_MAX_OPERANDS];
    memset(ops, 0, sizeof(ops));
    unsigned count = 0;
    bool memory_clobber = false;
    uint32_t clobber_mask = 0;

    /* Parse outputs then inputs (`: outputs : inputs : clobbers`). */
    for (unsigned group = 0; group < 2; group++) {
        bool output = group == 0;
        if (peek_kind() == TOK_COLON) cf_token_pos++;
        else break;
        while (peek_kind() == TOK_STR || peek_kind() == TOK_META_STR || peek_kind() == TOK_LBRACK) {
            if (count == X86_ASM_MAX_OPERANDS)
                x86_asm_fail("too many inline assembly operands");
            CfStr name = {0};
            if (peek_kind() == TOK_LBRACK) {
                cf_token_pos++;
                if (peek_kind() != TOK_IDENT)
                    x86_asm_fail("expected assembly operand name");
                name = tok_name(cur_tok());
                cf_token_pos++;
                expect_tok(TOK_RBRACK, "']' after assembly operand name");
            }
            CfStr constraint = asm_string();
            expect_tok(TOK_LPAREN, "'(' before assembly operand");
            const char *c = constraint.ptr;
            size_t clen = constraint.len;
            bool plus = false;
            while (clen && (*c == '=' || *c == '&' || *c == '+')) {
                if (*c == '+') plus = true;
                c++;
                clen--;
            }
            bool has_r = false, has_l = false, has_m = false;
            for (size_t i = 0; i < clen; i++) {
                if (c[i] == 'r' || c[i] == 'q') has_r = true;
                else if (c[i] == 'l') has_l = true;
                else if (c[i] == 'm') has_m = true;
                else if (c[i] == 'g') { has_r = true; has_m = true; }
            }
            X86AsmOperand *op = &ops[count];
            op->name = name;
            op->constraint = constraint;
            op->reg = 0xFF;
            op->addr_wire = WIRE_NONE;
            op->wire = WIRE_NONE;
            op->tie = -1;
            op->flag_cc = -1;
            if (output) {
                LVal target = synth_operand_lvalue();
                if (target.kind == LV_NONE || target.kind == LV_BITFIELD)
                    x86_asm_fail("assembly output requires a writable lvalue");
                op->output = true;
                op->target = target;
                op->type = target.type;
                if (plus) {
                    op->also_input = true;
                    /* A "+m" memory operand keeps the value in memory; any
                     * register constraint ("+D", "+c", "+r") needs the current
                     * value staged into its register, even when the lvalue
                     * itself is stack-resident. */
                    if (!(has_m && !has_r && !has_l))
                        op->wire = lval_to_rval(target).wire;
                }
                if (clen >= 3 && c[0] == '@' && c[1] == 'c' && c[2] == 'c') {
                    /* GCC flag output: operand receives the condition code
                     * via a setcc emitted after the template. */
                    op->flag_cc = x86_flag_cc_index(c + 3, clen - 3);
                    if (op->flag_cc < 0)
                        x86_asm_fail("unsupported IA-32 assembly output constraint '%.*s'",
                               CF_STR_FMT(constraint));
                } else if (clen == 1 && strchr("abcdSD", c[0])) {
                    op->reg = (uint8_t)(c[0] == 'a' ? 0 : c[0] == 'b' ? 3 : c[0] == 'c' ? 1
                                       : c[0] == 'd' ? 2 : c[0] == 'S' ? 6 : 7);
                    op->fixed_reg = true;
                } else if (has_m && !has_r && !has_l) {
                    op->is_mem = true;
                } else if (clen > 0 && strspn(c, "abcdSDqrlgm") == clen) {
                    /* register constraint ("r", "q", "rm", "g", "bdS", ...) */
                } else {
                    x86_asm_fail("unsupported IA-32 assembly output constraint '%.*s'",
                           CF_STR_FMT(constraint));
                }
            } else {
                bool mem_only = has_m && !has_r && !has_l;
                if (has_m) {
                    uint32_t saved_pos = cf_token_pos;
                    uint32_t saved_nodes = g_cf.node_count;
                    LVal lv = synth_operand_lvalue();
                    if (lv.kind == LV_MEM) {
                        op->addr_wire = synth_lvalue_address(lv);
                        op->wire = mem_only ? op->addr_wire : lval_to_rval(lv).wire;
                        op->type = lv.type;
                    } else {
                        cf_token_pos = saved_pos;
                        g_cf.node_count = saved_nodes;
                        if (mem_only)
                            x86_asm_fail(
                                   "memory assembly constraint requires an addressable operand");
                        ExprVal input = synth_expr();
                        op->wire = input.wire;
                        op->type = input.type;
                    }
                } else {
                    ExprVal input = synth_expr();
                    op->wire = input.wire;
                    op->type = input.type;
                }
                op->output = false;
                if (clen == 1 && c[0] >= '0' && c[0] <= '9') {
                    unsigned t = (unsigned)(c[0] - '0');
                    if (t >= count)
                        x86_asm_fail("assembly matching constraint refers to operand %u", t);
                    op->tie = (int)t;
                } else if ((clen == 2 && c[0] == 'N' && c[1] == 'd') || (clen == 1 && c[0] == 'd')) {
                    op->reg = 2;
                    op->fixed_reg = true;
                } else if (clen == 1 && strchr("abcSD", c[0])) {
                    op->reg = (uint8_t)(c[0] == 'a' ? 0 : c[0] == 'b' ? 3 : c[0] == 'c' ? 1
                                       : c[0] == 'S' ? 6 : 7);
                    op->fixed_reg = true;
                } else if (clen == 1 && (c[0] == 'i' || c[0] == 'n' ||
                                        c[0] == 'I' || c[0] == 'J' || c[0] == 'K' || c[0] == 'L')) {
                    op->is_imm = true;
                } else if (has_m && !has_r && !has_l && !strchr(c, 'g')) {
                    op->is_mem = true;
                } else if (clen > 0 && strspn(c, "abcdSDqrlgmIJKLni") == clen) {
                    /* register (or memory after the paren prescan below) */
                } else {
                    x86_asm_fail("unsupported IA-32 assembly input constraint '%.*s'",
                           CF_STR_FMT(constraint));
                }
            }
            expect_tok(TOK_RPAREN, "')' after assembly operand");
            count++;
            if (peek_kind() != TOK_COMMA) break;
            cf_token_pos++;
            if (peek_kind() != TOK_STR && peek_kind() != TOK_META_STR && peek_kind() != TOK_LBRACK)
                x86_asm_fail("expected an assembly operand constraint after ','");
        }
    }
    if (peek_kind() == TOK_COLON) {
        cf_token_pos++;
        if (peek_kind() == TOK_STR || peek_kind() == TOK_META_STR) {
            for (;;) {
                CfStr clobber = asm_string();
                if (cf_str_eq(clobber, CF_STR_LIT("memory"))) memory_clobber = true;
                else if (cf_str_eq(clobber, CF_STR_LIT("eax")) || cf_str_eq(clobber, CF_STR_LIT("ax")) ||
                         cf_str_eq(clobber, CF_STR_LIT("al")) || cf_str_eq(clobber, CF_STR_LIT("ah"))) clobber_mask |= 1u << 0;
                else if (cf_str_eq(clobber, CF_STR_LIT("ecx")) || cf_str_eq(clobber, CF_STR_LIT("cx")) ||
                         cf_str_eq(clobber, CF_STR_LIT("cl")) || cf_str_eq(clobber, CF_STR_LIT("ch"))) clobber_mask |= 1u << 1;
                else if (cf_str_eq(clobber, CF_STR_LIT("edx")) || cf_str_eq(clobber, CF_STR_LIT("dx")) ||
                         cf_str_eq(clobber, CF_STR_LIT("dl")) || cf_str_eq(clobber, CF_STR_LIT("dh"))) clobber_mask |= 1u << 2;
                else if (cf_str_eq(clobber, CF_STR_LIT("ebx")) || cf_str_eq(clobber, CF_STR_LIT("bx")) ||
                         cf_str_eq(clobber, CF_STR_LIT("bl")) || cf_str_eq(clobber, CF_STR_LIT("bh"))) clobber_mask |= 1u << 3;
                else if (cf_str_eq(clobber, CF_STR_LIT("esp")) || cf_str_eq(clobber, CF_STR_LIT("sp"))) clobber_mask |= 1u << 4;
                else if (cf_str_eq(clobber, CF_STR_LIT("ebp")) || cf_str_eq(clobber, CF_STR_LIT("bp"))) clobber_mask |= 1u << 5;
                else if (cf_str_eq(clobber, CF_STR_LIT("esi")) || cf_str_eq(clobber, CF_STR_LIT("si"))) clobber_mask |= 1u << 6;
                else if (cf_str_eq(clobber, CF_STR_LIT("edi")) || cf_str_eq(clobber, CF_STR_LIT("di"))) clobber_mask |= 1u << 7;
                if (peek_kind() != TOK_COMMA) break;
                cf_token_pos++;
                if (peek_kind() != TOK_STR && peek_kind() != TOK_META_STR) break;
            }
        }
    }
    expect_tok(TOK_RPAREN, "')' after inline assembly");

    /* "rm" operands used parenthesized in the template are memory. */
    for (unsigned i = 0; i < count; i++) {
        X86AsmOperand *op = &ops[i];
        if (op->is_mem || op->is_imm || op->fixed_reg) continue;
        const char *c = op->constraint.ptr;
        size_t clen = op->constraint.len;
        while (clen && (*c == '=' || *c == '&' || *c == '+')) { c++; clen--; }
        bool has_m = false;
        for (size_t k = 0; k < clen; k++) if (c[k] == 'm' || c[k] == 'g') has_m = true;
        if (has_m && x86_template_uses_paren(text, i, op->name)) {
            if (op->output) {
                if (op->target.kind != LV_MEM)
                    x86_asm_fail("memory assembly constraint '%.*s' on a register local in '%s'", CF_STR_FMT(op->constraint), s_cur_core ? s_cur_core->name : "?");
            } else if (op->addr_wire == WIRE_NONE) {
                x86_asm_fail("memory assembly constraint requires an lvalue operand");
            }
            op->is_mem = true;
        }
    }

    /* Assign physical registers: fixed first, then ties, then the pool. */
    bool used[8] = { false };
    used[4] = used[5] = true;   /* esp, ebp */
    /* An operand bound to a register variable (`register int v asm("eax")`)
     * must use that register: the writeback restores the asm register into
     * the variable, so allocating a pool register instead loses the binding. */
    for (unsigned i = 0; i < count; i++)
        if (ops[i].target.kind == LV_REGASM) {
            ops[i].reg = (uint8_t)ops[i].target.slot;
            ops[i].fixed_reg = true;
        }
    for (unsigned i = 0; i < count; i++)
        if (ops[i].fixed_reg) used[ops[i].reg] = true;
    static const uint8_t order[6] = { 0, 1, 2, 3, 6, 7 };
    for (unsigned i = 0; i < count; i++) {
        X86AsmOperand *op = &ops[i];
        if (op->reg != 0xFF || op->tie >= 0) continue;
        bool prefer_low = op->output && (op->flag_cc >= 0 || cf_type_size(op->type) == 1);
        int ntry = prefer_low ? 4 : 6;
        bool assigned = false;
        for (int pass = 0; pass < 2 && !assigned; pass++) {
            int lim = pass == 0 ? ntry : 6;
            int start = pass == 0 ? 0 : ntry;
            for (int k = start; k < lim; k++) {
                uint8_t r = order[k];
                if (used[r]) continue;
                op->reg = r;
                used[r] = true;
                assigned = true;
                break;
            }
        }
        if (!assigned)
            x86_asm_fail("IA-32 inline assembly needs more registers than are available");
    }
    for (unsigned i = 0; i < count; i++) {
        X86AsmOperand *op = &ops[i];
        if (op->tie < 0) continue;
        op->reg = ops[op->tie].reg;
        if (op->reg == 0xFF)
            x86_asm_fail("assembly matching constraint operand has no register");
    }
    for (unsigned i = 0; i < count; i++) {
        X86AsmOperand *op = &ops[i];
        if (op->is_mem) {
            op->arg.kind = X86A_MEM;
            op->arg.reg = op->reg;
            op->arg.size = 0;
        } else {
            op->arg.kind = X86A_REG;
            op->arg.reg = op->reg;
            op->arg.size = 0;
            op->arg.cr = false;
        }
    }

    flush_and_invalidate_flops();

    /* Collect the source value (or address) for each operand.  PnR spills
     * every wire crossing the staging sequence, so the physical-register
     * loads can read them directly without first copying through frame
     * temporaries. */
    uint16_t staged[X86_ASM_MAX_OPERANDS];
    for (unsigned i = 0; i < count; i++) staged[i] = WIRE_NONE;
    for (unsigned i = 0; i < count; i++) {
        X86AsmOperand *op = &ops[i];
        uint16_t val = WIRE_NONE;
        if (op->is_mem) {
            if (op->output) {
                if (op->target.kind != LV_MEM)
                    x86_asm_fail("memory assembly constraint '%.*s' on a register local in '%s'",
                                 CF_STR_FMT(op->constraint), s_cur_core ? s_cur_core->name : "?");
                val = synth_lvalue_address(op->target);
            } else {
                val = op->addr_wire;
            }
        } else if (op->output) {
            if (op->also_input) val = op->wire;
            else continue;
        } else {
            val = op->wire;
        }
        if (val == WIRE_NONE)
            x86_asm_fail("missing value for inline assembly operand %u (constraint '%.*s')",
                          i, CF_STR_FMT(op->constraint));
        staged[i] = val;
    }
    /* Last operand first for read-modify-write outputs so a stage into a
     * fixed register cannot clobber a value another operand still needs. */
    for (unsigned k = count; k-- > 0;) {
        if (!ops[k].output || !ops[k].also_input || ops[k].is_mem) continue;
        emit_node(OP_X86_ASM_STAGE, 0, 0, staged[k], WIRE_NONE, WIRE_NONE, (int32_t)ops[k].reg);
    }
    for (unsigned i = 0; i < count; i++) {
        if (ops[i].output && !ops[i].is_mem) continue;   /* plain outputs need no staging */
        if (ops[i].output && ops[i].also_input && !ops[i].is_mem) continue; /* done above */
        if (staged[i] == WIRE_NONE) continue;
        emit_node(OP_X86_ASM_STAGE, 0, 0, staged[i], WIRE_NONE, WIRE_NONE, (int32_t)ops[i].reg);
    }

    /* Encode statements into one buffer so numeric labels can be resolved. */
    typedef struct { unsigned char *data; uint32_t len, cap; } X86AsmBytes;
    X86AsmBytes code = {0};
    typedef struct { int number; uint32_t pos; } X86LblDef;
    X86LblDef *ldefs = NULL;
    int n_ldefs = 0, cap_ldefs = 0;
    typedef struct { int number; int dir; uint32_t field; int width; } X86LblRef;
    X86LblRef *lrefs = NULL;
    int n_lrefs = 0, cap_lrefs = 0;
    #define X86B_PUT(src_, len_) do { \
        uint32_t _n = (uint32_t)(len_); \
        if (code.len + _n > code.cap) { \
            uint32_t _nc = code.cap ? code.cap * 2 : 128; \
            while (_nc < code.len + _n) _nc *= 2; \
            code.data = realloc(code.data, _nc); \
            if (!code.data) x86_asm_fail("out of memory in IA-32 inline asm"); \
            code.cap = _nc; \
        } \
        memcpy(code.data + code.len, (src_), _n); \
        code.len += _n; \
    } while (0)

    for (CfStr rest = text; rest.len; ) {
        CfStr statement = asm_statement(&rest);
        if (!statement.len) continue;
        asm_skip_space(&statement);
        if (!statement.len) continue;
        if (statement.ptr[0] == '#') continue;

        /* numeric local label definition: `1:` (maybe followed by more) */
        if (statement.len >= 2 && statement.ptr[0] >= '0' && statement.ptr[0] <= '9') {
            size_t d = 0;
            while (d < statement.len && statement.ptr[d] >= '0' && statement.ptr[d] <= '9') d++;
            if (d < statement.len && statement.ptr[d] == ':') {
                int num = 0;
                for (size_t k = 0; k < d; k++) num = num * 10 + (statement.ptr[k] - '0');
                if (n_ldefs == cap_ldefs) {
                    cap_ldefs = cap_ldefs ? cap_ldefs * 2 : 16;
                    ldefs = realloc(ldefs, (size_t)cap_ldefs * sizeof(*ldefs));
                    if (!ldefs) x86_asm_fail("out of memory in IA-32 inline asm");
                }
                ldefs[n_ldefs].number = num;
                ldefs[n_ldefs].pos = code.len;
                n_ldefs++;
                statement.ptr += d + 1;
                statement.len -= d + 1;
                statement = asm_trim(statement);
                if (!statement.len) continue;
            }
        }

        size_t len = 0;
        while (len < statement.len && !asm_space(statement.ptr[len])) len++;
        CfStr mnemonic = cf_str(statement.ptr, len);
        CfStr operand_text = cf_str(statement.ptr + len, statement.len - len);
        asm_skip_space(&operand_text);
        uint8_t size = x86_asm_size(mnemonic);

        /* layout-only directives: ignore */
        if (mnemonic.len && mnemonic.ptr[0] == '.' &&
            (cf_str_eq(mnemonic, CF_STR_LIT(".rept")) ||
             cf_str_eq(mnemonic, CF_STR_LIT(".endr")) ||
             cf_str_eq(mnemonic, CF_STR_LIT(".code32")) ||
             cf_str_eq(mnemonic, CF_STR_LIT(".align")) ||
             cf_str_eq(mnemonic, CF_STR_LIT(".p2align"))))
            continue;

        uint8_t seg_prefix = cf_str_eq(mnemonic, CF_STR_LIT("cs")) ? 0x2E
            : cf_str_eq(mnemonic, CF_STR_LIT("ss")) ? 0x36
            : cf_str_eq(mnemonic, CF_STR_LIT("ds")) ? 0x3E
            : cf_str_eq(mnemonic, CF_STR_LIT("es")) ? 0x26
            : cf_str_eq(mnemonic, CF_STR_LIT("fs")) ? 0x64
            : cf_str_eq(mnemonic, CF_STR_LIT("gs")) ? 0x65 : 0;
        bool rep_prefix = cf_str_eq(mnemonic, CF_STR_LIT("rep")) ||
                          cf_str_eq(mnemonic, CF_STR_LIT("repe")) ||
                          cf_str_eq(mnemonic, CF_STR_LIT("repz")) ||
                          cf_str_eq(mnemonic, CF_STR_LIT("repne")) ||
                          cf_str_eq(mnemonic, CF_STR_LIT("repnz"));
        if (rep_prefix || cf_str_eq(mnemonic, CF_STR_LIT("lock")) || seg_prefix) {
            uint8_t prefix = seg_prefix ? seg_prefix
                : (cf_str_eq(mnemonic, CF_STR_LIT("repne")) ||
                   cf_str_eq(mnemonic, CF_STR_LIT("repnz"))) ? 0xF2
                : rep_prefix ? 0xF3 : 0xF0;
            X86B_PUT(&prefix, 1);
            /* reparse the remainder */
            statement = asm_trim(operand_text);
            if (!statement.len) continue;
            len = 0;
            while (len < statement.len && !asm_space(statement.ptr[len])) len++;
            mnemonic = cf_str(statement.ptr, len);
            operand_text = cf_str(statement.ptr + len, statement.len - len);
            asm_skip_space(&operand_text);
            size = x86_asm_size(mnemonic);
        }

        X86AsmArg args[4];
        unsigned nargs = 0;
        while (operand_text.len) {
            if (nargs == 4)
                x86_asm_fail("too many operands in one IA-32 assembly instruction");
            CfStr one = operand_text;
            const char *comma = memchr(one.ptr, ',', one.len);
            size_t take = comma ? (size_t)(comma - one.ptr) : one.len;
            one.len = take;
            one = asm_trim(one);
            if (!x86_asm_operand(&one, (const X86AsmOperand *)ops, count, size, false, &args[nargs]))
                x86_asm_fail("unsupported IA-32 assembly operand '%.*s'",
                       CF_STR_FMT(one));
            nargs++;
            operand_text.ptr += take;
            operand_text.len -= take;
            if (operand_text.len) { operand_text.ptr++; operand_text.len--; }
        }

        X86AsmInsn insn;
        bool asm_ok = g_cf.code16gcc
            ? cf_x86_asm_encode16(mnemonic, args, nargs, &insn)
            : cf_x86_asm_encode(mnemonic, args, nargs, &insn);
        if (!asm_ok)
            x86_asm_fail("unsupported IA-32 assembly instruction '%.*s'",
                    CF_STR_FMT(statement));
        for (unsigned ai = 0; ai < nargs; ai++) {
            X86AsmArg *a = &args[ai];
            if (a->kind == X86A_IRLABEL)
                x86_asm_fail("unsupported C label reference in IA-32 inline assembly");
            if (a->kind == X86A_LABEL && a->sym.len)
                x86_asm_fail("named labels inside IA-32 inline assembly are not supported");
            if (a->kind == X86A_LABEL && !a->sym.len) {
                if (n_lrefs == cap_lrefs) {
                    cap_lrefs = cap_lrefs ? cap_lrefs * 2 : 16;
                    lrefs = realloc(lrefs, (size_t)cap_lrefs * sizeof(*lrefs));
                    if (!lrefs) x86_asm_fail("out of memory in IA-32 inline asm");
                }
                lrefs[n_lrefs].number = (int)a->imm64;
                lrefs[n_lrefs].dir = (int)a->imm;
                lrefs[n_lrefs].field = code.len + insn.reloc_off;
                lrefs[n_lrefs].width = insn.reloc_width ? insn.reloc_width : 4;
                n_lrefs++;
            } else if (a->kind == X86A_MEM && a->sym.len) {
                x86_asm_fail("symbolic memory operand in IA-32 inline assembly");
            }
        }
        if (insn.reloc_kind != X86_RELOC_NONE && n_lrefs == 0)
            x86_asm_fail("unsupported relocation in IA-32 inline assembly statement '%.*s'",
                    CF_STR_FMT(statement));
        X86B_PUT(insn.bytes, insn.len);
    }
    /* Resolve numeric local label references. */
    for (int i = 0; i < n_lrefs; i++) {
        X86LblRef *lr = &lrefs[i];
        uint32_t best = UINT32_MAX;
        int found = 0;
        for (int k = 0; k < n_ldefs; k++) {
            if (ldefs[k].number != lr->number) continue;
            if (lr->dir > 0) {
                if (ldefs[k].pos >= lr->field + (uint32_t)lr->width &&
                    (!found || ldefs[k].pos < best)) { best = ldefs[k].pos; found = 1; }
            } else {
                if (ldefs[k].pos <= lr->field && (!found || ldefs[k].pos > best)) {
                    best = ldefs[k].pos; found = 1;
                }
            }
        }
        if (!found)
            x86_asm_fail("undefined local label %d%c in IA-32 inline assembly",
                    lr->number, lr->dir > 0 ? 'f' : 'b');
        int64_t delta = (int64_t)best - (int64_t)(lr->field + (uint32_t)lr->width);
        if (lr->width == 4) {
            uint32_t v = (uint32_t)(int32_t)delta;
            memcpy(code.data + lr->field, &v, 4);
        } else if (lr->width == 2) {
            uint16_t v = (uint16_t)(int16_t)delta;
            memcpy(code.data + lr->field, &v, 2);
        } else if (lr->width == 1) {
            code.data[lr->field] = (uint8_t)(int8_t)delta;
        }
    }
    free(ldefs);
    free(lrefs);

    /* Flag outputs ("=@cc<cond>"): setcc right after the template. */
    for (unsigned i = 0; i < count; i++) {
        X86AsmOperand *op = &ops[i];
        if (!op->output || op->flag_cc < 0) continue;
        static const char *const cc_names[] = {
            "o", "no", "b", "ae", "e", "ne", "be", "a",
            "s", "ns", "p", "np", "l", "ge", "le", "g",
        };
        char mnem[8];
        snprintf(mnem, sizeof(mnem), "set%s", cc_names[op->flag_cc]);
        X86AsmArg sarg;
        memset(&sarg, 0, sizeof(sarg));
        sarg.kind = X86A_REG;
        sarg.reg = op->reg;
        sarg.size = 1;
        X86AsmInsn sinsn;
        bool sok = g_cf.code16gcc
            ? cf_x86_asm_encode16(cf_str_cstr(mnem), &sarg, 1, &sinsn)
            : cf_x86_asm_encode(cf_str_cstr(mnem), &sarg, 1, &sinsn);
        if (!sok) x86_asm_fail("unsupported flag-output condition code");
        X86B_PUT(sinsn.bytes, sinsn.len);
    }
    if (code.len) {
        uint32_t off = cf_store_literal(code.data, code.len);
        uint16_t ab = emit_node(OP_ASM_BYTES, 0, code.len, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)off);
        g_cf.nodes[ab].next = (uint16_t)clobber_mask;
    }
    free(code.data);
    #undef X86B_PUT

    /* Store register outputs back to their frame homes; memory outputs are
     * already in place. */
    for (unsigned i = 0; i < count; i++) {
        if (!ops[i].output || ops[i].is_mem) continue;
        if (ops[i].target.kind == LV_FLOP) {
            /* Direct register-to-flop-home store; PnR keeps asm output
             * slots spilled so this cannot clobber another asm register. */
            uint16_t st = emit_node(OP_X86_ASM_STORE, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                                    (int32_t)ops[i].target.slot);
            g_cf.nodes[st].aux = ops[i].reg;
            g_cf.nodes[st].next = 0xFFFFu;
            continue;
        }
        int32_t off = (int32_t)reserve_local_storage(make_type(TY_U32), 0);
        emit_node(OP_X86_ASM_STORE, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, off);
        g_cf.nodes[g_cf.node_count - 1].aux = ops[i].reg;
        uint16_t addr = emit_node(OP_STACK_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, off);
        LVal tmp = { LV_MEM, 0, addr, WIRE_NONE, 0, 0, ops[i].type };
        uint16_t value = emit_mem_load(tmp);
        emit_mem_store(ops[i].target, value);
    }
    if (is_volatile || memory_clobber) asm_emit_barrier(WIRE_NONE);
    flush_and_invalidate_flops();
    free(clean);
    s_x86_asm_soft = saved_soft;
    memcpy(&s_x86_asm_jmp, &saved_jmp, sizeof(jmp_buf));
}

/* Does the template use operand idx/name inside parentheses (callers who
 * write (%0) want a memory operand even under an "rm" constraint)? */
static bool x86_template_uses_paren(CfStr text, unsigned idx, CfStr name) {
    for (size_t i = 0; i < text.len; i++) {
        if (text.ptr[i] != '(') continue;
        unsigned depth = 1;
        size_t j = i + 1;
        for (; j < text.len && depth; j++) {
            if (text.ptr[j] == '(') depth++;
            else if (text.ptr[j] == ')') depth--;
            if (depth && text.ptr[j] == '%') {
                if (name.len && j + 1 < text.len && text.ptr[j + 1] == '[') {
                    CfStr nm = cf_str_between(text.ptr + j + 2,
                        memchr(text.ptr + j + 2, ']', text.len - (j + 2))
                            ? memchr(text.ptr + j + 2, ']', text.len - (j + 2)) : text.ptr + j + 2);
                    if (cf_str_eq(nm, name)) return true;
                } else if (j + 1 < text.len && asm_digit(cf_str(text.ptr + j + 1, 1))) {
                    unsigned v = 0;
                    size_t k = j + 1;
                    while (k < text.len && asm_digit(cf_str(text.ptr + k, 1))) {
                        v = v * 10u + (unsigned)(text.ptr[k] - '0');
                        k++;
                    }
                    if (v == idx) return true;
                }
            }
        }
        i = j;
    }
    return false;
}

/* Condition-code suffix for "=@cc<cond>" flag outputs. */
static int x86_flag_cc_index(const char *s, size_t len) {
    static const struct { const char *name; int code; } tab[] = {
        {"o",0},{"no",1},{"b",2},{"c",2},{"nae",2},{"ae",3},{"nb",3},{"nc",3},
        {"e",4},{"z",4},{"ne",5},{"nz",5},{"be",6},{"na",6},{"a",7},{"nbe",7},
        {"s",8},{"ns",9},{"p",10},{"pe",10},{"np",11},{"po",11},
        {"l",12},{"nge",12},{"ge",13},{"nl",13},{"le",14},{"ng",14},{"g",15},{"nle",15},
    };
    for (size_t i = 0; i < sizeof(tab) / sizeof(tab[0]); i++)
        if (strlen(tab[i].name) == len && !memcmp(s, tab[i].name, len)) return tab[i].code;
    return -1;
}

static uint16_t synth_lvalue_address(LVal lv) {
    uint16_t addr = lv.addr_wire;
    if (lv.idx_wire != WIRE_NONE) {
        uint16_t idx = lv.idx_wire;
        if (lv.scale) idx = emit_node(OP_SHL_IMM, FLAG_PURE, lv.scale, idx, WIRE_NONE, WIRE_NONE, 0);
        addr = emit_node(OP_ADD, FLAG_PURE, 0, addr, idx, WIRE_NONE, 0);
    }
    if (lv.offset) addr = emit_node(OP_ADD, FLAG_PURE, 0, addr, emit_const_int(lv.offset), WIRE_NONE, 0);
    return addr;
}

/* x86-64 extended asm: same staging discipline as the IA-32 path (full
 * barrier, flops flushed, inputs staged through frame temps into fixed
 * physical registers), with "m" constraints carried as memory operands
 * whose base is the staged address register. */
/* Numeric-label occurrences recorded while encoding one asm statement. */
typedef struct { int number; CfStr name; int stream; uint32_t off; uint32_t seq; } AsmOcc;

typedef struct {
    const char *p, *end;
    AsmOcc *occs;
    unsigned nocc;
    uint32_t seq;
    int cur_stream;
    uint32_t cur_off;
    const X86AsmOperand *ops;
    unsigned opcount;
    bool saw_label;
} PadEval;

static int64_t pad_eval_ternary(PadEval *e);
static void pad_skip(PadEval *e) {
    while (e->p < e->end && (*e->p == ' ' || *e->p == '\t')) e->p++;
}
static int64_t pad_resolve_label(PadEval *e, int num, int dir) {
    e->saw_label = true;
    bool found = false;
    uint32_t best = dir < 0 ? 0 : 0xFFFFFFFFu;
    uint32_t off = 0;
    for (unsigned i = 0; i < e->nocc; i++) {
        if (e->occs[i].number != num) continue;
        if (dir < 0 && e->occs[i].seq <= e->seq && (!found || e->occs[i].seq >= best)) {
            best = e->occs[i].seq; off = e->occs[i].off; found = true;
        } else if (dir > 0 && e->occs[i].seq > e->seq && e->occs[i].seq < best) {
            best = e->occs[i].seq; off = e->occs[i].off; found = true;
        }
    }
    if (!found) cf_die((int)cur_line(), "undefined numeric label in asm padding expression");
    return (int64_t)off;
}
static int64_t pad_primary(PadEval *e) {
    pad_skip(e);
    if (e->p >= e->end) cf_die((int)cur_line(), "unexpected end of asm padding expression");
    char ch = *e->p;
    if (ch == '(') {
        e->p++;
        int64_t v = pad_eval_ternary(e);
        pad_skip(e);
        if (e->p >= e->end || *e->p != ')')
            cf_die((int)cur_line(), "expected ')' in asm padding expression");
        e->p++;
        return v;
    }
    if (ch == '.') { e->p++; e->saw_label = true; return (int64_t)e->cur_off; }
    if (ch == '%') {
        e->p++;
        if (e->p >= e->end || (*e->p != 'c' && *e->p != 'x'))
            cf_die((int)cur_line(), "unsupported operand in asm padding expression");
        e->p++;
        int idx = -1;
        if (e->p < e->end && *e->p == '[') {
            e->p++;
            const char *nm = e->p;
            while (e->p < e->end && *e->p != ']') e->p++;
            if (e->p >= e->end) cf_die((int)cur_line(), "unterminated operand in asm padding expression");
            idx = x86_asm_find_operand(e->ops, e->opcount, -1, cf_str_between(nm, e->p));
            e->p++;
        } else if (e->p < e->end && isdigit((unsigned char)*e->p)) {
            idx = 0;
            while (e->p < e->end && isdigit((unsigned char)*e->p)) {
                idx = idx * 10 + (*e->p - '0');
                e->p++;
            }
        }
        if (idx < 0 || (unsigned)idx >= e->opcount)
            cf_die((int)cur_line(), "bad operand in asm padding expression");
        const Node *nd = e->ops[idx].wire != WIRE_NONE ? &g_cf.nodes[e->ops[idx].wire] : NULL;
        if (!nd || nd->op != OP_CONST)
            cf_die((int)cur_line(), "asm padding operand is not a constant");
        return g_cf.consts[nd->imm];
    }
    if (isdigit((unsigned char)ch)) {
        uint64_t v = 0;
        bool hex = e->end - e->p > 2 && e->p[0] == '0' && (e->p[1] == 'x' || e->p[1] == 'X');
        if (hex) {
            e->p += 2;
            while (e->p < e->end && isxdigit((unsigned char)*e->p)) {
                char c = *e->p++;
                v = v * 16u + (c <= '9' ? (uint64_t)(c - '0') : (uint64_t)((c | 32) - 'a' + 10));
            }
        } else {
            while (e->p < e->end && isdigit((unsigned char)*e->p)) {
                v = v * 10u + (uint64_t)(*e->p - '0');
                e->p++;
            }
        }
        while (e->p < e->end && (*e->p == 'u' || *e->p == 'U' || *e->p == 'l' || *e->p == 'L')) e->p++;
        if (e->p < e->end && (*e->p == 'b' || *e->p == 'f') &&
            (e->p + 1 >= e->end || !asm_is_ident_char(e->p[1]))) {
            int dir = *e->p == 'f' ? 1 : -1;
            e->p++;
            return pad_resolve_label(e, (int)v, dir);
        }
        return (int64_t)v;
    }
    cf_die((int)cur_line(), "unexpected character in asm padding expression");
    return 0;
}
static int64_t pad_unary(PadEval *e) {
    pad_skip(e);
    if (e->p < e->end && (*e->p == '-' || *e->p == '+' || *e->p == '!' || *e->p == '~')) {
        char op = *e->p++;
        int64_t v = pad_unary(e);
        return op == '-' ? -v : op == '!' ? !v : op == '~' ? ~v : v;
    }
    return pad_primary(e);
}
static int pad_prec(const char *op) {
    if (!strcmp(op, "||")) return 1;
    if (!strcmp(op, "&&")) return 2;
    if (!strcmp(op, "|")) return 3;
    if (!strcmp(op, "^")) return 4;
    if (!strcmp(op, "&")) return 5;
    if (!strcmp(op, "==") || !strcmp(op, "!=")) return 6;
    if (!strcmp(op, "<=") || !strcmp(op, ">=") || !strcmp(op, "<") || !strcmp(op, ">")) return 7;
    if (!strcmp(op, "<<") || !strcmp(op, ">>")) return 8;
    if (!strcmp(op, "+") || !strcmp(op, "-")) return 9;
    if (!strcmp(op, "*") || !strcmp(op, "/") || !strcmp(op, "%")) return 10;
    return 0;
}
static int64_t pad_binary(PadEval *e, int min_prec) {
    int64_t left = pad_unary(e);
    for (;;) {
        pad_skip(e);
        char opbuf[3] = {0, 0, 0};
        int oplen = 0;
        if (e->p + 1 < e->end && ((e->p[0] == '<' && e->p[1] == '<') ||
            (e->p[0] == '>' && e->p[1] == '>') || (e->p[0] == '<' && e->p[1] == '=') ||
            (e->p[0] == '>' && e->p[1] == '=') || (e->p[0] == '=' && e->p[1] == '=') ||
            (e->p[0] == '!' && e->p[1] == '=') || (e->p[0] == '&' && e->p[1] == '&') ||
            (e->p[0] == '|' && e->p[1] == '|'))) {
            opbuf[0] = e->p[0];
            opbuf[1] = e->p[1];
            oplen = 2;
        } else if (e->p < e->end && strchr("+-*/%<>|&^", *e->p)) {
            opbuf[0] = *e->p;
            oplen = 1;
        } else {
            return left;
        }
        int prec = pad_prec(opbuf);
        if (prec < min_prec) return left;
        e->p += oplen;
        int64_t right = pad_binary(e, prec + 1);
        switch (opbuf[0]) {
        case '|': left = oplen == 2 ? (left || right) : (left | right); break;
        case '&': left = oplen == 2 ? (left && right) : (left & right); break;
        case '^': left = left ^ right; break;
        case '+': left = left + right; break;
        case '-': left = left - right; break;
        case '*': left = left * right; break;
        case '/': left = right ? left / right : 0; break;
        case '%': left = right ? left % right : 0; break;
        case '<': left = oplen == 2 && opbuf[1] == '<' ? left << right
                        : opbuf[1] == '=' ? left <= right : left < right; break;
        case '>': left = oplen == 2 && opbuf[1] == '>' ? (right >= 64 ? 0 : left >> right)
                        : opbuf[1] == '=' ? left >= right : left > right; break;
        case '=': left = left == right; break;
        case '!': left = left != right; break;
        }
    }
}
static int64_t pad_eval_ternary(PadEval *e) {
    int64_t cond = pad_binary(e, 1);
    pad_skip(e);
    if (e->p >= e->end || *e->p != '?') return cond;
    e->p++;
    int64_t yes;
    pad_skip(e);
    if (e->p < e->end && *e->p == ':') {
        yes = cond;
    } else {
        yes = pad_eval_ternary(e);
    }
    pad_skip(e);
    if (e->p >= e->end || *e->p != ':')
        cf_die((int)cur_line(), "expected ':' in asm padding expression");
    e->p++;
    int64_t no = pad_eval_ternary(e);
    return cond ? yes : no;
}
static int64_t asm_pad_eval_ex(const char *expr, AsmOcc *occs, unsigned nocc,
                               uint32_t seq, int cur_stream, uint32_t cur_off,
                               const X86AsmOperand *ops, unsigned opcount,
                               bool *saw_label) {
    PadEval e = {expr, expr + strlen(expr), occs, nocc, seq, cur_stream, cur_off, ops, opcount, false};
    int64_t v = pad_eval_ternary(&e);
    pad_skip(&e);
    if (e.p != e.end) cf_die((int)cur_line(), "trailing text in asm padding expression");
    if (saw_label) *saw_label = e.saw_label;
    return v;
}
static int64_t asm_pad_eval(const char *expr, AsmOcc *occs, unsigned nocc,
                            uint32_t seq, int cur_stream, uint32_t cur_off,
                            const X86AsmOperand *ops, unsigned opcount) {
    return asm_pad_eval_ex(expr, occs, nocc, seq, cur_stream, cur_off, ops, opcount, NULL);
}


/* Evaluate a pure constant wire graph (for %c operands whose synth
 * expression was not folded, e.g. (2 | branch) with branch inlined as a
 * constant). Returns false for anything non-constant. */
static bool asm_wire_const_eval(uint16_t wire, int64_t *out, unsigned depth) {
    if (depth > 32 || wire == WIRE_NONE || wire >= g_cf.node_count) return false;
    const Node *n = &g_cf.nodes[wire];
    int64_t a = 0, b = 0;
    switch (n->op) {
    case OP_CONST: *out = g_cf.consts[n->imm]; return true;
    case OP_COPY: return asm_wire_const_eval(n->in0, out, depth + 1);
    case OP_FFLOP_RD: {
        /* Trace back to the latest flop write for this slot: a constant
         * stored through a local (e.g. __flags in __WARN_FLAGS) survives
         * flushes as FFLOP_RD of the defining wire. */
        for (uint32_t i = wire; i-- > 0;) {
            const Node *w = &g_cf.nodes[i];
            if (w->op == OP_FFLOP_WR && w->imm == n->imm)
                return asm_wire_const_eval(w->in0, out, depth + 1);
        }
        return false;
    }
    case OP_UXTB: if (!asm_wire_const_eval(n->in0, &a, depth + 1)) return false;
                  *out = (uint64_t)a & 0xffu; return true;
    case OP_UXTH: if (!asm_wire_const_eval(n->in0, &a, depth + 1)) return false;
                  *out = (uint64_t)a & 0xffffu; return true;
    case OP_UXTW: if (!asm_wire_const_eval(n->in0, &a, depth + 1)) return false;
                  *out = (uint64_t)a & 0xffffffffu; return true;
    case OP_SXTB: if (!asm_wire_const_eval(n->in0, &a, depth + 1)) return false;
                  *out = (int8_t)a; return true;
    case OP_SXTH: if (!asm_wire_const_eval(n->in0, &a, depth + 1)) return false;
                  *out = (int16_t)a; return true;
    case OP_SXTW: if (!asm_wire_const_eval(n->in0, &a, depth + 1)) return false;
                  *out = (int32_t)a; return true;
    case OP_NEG: if (!asm_wire_const_eval(n->in0, &a, depth + 1)) return false;
                 *out = -a; return true;
    case OP_BITNOT: if (!asm_wire_const_eval(n->in0, &a, depth + 1)) return false;
                    *out = ~a; return true;
    case OP_LNOT: if (!asm_wire_const_eval(n->in0, &a, depth + 1)) return false;
                  *out = !a; return true;
    case OP_SHL_IMM: if (!asm_wire_const_eval(n->in0, &a, depth + 1)) return false;
                     *out = (n->imm >= 0 && n->imm < 64) ? (int64_t)((uint64_t)a << n->imm) : 0; return true;
    case OP_ASR_IMM: if (!asm_wire_const_eval(n->in0, &a, depth + 1)) return false;
                     *out = (n->imm >= 0 && n->imm < 64) ? a >> n->imm : (a < 0 ? -1 : 0); return true;
    case OP_LSR_IMM: if (!asm_wire_const_eval(n->in0, &a, depth + 1)) return false;
                     *out = (n->imm >= 0 && n->imm < 64) ? (int64_t)((uint64_t)a >> n->imm) : 0; return true;
    case OP_AND_IMM: if (!asm_wire_const_eval(n->in0, &a, depth + 1)) return false;
                     *out = a & n->imm; return true;
    case OP_ADD_IMM: if (!asm_wire_const_eval(n->in0, &a, depth + 1)) return false;
                     *out = a + n->imm; return true;
    case OP_SUB_IMM: if (!asm_wire_const_eval(n->in0, &a, depth + 1)) return false;
                     *out = a - n->imm; return true;
    case OP_OR: case OP_AND: case OP_XOR: case OP_ADD: case OP_SUB:
    case OP_MUL: case OP_SHL: case OP_ASR: case OP_LSR: case OP_SDIV:
    case OP_SMOD: case OP_UDIV: case OP_UMOD: {
        if (!asm_wire_const_eval(n->in0, &a, depth + 1)) return false;
        if (!asm_wire_const_eval(n->in1, &b, depth + 1)) return false;
        switch (n->op) {
        case OP_OR: *out = a | b; break;
        case OP_AND: *out = a & b; break;
        case OP_XOR: *out = a ^ b; break;
        case OP_ADD: *out = a + b; break;
        case OP_SUB: *out = a - b; break;
        case OP_MUL: *out = (int64_t)((uint64_t)a * (uint64_t)b); break;
        case OP_SHL: *out = (b >= 0 && b < 64) ? (int64_t)((uint64_t)a << b) : 0; break;
        case OP_ASR: *out = (b >= 0 && b < 64) ? a >> b : (a < 0 ? -1 : 0); break;
        case OP_LSR: *out = (b >= 0 && b < 64) ? (int64_t)((uint64_t)a >> b) : 0; break;
        case OP_SDIV: *out = b ? a / b : 0; break;
        case OP_SMOD: *out = b ? a % b : 0; break;
        case OP_UDIV: *out = b ? (int64_t)((uint64_t)a / (uint64_t)b) : 0; break;
        case OP_UMOD: *out = b ? (int64_t)((uint64_t)a % (uint64_t)b) : 0; break;
        default: return false;
        }
        return true;
    }
    default: return false;
    }
}

/* Intern a template symbol name into the string pool (NUL-terminated)
 * for by-name relocations: template text lives in a malloc'd copy after
 * comment stripping, so sym slices do not point into the pool. */
static uint32_t asm_intern_sym(CfStr sym) {
    uint32_t off = cf_reserve_literal(sym.len + 1);
    memcpy(g_cf.str_pool + off, sym.ptr, sym.len);
    g_cf.str_pool[off + sym.len] = 0;
    return off;
}

/* Strip redundant parentheses wrapping the whole operand: `(1b) - .`,
 * `((foo))`, `(771b - 772b)` in asm data directives. */
static CfStr asm_strip_wrapping_parens(CfStr e) {
    for (;;) {
        e = asm_trim(e);
        if (e.len < 2 || e.ptr[0] != '(') return e;
        int depth = 0;
        bool wraps = true;
        for (size_t i = 0; i < e.len; i++) {
            if (e.ptr[i] == '(') depth++;
            else if (e.ptr[i] == ')') {
                depth--;
                if (depth < 0 || (depth == 0 && i + 1 < e.len)) { wraps = false; break; }
            }
        }
        if (!wraps || depth != 0) return e;
        e = cf_str(e.ptr + 1, e.len - 2);
    }
}

/* Parse one label reference at the cursor: numeric `771b`/`774f` or an
 * identifier. Returns false when the text is not a label reference. */
static bool asm_parse_label_ref(CfStr *text, int *num, CfStr *name, int *dir) {
    *num = -1;
    *name = (CfStr){0};
    *dir = 0;
    asm_skip_space(text);
    if (!text->len) return false;
    if (text->ptr[0] == '(') {
        int depth = 0;
        size_t i;
        for (i = 0; i < text->len; i++) {
            if (text->ptr[i] == '(') depth++;
            else if (text->ptr[i] == ')') { depth--; if (depth == 0) break; }
        }
        if (depth != 0 || i >= text->len) return false;
        CfStr inside = cf_str(text->ptr + 1, i - 1);
        CfStr after = cf_str(text->ptr + i + 1, text->len - i - 1);
        if (!asm_parse_label_ref(&inside, num, name, dir)) return false;
        asm_skip_space(&inside);
        if (inside.len) return false;
        *text = after;
        return true;
    }
    if (asm_digit(*text)) {
        unsigned nv = 0;
        while (text->len && asm_digit(*text)) {
            nv = nv * 10u + (unsigned)(*text->ptr - '0');
            text->ptr++;
            text->len--;
        }
        if (text->len >= 1 && (*text->ptr == 'b' || *text->ptr == 'f') &&
            (text->len == 1 || !asm_is_ident_char(text->ptr[1]))) {
            *num = (int)nv;
            *dir = *text->ptr == 'f' ? 1 : -1;
            text->ptr++;
            text->len--;
            return true;
        }
        return false;
    }
    if (asm_is_ident_start(text->ptr[0])) {
        const char *wp = text->ptr;
        while (text->len && asm_is_ident_char(*text->ptr)) {
            text->ptr++;
            text->len--;
        }
        *name = cf_str_between(wp, text->ptr);
        return true;
    }
    return false;
}

typedef struct {
    int number; CfStr name; int dir; int64_t ladd;
    int is_diff; int diff_op;
    int number2; CfStr name2; int dir2; int64_t ladd2;
} AsmLabelExpr;

/* Parse LABELREF [(+|-) LABELREF] [(+|-) NUM] from an asm data operand. */
static bool asm_parse_label_expr(CfStr text, AsmLabelExpr *out) {
    memset(out, 0, sizeof(*out));
    out->number = -1;
    out->number2 = -1;
    CfStr t = asm_strip_wrapping_parens(text);
    if (!asm_parse_label_ref(&t, &out->number, &out->name, &out->dir)) return false;
    asm_skip_space(&t);
    if (t.len && (*t.ptr == '+' || *t.ptr == '-')) {
        CfStr save = t;
        int op = *t.ptr == '-' ? -2 : -3;
        t.ptr++;
        t.len--;
        asm_skip_space(&t);
        int n2 = -1, d2 = 0;
        CfStr nm2 = {0};
        CfStr t2 = t;
        if (asm_parse_label_ref(&t2, &n2, &nm2, &d2)) {
            out->is_diff = 1;
            out->diff_op = op;
            out->number2 = n2;
            out->name2 = nm2;
            out->dir2 = d2;
            t = t2;
        } else {
            t = save;
        }
    }
    asm_skip_space(&t);
    if (t.len && (*t.ptr == '+' || *t.ptr == '-')) {
        bool neg = *t.ptr == '-';
        t.ptr++;
        t.len--;
        asm_skip_space(&t);
        uint64_t v = 0;
        bool any = false;
        if (t.len >= 2 && t.ptr[0] == '0' && (t.ptr[1] == 'x' || t.ptr[1] == 'X')) {
            t.ptr += 2;
            t.len -= 2;
            while (t.len && isxdigit((unsigned char)*t.ptr)) {
                char c = *t.ptr++;
                t.len--;
                v = v * 16u + (c <= '9' ? (uint64_t)(c - '0') : (uint64_t)((c | 32) - 'a' + 10));
                any = true;
            }
        } else {
            while (t.len && asm_digit(t)) {
                v = v * 10u + (uint64_t)(*t.ptr++ - '0');
                t.len--;
                any = true;
            }
        }
        if (!any) return false;
        if (out->is_diff) out->ladd2 = neg ? -(int64_t)v : (int64_t)v;
        else out->ladd = neg ? -(int64_t)v : (int64_t)v;
    }
    asm_skip_space(&t);
    return !t.len;
}

/* Resolve an address wire to a symbolic name (global/core/extern) when it
 * denotes a link-time constant address, chasing copies, flop reads and
 * constant offsets.  Returns NULL for runtime addresses; on success
 * *off_out receives the constant byte offset added to the symbol. */
static const char *asm_sym_name_for_wire(uint16_t wire, int32_t *off_out) {
    const Node *nd = NULL;
    int64_t off = 0;
    for (unsigned guard = 0; guard < 16 && wire != WIRE_NONE; guard++) {
        nd = &g_cf.nodes[wire];
        if (nd->op == OP_COPY) { wire = nd->in0; continue; }
        if (nd->op == OP_FFLOP_RD) {
            uint16_t defw = WIRE_NONE;
            for (uint32_t wi = wire; wi-- > 0;) {
                if (g_cf.nodes[wi].op == OP_FFLOP_WR && g_cf.nodes[wi].imm == nd->imm) {
                    defw = g_cf.nodes[wi].in0;
                    break;
                }
            }
            if (defw == WIRE_NONE) return NULL;
            wire = defw;
            continue;
        }
        if (nd->op == OP_ADD) {
            /* symbol + const (either order); a runtime index term loses */
            uint16_t w0 = nd->in0, w1 = nd->in1;
            while (w0 != WIRE_NONE && g_cf.nodes[w0].op == OP_COPY) w0 = g_cf.nodes[w0].in0;
            while (w1 != WIRE_NONE && g_cf.nodes[w1].op == OP_COPY) w1 = g_cf.nodes[w1].in0;
            if (w0 == WIRE_NONE || w1 == WIRE_NONE) return NULL;
            const Node *cn = &g_cf.nodes[w1];
            const Node *sn = &g_cf.nodes[w0];
            if (cn->op == OP_CONST && sn->op != OP_CONST) {
                off += g_cf.consts[cn->imm];
                wire = w0;
                continue;
            }
            if (sn->op == OP_CONST && cn->op != OP_CONST) {
                off += g_cf.consts[sn->imm];
                wire = w1;
                continue;
            }
            return NULL;
        }
        break;
    }
    if (!nd) return NULL;
    const char *nm = NULL;
    if (nd->op == OP_GLOB_ADDR) {
        int32_t gi = cf_global_at_offset((uint32_t)nd->imm);
        if (gi >= 0) nm = g_cf.globals[gi].name;
    } else if (nd->op == OP_CORE_ADDR) {
        if (!nd->aux && nd->imm >= 0 && nd->imm < (int32_t)g_cf.core_count)
            nm = g_cf.cores[nd->imm].name;
        else if (nd->aux == 1 && nd->imm >= 0 && nd->imm < (int32_t)g_cf.extern_count)
            nm = g_cf.externs[nd->imm].name;
    }
    if (nm) *off_out = (int32_t)off;
    return nm;
}

static void synth_x64_asm(CfStr text, bool is_volatile) {
    s_asm_goto_count = 0;
    /* Strip C-style comments (CC_SET emits an output-condition comment
     * into flag-output templates). Quote-aware so .asciz text survives. */
    char *clean = malloc(text.len + 1);
    {
        if (!clean) cf_die((int)cur_line(), "out of memory");
        size_t w = 0;
        bool in_str = false;
        for (size_t i = 0; i < text.len; i++) {
            char ch = text.ptr[i];
            if (in_str) {
                clean[w++] = ch;
                if (ch == '\\' && i + 1 < text.len) clean[w++] = text.ptr[++i];
                else if (ch == '"') in_str = false;
                continue;
            }
            if (ch == '"') { in_str = true; clean[w++] = ch; continue; }
            if (ch == '/' && i + 1 < text.len && text.ptr[i + 1] == '*') {
                i += 2;
                while (i + 1 < text.len && !(text.ptr[i] == '*' && text.ptr[i + 1] == '/')) i++;
                i++;   /* consume the closing '/' via loop increment */
                clean[w++] = ' ';
                continue;
            }
            clean[w++] = ch;
        }
        clean[w] = '\0';
        text = cf_str(clean, w);
    }
    X86AsmOperand ops[X86_ASM_MAX_OPERANDS];
    memset(ops, 0, sizeof(ops));
    unsigned count = 0;
    bool memory_clobber = false;

    for (unsigned group = 0; group < 2; group++) {
        bool output = group == 0;
        if (peek_kind() == TOK_COLON) cf_token_pos++;
        else break;
        while (peek_kind() == TOK_STR || peek_kind() == TOK_META_STR || peek_kind() == TOK_LBRACK) {
            if (count == X86_ASM_MAX_OPERANDS)
                cf_die((int)cur_line(), "too many inline assembly operands");
            CfStr name = {0};
            if (peek_kind() == TOK_LBRACK) {
                cf_token_pos++;
                if (peek_kind() != TOK_IDENT)
                    cf_die((int)cur_line(), "expected assembly operand name");
                name = tok_name(cur_tok());
                cf_token_pos++;
                expect_tok(TOK_RBRACK, "']' after assembly operand name");
            }
            CfStr constraint = asm_string();
            expect_tok(TOK_LPAREN, "'(' before assembly operand");
            /* Decode '=', '&', '+' prefixes and the constraint letters. */
            const char *c = constraint.ptr;
            size_t clen = constraint.len;
            bool plus = false;
            while (clen && (*c == '=' || *c == '&' || *c == '+')) {
                if (*c == '+') plus = true;
                c++;
                clen--;
            }
            bool has_r = false, has_l = false, has_m = false;
            for (size_t i = 0; i < clen; i++) {
                if (c[i] == 'r' || c[i] == 'q') has_r = true;
                else if (c[i] == 'l') has_l = true;
                else if (c[i] == 'm') has_m = true;
                /* 'g' (general): register or memory, compiler's choice --
                 * model as both; the template prescan below picks memory
                 * when the operand is used parenthesized. */
                else if (c[i] == 'g') { has_r = true; has_m = true; }
            }
            X86AsmOperand *op = &ops[count];
            op->name = name;
            op->constraint = constraint;
            op->reg = 0xFF;
            op->addr_wire = WIRE_NONE;
            op->wire = WIRE_NONE;
            op->tie = -1;
            op->flag_cc = -1;
            if (output) {
                LVal target = synth_operand_lvalue();
                if (target.kind == LV_NONE || target.kind == LV_BITFIELD)
                    cf_die((int)cur_line(), "assembly output requires a writable lvalue");
                op->output = true;
                op->target = target;
                op->type = target.type;
                if (plus) {
                    op->wire = lval_to_rval(target).wire;
                    op->also_input = true;
                }
                if (clen >= 3 && c[0] == '@' && c[1] == 'c' && c[2] == 'c') {
                    /* GCC flag output: operand receives the condition code
                     * as 0/1 via a setcc we emit after the template. */
                    op->flag_cc = x86_flag_cc_index(c + 3, clen - 3);
                    if (op->flag_cc < 0)
                        cf_die((int)cur_line(), "unsupported x86-64 assembly output constraint '%.*s'",
                               CF_STR_FMT(constraint));
                } else if (clen == 1 && strchr("abcdSD", c[0])) {
                    op->reg = (uint8_t)(c[0] == 'a' ? 0 : c[0] == 'b' ? 3 : c[0] == 'c' ? 1
                                       : c[0] == 'd' ? 2 : c[0] == 'S' ? 6 : 7);
                    op->fixed_reg = true;
                } else if (has_m && !has_r && !has_l) {
                    op->is_mem = true;
                } else if (has_r || has_l || has_m) {
                    /* register unless the template prescan says memory */
                } else {
                    cf_die((int)cur_line(), "unsupported x86-64 assembly output constraint '%.*s'",
                           CF_STR_FMT(constraint));
                }
            } else {
                /* A memory constraint needs the operand's address, not its
                 * value: parse as an lvalue first and keep both forms (the
                 * "rm" prescan below picks between them). */
                bool mem_only = has_m && !has_r && !has_l;
                if (has_m) {
                    uint32_t saved_pos = cf_token_pos;
                    uint32_t saved_nodes = g_cf.node_count;
                    LVal lv = synth_operand_lvalue();
                    if (lv.kind == LV_MEM) {
                        op->addr_wire = synth_lvalue_address(lv);
                        op->wire = mem_only ? op->addr_wire : lval_to_rval(lv).wire;
                        op->type = lv.type;
                    } else {
                        cf_token_pos = saved_pos;
                        g_cf.node_count = saved_nodes;
                        ExprVal input = synth_expr();
                        op->wire = input.wire;
                        op->type = input.type;
                    }
                } else {
                    ExprVal input = synth_expr();
                    op->wire = input.wire;
                    op->type = input.type;
                }
                op->output = false;
                if (clen == 1 && c[0] >= '0' && c[0] <= '9') {
                    /* Matching constraint: share an earlier operand's register. */
                    unsigned t = (unsigned)(c[0] - '0');
                    if (t >= count)
                        cf_die((int)cur_line(), "assembly matching constraint refers to operand %u", t);
                    op->tie = (int)t;
                } else if ((clen == 2 && c[0] == 'N' && c[1] == 'd') || (clen == 1 && c[0] == 'd')) {
                    op->reg = 2;
                    op->fixed_reg = true;
                } else if (clen == 1 && strchr("abcSD", c[0])) {
                    op->reg = (uint8_t)(c[0] == 'a' ? 0 : c[0] == 'b' ? 3 : c[0] == 'c' ? 1
                                       : c[0] == 'S' ? 6 : 7);
                    op->fixed_reg = true;
                } else if (clen == 1 && (c[0] == 'i' || c[0] == 'n' ||
                                        /* ranged immediates: I=0..31, J=-128..127, K=-1, L=0..255 */
                                        c[0] == 'I' || c[0] == 'J' || c[0] == 'K' || c[0] == 'L')) {
                    op->is_imm = true;
                } else if (has_m && !has_r && !has_l && !strchr(c, 'g')) {
                    op->is_mem = true;
                } else if (has_r || has_l || has_m || strchr(c, 'g')) {
                    /* register (or memory after prescan for "rm") */
                } else {
                    cf_die((int)cur_line(), "unsupported x86-64 assembly input constraint '%.*s'",
                           CF_STR_FMT(constraint));
                }
            }
            (void)has_r;
            expect_tok(TOK_RPAREN, "')' after assembly operand");
            count++;
            if (peek_kind() != TOK_COMMA) break;
            cf_token_pos++;
        }
    }
    if (peek_kind() == TOK_COLON) {
        cf_token_pos++;
        if (peek_kind() == TOK_STR || peek_kind() == TOK_META_STR) {
            for (;;) {
                CfStr clobber = asm_string();
                if (cf_str_eq(clobber, CF_STR_LIT("memory"))) memory_clobber = true;
                /* Register clobbers need nothing: staging is a full barrier. */
                if (peek_kind() != TOK_COMMA) break;
                cf_token_pos++;
                if (peek_kind() != TOK_STR && peek_kind() != TOK_META_STR) break;
            }
        }
    }
    if (s_asm_goto_active && peek_kind() == TOK_COLON) {
        /* asm goto label section: identifiers naming C labels. Registering
         * them now lets %l[...] template operands resolve to IR labels;
         * the label definitions later in the body emit the OP_LABEL. */
        cf_token_pos++;
        for (;;) {
            if (peek_kind() != TOK_IDENT)
                cf_die((int)cur_line(), "expected label name in asm goto");
            CfStr lname = tok_name(cur_tok());
            cf_token_pos++;
            if (s_asm_goto_count >= sizeof(s_asm_goto_labels) / sizeof(s_asm_goto_labels[0]))
                cf_die((int)cur_line(), "too many asm goto labels");
            UserLabel *ul = get_or_alloc_user_label(lname);
            /* The branch edge lives only inside the asm bytes: mark the
             * label address-taken so CFG passes keep its block alive. */
            ul->address_taken = true;
            if (s_cur_core) s_cur_core->label_addresses = 1;
            s_asm_goto_labels[s_asm_goto_count].name = lname;
            s_asm_goto_labels[s_asm_goto_count].lbl_id = ul->lbl_id;
            s_asm_goto_count++;
            if (peek_kind() != TOK_COMMA) break;
            cf_token_pos++;
        }
    }
    expect_tok(TOK_RPAREN, "')' after inline assembly");

    /* "rm" operands used parenthesized in the template are memory. */
    for (unsigned i = 0; i < count; i++) {
        X86AsmOperand *op = &ops[i];
        if (op->is_mem || op->is_imm || op->fixed_reg) continue;
        const char *c = op->constraint.ptr;
        size_t clen = op->constraint.len;
        while (clen && (*c == '=' || *c == '&' || *c == '+')) { c++; clen--; }
        bool has_m = false;
        for (size_t k = 0; k < clen; k++) if (c[k] == 'm' || c[k] == 'g') has_m = true;
        if (has_m && x86_template_uses_paren(text, i, op->name)) {
            if (op->output && op->target.kind == LV_FLOP)
                cf_die((int)cur_line(), "memory assembly constraint '%.*s' on a register local in '%s'", CF_STR_FMT(op->constraint), s_cur_core ? s_cur_core->name : "?");
            if (!op->output && op->addr_wire == WIRE_NONE)
                cf_die((int)cur_line(), "memory assembly constraint requires an lvalue operand");
            op->is_mem = true;
        }
    }

    /* Physical register assignment (caller-saved pool; rsp/rbp excluded). */
    bool used[16] = {false};
    used[4] = used[5] = true;
    /* An operand bound to a register variable (e.g. the "+r"
     * (current_stack_pointer) of ASM_CALL_CONSTRAINT) must live in its
     * bound register: allocating a pool register instead makes the
     * writeback restore that register's post-asm value (clobbered by
     * any call in the template) into the bound variable. */
    for (unsigned i = 0; i < count; i++)
        if (ops[i].target.kind == LV_REGASM) {
            ops[i].reg = (uint8_t)ops[i].target.slot;
            ops[i].fixed_reg = true;
        }
    for (unsigned i = 0; i < count; i++)
        if (ops[i].fixed_reg) used[ops[i].reg] = true;
    static const uint8_t pool[] = {0, 1, 2, 3, 6, 7, 8, 9, 10, 11};
    for (unsigned i = 0; i < count; i++) {
        X86AsmOperand *op = &ops[i];
        if (op->is_imm) {
            const Node *nd = op->wire != WIRE_NONE ? &g_cf.nodes[op->wire] : NULL;
            if (!nd || nd->op != OP_CONST) {
                /* GCC also accepts a register-valued "i" operand when the
                 * template prints it with %c (rip_rel_ptr idiom): treat it
                 * as a plain register input. */
                op->is_imm = false;
                op->imm_regvalued = true;
            } else {
                op->arg.kind = X86A_IMM;
                op->arg.imm64 = g_cf.consts[nd->imm];
                op->arg.imm = (int32_t)op->arg.imm64;
                op->arg.size = 0;
                continue;
            }
        }
        if (op->tie >= 0) continue;   /* resolved in the second pass below */
        if (op->reg == 0xFF) {
            bool assigned = false;
            for (unsigned k = 0; k < sizeof(pool); k++)
                if (!used[pool[k]]) {
                    op->reg = pool[k];
                    used[pool[k]] = true;
                    assigned = true;
                    break;
                }
            if (!assigned) cf_die((int)cur_line(), "x86-64 inline assembly needs more registers than are available");
        }
        uint32_t tsz = op->type.ptr_depth || op->type.is_array ? 8u : cf_type_size(op->type);
        uint8_t dsize = tsz >= 8 ? 3 : tsz == 4 ? 0 : tsz == 2 ? 2 : 1;
        const char *c = op->constraint.ptr;
        size_t clen = op->constraint.len;
        while (clen && (*c == '=' || *c == '&' || *c == '+')) { c++; clen--; }
        for (size_t k = 0; k < clen; k++) if (c[k] == 'l') dsize = 3;
        op->arg.kind = op->is_mem ? X86A_MEM : X86A_REG;
        op->arg.reg = op->reg;
        op->arg.size = dsize;
        /* Object mode only: the JIT resolves PC32_SYM relocs for defined
         * globals incorrectly, and in-place execution does not need the
         * rip-relative form (staging is correct there). */
        if (op->is_mem && !op->output && (g_cf.cli_flags & CLI_HOSTED_OBJ)) {
            int32_t soff = 0;
            const char *nm = asm_sym_name_for_wire(op->addr_wire, &soff);
            if (nm && nm[0]) {
                op->sym_mem = true;
                op->arg.rip_rel = true;
                op->arg.sym = cf_str_cstr(nm);
                op->arg.imm = soff;
                op->arg.has_disp = soff != 0;
                op->arg.has_index = false;
            }
        } else if (op->is_mem && op->output && (g_cf.cli_flags & CLI_HOSTED_OBJ) &&
                   op->target.kind == LV_MEM && op->target.idx_wire == WIRE_NONE) {
            int32_t soff = 0;
            const char *nm = asm_sym_name_for_wire(op->target.addr_wire, &soff);
            if (nm && nm[0]) {
                op->sym_mem = true;
                op->arg.rip_rel = true;
                op->arg.sym = cf_str_cstr(nm);
                op->arg.imm = soff + op->target.offset;
                op->arg.has_disp = op->arg.imm != 0;
                op->arg.has_index = false;
            }
        }
    }
    for (unsigned i = 0; i < count; i++) {
        X86AsmOperand *op = &ops[i];
        if (op->tie < 0) continue;
        op->reg = ops[op->tie].reg;
        if (op->reg == 0xFF)
            cf_die((int)cur_line(), "assembly matching constraint operand has no register");
        if (op->is_mem || ops[op->tie].arg.kind == X86A_MEM) {
            /* Tied memory operand (used parenthesized): keep the memory
             * form -- register base (or RIP-relative symbol) of the tied
             * operand -- instead of forcing a register operand. */
            op->arg = ops[op->tie].arg;
            op->arg.reg = op->reg;
            op->arg.size = ops[op->tie].arg.size;
            if (ops[op->tie].sym_mem) {
                op->sym_mem = true;
                op->arg.rip_rel = true;
                op->arg.sym = ops[op->tie].arg.sym;
            }
        } else {
            op->arg.kind = X86A_REG;
            op->arg.reg = op->reg;
            op->arg.size = ops[op->tie].arg.size;
        }
    }

    /* Materialize output target addresses into frame temps before the
     * flush: staging may clobber any register holding an address wire
     * computed during constraint parsing, but store-back runs after the
     * asm bytes and must not depend on those wires surviving. */
    int32_t out_addr_off[X86_ASM_MAX_OPERANDS];
    for (unsigned i = 0; i < count; i++) {
        out_addr_off[i] = -1;
        X86AsmOperand *op = &ops[i];
        if (!op->output || op->target.kind != LV_MEM) continue;
        uint16_t addr = synth_lvalue_address(op->target);
        int32_t off = (int32_t)reserve_local_storage(make_type(TY_U64), 0);
        uint16_t taddr = emit_node(OP_STACK_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, off);
        LVal tmp = { LV_MEM, 0, taddr, WIRE_NONE, 0, 0, make_type(TY_U64) };
        emit_mem_store(tmp, addr);
        out_addr_off[i] = off;
    }

    flush_and_invalidate_flops();

    /* Stage values (or addresses, for memory operands) through frame temps. */
    uint16_t staged[X86_ASM_MAX_OPERANDS];
    for (unsigned i = 0; i < count; i++) {
        staged[i] = WIRE_NONE;
        X86AsmOperand *op = &ops[i];
        uint16_t val;
        if (op->is_imm || op->sym_mem) continue;
        if (op->output && op->is_mem) val = synth_lvalue_address(op->target);
        else if (op->output && !op->also_input) continue;
        else if (!op->output && op->is_mem) val = op->addr_wire;
        else val = op->wire;
        int32_t off = (int32_t)reserve_local_storage(make_type(TY_U64), 0);
        uint16_t addr = emit_node(OP_STACK_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, off);
        LVal tmp = { LV_MEM, 0, addr, WIRE_NONE, 0, 0, make_type(TY_U64) };
        emit_mem_store(tmp, val);
        staged[i] = emit_mem_load(tmp);
    }
    for (unsigned k = count; k-- > 0;) {
        X86AsmOperand *op = &ops[k];
        if (!op->output || !op->also_input || op->is_mem || op->is_imm) continue;
        emit_node(OP_X86_ASM_STAGE, 0, 0, staged[k], WIRE_NONE, WIRE_NONE, op->reg);
    }
    for (unsigned i = 0; i < count; i++) {
        X86AsmOperand *op = &ops[i];
        if (op->sym_mem) continue;
        if (op->output || op->is_imm) {
            if (op->output && op->is_mem)
                emit_node(OP_X86_ASM_STAGE, 0, 0, staged[i], WIRE_NONE, WIRE_NONE, op->reg);
            continue;
        }
        emit_node(OP_X86_ASM_STAGE, 0, 0, staged[i], WIRE_NONE, WIRE_NONE, op->reg);
    }

    /* ---- Buffered template encoding with .pushsection side streams ---- */
    typedef struct { uint8_t *data; uint32_t len, cap; } AsmBuf;
    typedef struct {
        uint32_t off; uint8_t type; uint8_t sym_kind; uint32_t sym_id;
        int32_t target_stream; uint32_t target_off; int64_t addend;
    } TmpReloc;
    typedef struct {
        uint32_t name_off; uint32_t flags;
        AsmBuf buf;
        TmpReloc *relocs; uint32_t nreloc, capreloc;
        uint32_t seg_start;
    } AsmStream;
    typedef struct { int stream; uint32_t field_off; int number; CfStr name; int dir; uint32_t seq; int64_t extra; int is_branch; int number2; CfStr name2; int dir2; int64_t ladd2; int width; } AsmPendRef;
    typedef struct { int stream; uint32_t insert_off; char *expr; uint8_t fill; int kind; uint32_t seq; } AsmPendPad;
    typedef struct { int stream; uint32_t seg_start; uint32_t seg_end; uint32_t chunk; } AsmSegment;

    AsmStream streams[16];
    unsigned nstreams = 1;
    memset(streams, 0, sizeof(streams));
    streams[0].flags = 2 | 4;   /* SHF_ALLOC | SHF_EXECINSTR */
    int cur_stream = 0;
    uint8_t pending_prefix = 0;   /* `rep;`/`lock;` applies to the next insn */
    bool in_macro_def = false;    /* inside a GAS .macro ... .endm definition */
    AsmOcc occs[512];
    unsigned nocc = 0;
    unsigned occ_base = 0;
    uint32_t occ_seq = 0;
    AsmPendRef pendrefs[256];
    unsigned npendref = 0;
    AsmPendPad pendpads[64];
    unsigned npendpad = 0;
    AsmSegment segments[512];
    unsigned nsegments = 0;

    #define ASMBUF_PUT(buf, bytes, n) do { \
        AsmBuf *_b = (buf); \
        if (_b->len + (uint32_t)(n) > _b->cap) { \
            uint32_t _nc = _b->cap ? _b->cap * 2 : 64; \
            while (_nc < _b->len + (uint32_t)(n)) _nc *= 2; \
            _b->data = realloc(_b->data, _nc); \
            if (!_b->data) cf_die((int)cur_line(), "out of memory"); \
            _b->cap = _nc; \
        } \
        memcpy(_b->data + _b->len, (bytes), (size_t)(n)); \
        _b->len += (uint32_t)(n); \
    } while (0)
    #define STREAM_RELOC(st, r) do { \
        AsmStream *_s = (st); \
        if (_s->nreloc >= _s->capreloc) { \
            _s->capreloc = _s->capreloc ? _s->capreloc * 2 : 16; \
            _s->relocs = realloc(_s->relocs, _s->capreloc * sizeof(TmpReloc)); \
            if (!_s->relocs) cf_die((int)cur_line(), "out of memory"); \
        } \
        _s->relocs[_s->nreloc++] = (r); \
    } while (0)
    /* Resolve a label reference to (stream, offset); dies if undefined. */
    #define RESOLVE_OCC(_num, _nm, _dir, _seq, out_stream, out_off) do { \
        bool _found = false; \
        if ((_dir) < 0) { \
            uint32_t _best = 0; \
            for (unsigned _i = 0; _i < nocc; _i++) { \
                bool _m = (_num) >= 0 ? (occs[_i].number == (_num)) \
                                     : (occs[_i].name.len && cf_str_eq(occs[_i].name, (_nm))); \
                if (_m && occs[_i].seq <= (_seq) && (!_found || occs[_i].seq >= _best)) { \
                    _best = occs[_i].seq; *(out_stream) = occs[_i].stream; \
                    *(out_off) = occs[_i].off; _found = true; \
                } \
            } \
        } else if ((_dir) > 0) { \
            uint32_t _best = 0xFFFFFFFFu; \
            for (unsigned _i = 0; _i < nocc; _i++) { \
                bool _m = (_num) >= 0 ? (occs[_i].number == (_num)) \
                                     : (occs[_i].name.len && cf_str_eq(occs[_i].name, (_nm))); \
                if (_m && occs[_i].seq  > (_seq) && occs[_i].seq < _best) { \
                    _best = occs[_i].seq; *(out_stream) = occs[_i].stream; \
                    *(out_off) = occs[_i].off; _found = true; \
                } \
            } \
        } else { \
            for (unsigned _i = 0; _i < nocc; _i++) { \
                bool _m = (_num) >= 0 ? (occs[_i].number == (_num)) \
                                     : (occs[_i].name.len && cf_str_eq(occs[_i].name, (_nm))); \
                if (_m) { *(out_stream) = occs[_i].stream; *(out_off) = occs[_i].off; _found = true; break; } \
            } \
        } \
        if (!_found) cf_die((int)cur_line(), "undefined label in inline asm"); \
    } while (0)

    /* Substitute constant %c/%x operands textually: label names such as
     * __get_user_%c[size] need the value spliced in before encoding. */
    char *sub = malloc(text.len * 8 + 64);
    {
        if (!sub) cf_die((int)cur_line(), "out of memory");
        size_t w = 0;
        for (size_t i = 0; i < text.len; ) {
            if (text.ptr[i] == '%' && i + 1 < text.len && text.ptr[i + 1] == '%') {
                sub[w++] = text.ptr[i++];
                sub[w++] = text.ptr[i++];
                continue;
            }
            if (text.ptr[i] == '%' && i + 2 < text.len &&
                (text.ptr[i + 1] == 'c' || text.ptr[i + 1] == 'x')) {
                int idx = -1;
                size_t adv = 0;
                if (text.ptr[i + 2] == '[') {
                    const char *cb = memchr(text.ptr + i + 3, ']', text.len - i - 3);
                    if (cb) {
                        idx = x86_asm_find_operand(ops, count, -1,
                                                   cf_str_between(text.ptr + i + 3, cb));
                        adv = (size_t)(cb + 1 - (text.ptr + i));
                    }
                } else if (isdigit((unsigned char)text.ptr[i + 2])) {
                    unsigned id = 0;
                    size_t j = i + 2;
                    while (j < text.len && isdigit((unsigned char)text.ptr[j])) {
                        id = id * 10u + (unsigned)(text.ptr[j] - '0');
                        j++;
                    }
                    idx = (int)id;
                    adv = j - i;
                }
                const Node *nd = idx >= 0 && (unsigned)idx < count && ops[idx].wire != WIRE_NONE
                    ? &g_cf.nodes[ops[idx].wire] : NULL;
                if (nd && nd->op == OP_CONST && adv) {
                    int64_t v = g_cf.consts[nd->imm];
                    char numbuf[32];
                    int nl;
                    if (text.ptr[i + 1] == 'x')
                        nl = snprintf(numbuf, sizeof(numbuf), "%llx", (unsigned long long)v);
                    else
                        nl = snprintf(numbuf, sizeof(numbuf), "%lld", (long long)v);
                    memcpy(sub + w, numbuf, (size_t)nl);
                    w += (size_t)nl;
                    i += adv;
                    continue;
                }
            }
            sub[w++] = text.ptr[i++];
        }
        sub[w] = 0;
        free(clean);
        text = cf_str(sub, w);
    }

    for (CfStr rest = text; rest.len; ) {
        CfStr statement = asm_statement(&rest);
        if (!statement.len) continue;
        /* Strip trailing #-comment (outside quotes). */
        {
            bool in_str = false;
            for (size_t i = 0; i < statement.len; i++) {
                char ch = statement.ptr[i];
                if (in_str) { if (ch == '\\') i++; else if (ch == '"') in_str = false; continue; }
                if (ch == '"') in_str = true;
                else if (ch == '#') { statement.len = i; break; }
            }
            statement = asm_trim(statement);
            if (!statement.len) continue;
        }
        occ_base = nocc;
        /* Leading label definitions at the current stream offset. */
        for (;;) {
            CfStr s2 = statement;
            while (s2.len && asm_space(s2.ptr[0])) { s2.ptr++; s2.len--; }
            const char *p = s2.ptr;
            int num = -1;
            CfStr lname = {0};
            bool is_label = false;
            if (p < s2.ptr + s2.len && asm_digit(cf_str(p, 1))) {
                int nv = 0;
                const char *q = p;
                while (q < s2.ptr + s2.len && asm_digit(cf_str(q, 1))) { nv = nv * 10 + (*q - '0'); q++; }
                if (q < s2.ptr + s2.len && *q == ':') { num = nv; p = q; is_label = true; }
            } else if (p < s2.ptr + s2.len && asm_is_ident_start((unsigned char)*p)) {
                const char *q = p;
                while (q < s2.ptr + s2.len && asm_is_ident_char(*q)) q++;
                if (q < s2.ptr + s2.len && *q == ':') {
                    lname = cf_str_between(p, q);
                    p = q;
                    is_label = true;
                }
            }
            if (!is_label) break;
            if (p + 1 < s2.ptr + s2.len && p[1] == ':') break;
            p++;
            if (nocc >= sizeof(occs) / sizeof(occs[0]))
                cf_die((int)cur_line(), "too many inline asm labels");
            occs[nocc].number = num;
            occs[nocc].name = lname;
            occs[nocc].stream = cur_stream;
            occs[nocc].off = streams[cur_stream].buf.len;
            occs[nocc].seq = ++occ_seq;
            nocc++;
            statement = asm_trim(cf_str(p, (size_t)(s2.ptr + s2.len - p)));
            if (!statement.len) break;
        }
        if (!statement.len) continue;

        size_t len = 0;
        while (len < statement.len && !asm_space(statement.ptr[len])) len++;
        CfStr mnemonic = cf_str(statement.ptr, len);
        CfStr operand_text = cf_str(statement.ptr + len, statement.len - len);
        asm_skip_space(&operand_text);

        /* GAS macro definitions in templates: only extable_type_reg is
         * used (asm.h DEFINE_EXTABLE_TYPE_REG); skip its definition and
         * evaluate invocations directly below. */
        if (in_macro_def) {
            if (cf_str_eq(mnemonic, CF_STR_LIT(".endm"))) in_macro_def = false;
            continue;
        }
        if (cf_str_eq(mnemonic, CF_STR_LIT(".macro"))) { in_macro_def = true; continue; }
        if (cf_str_eq(mnemonic, CF_STR_LIT(".purgem"))) {
            if (cf_str_eq(asm_trim(operand_text), CF_STR_LIT("extable_type_reg"))) continue;
            cf_die((int)cur_line(), "unsupported inline assembly directive '%.*s'", CF_STR_FMT(mnemonic));
        }
        if (cf_str_eq(mnemonic, CF_STR_LIT("extable_type_reg"))) {
            CfStr ot = operand_text;
            long regnr = -1;
            int64_t etype = 0;
            bool have_type = false;
            while (ot.len) {
                asm_skip_space(&ot);
                const char *ns = ot.ptr;
                while (ot.len && asm_is_ident_char(*ot.ptr)) { ot.ptr++; ot.len--; }
                CfStr aname = cf_str_between(ns, ot.ptr);
                asm_skip_space(&ot);
                if (!ot.len || ot.ptr[0] != '=')
                    cf_die((int)cur_line(), "bad extable_type_reg invocation");
                ot.ptr++;
                ot.len--;
                unsigned depth = 0;
                size_t take = 0;
                while (take < ot.len) {
                    char ch = ot.ptr[take];
                    if (ch == '(' || ch == '[') depth++;
                    else if (ch == ')' || ch == ']') depth--;
                    else if (ch == ',' && depth == 0) break;
                    take++;
                }
                CfStr aval = asm_trim(cf_str(ot.ptr, take));
                if (cf_str_eq(aname, CF_STR_LIT("reg"))) {
                    X86AsmArg rarg;
                    CfStr ac = aval;
                    if (!x86_asm_operand(&ac, ops, count, 0, true, &rarg) || rarg.kind != X86A_REG)
                        cf_die((int)cur_line(), "extable_type_reg reg operand is not a register");
                    regnr = rarg.reg;
                } else if (cf_str_eq(aname, CF_STR_LIT("type"))) {
                    char *ebuf = malloc(aval.len + 1);
                    if (!ebuf) cf_die((int)cur_line(), "out of memory");
                    memcpy(ebuf, aval.ptr, aval.len);
                    ebuf[aval.len] = 0;
                    etype = asm_pad_eval(ebuf, occs, nocc, occ_seq, cur_stream,
                                         streams[cur_stream].buf.len, ops, count);
                    free(ebuf);
                    have_type = true;
                } else {
                    cf_die((int)cur_line(), "bad extable_type_reg argument '%.*s'", CF_STR_FMT(aname));
                }
                ot.ptr += take;
                ot.len -= take;
                if (ot.len && ot.ptr[0] == ',') { ot.ptr++; ot.len--; }
            }
            if (regnr < 0 || regnr > 15 || !have_type)
                cf_die((int)cur_line(), "extable_type_reg: bad register argument");
            uint32_t ev = (uint32_t)etype + ((uint32_t)regnr << 8);
            uint8_t tmpv[4];
            for (unsigned b = 0; b < 4; b++) tmpv[b] = (uint8_t)(ev >> (8 * b));
            ASMBUF_PUT(&streams[cur_stream].buf, tmpv, 4);
            continue;
        }

        if (mnemonic.len && mnemonic.ptr[0] == '.') {
            if (cf_str_eq(mnemonic, CF_STR_LIT(".pushsection")) ||
                cf_str_eq(mnemonic, CF_STR_LIT(".section"))) {
                CfStr ot = operand_text;
                asm_skip_space(&ot);
                const char *nm_begin;
                size_t nm_len;
                if (ot.len && ot.ptr[0] == '"') {
                    nm_begin = ot.ptr + 1;
                    const char *close = memchr(nm_begin, '"', ot.len - 1);
                    if (!close) cf_die((int)cur_line(), "unterminated section name in inline asm");
                    nm_len = (size_t)(close - nm_begin);
                    ot.ptr = close + 1;
                    ot.len -= nm_len + 2;
                } else {
                    nm_begin = ot.ptr;
                    while (ot.len && ot.ptr[0] != ',' && !asm_space(ot.ptr[0])) { ot.ptr++; ot.len--; }
                    nm_len = (size_t)(ot.ptr - nm_begin);
                }
                uint32_t flags = 2;
                while (ot.len && asm_space(ot.ptr[0])) { ot.ptr++; ot.len--; }
                if (ot.len && ot.ptr[0] == ',') {
                    ot.ptr++;
                    ot.len--;
                    asm_skip_space(&ot);
                    if (ot.len && ot.ptr[0] == '"') {
                        ot.ptr++;
                        ot.len--;
                        while (ot.len && ot.ptr[0] != '"') {
                            if (ot.ptr[0] == 'w') flags |= 1;
                            else if (ot.ptr[0] == 'x') flags |= 4;
                            ot.ptr++;
                            ot.len--;
                        }
                    }
                }
                CfStr sname = cf_str(nm_begin, nm_len);
                int found = -1;
                for (unsigned i = 1; i < nstreams; i++)
                    if (streams[i].name_off &&
                        !strcmp(g_cf.str_pool + streams[i].name_off - 1, sname.ptr) &&
                        strlen(g_cf.str_pool + streams[i].name_off - 1) == sname.len)
                        found = (int)i;
                if (found < 0) {
                    if (nstreams >= sizeof(streams) / sizeof(streams[0]))
                        cf_die((int)cur_line(), "too many inline asm sections");
                    found = (int)nstreams++;
                    memset(&streams[found], 0, sizeof(streams[found]));
                    /* Template text lives in a malloc'd copy after comment
                     * stripping; intern the name into the string pool. */
                    {
                        uint32_t noff = cf_reserve_literal(sname.len + 1);
                        memcpy(g_cf.str_pool + noff, sname.ptr, sname.len);
                        g_cf.str_pool[noff + sname.len] = 0;
                        streams[found].name_off = noff + 1;
                    }
                    streams[found].flags = flags;
                } else {
                    streams[found].flags |= flags;
                }
                cur_stream = found;
                continue;
            }
            if (cf_str_eq(mnemonic, CF_STR_LIT(".popsection")) ||
                cf_str_eq(mnemonic, CF_STR_LIT(".previous")) ||
                cf_str_eq(mnemonic, CF_STR_LIT(".text"))) {
                cur_stream = 0;
                continue;
            }
            if (cf_str_eq(mnemonic, CF_STR_LIT(".data")) || cf_str_eq(mnemonic, CF_STR_LIT(".bss")))
                cf_die((int)cur_line(), "inline asm .data/.bss switching is not supported yet");
            if (cf_str_eq(mnemonic, CF_STR_LIT(".byte")) || cf_str_eq(mnemonic, CF_STR_LIT(".word")) ||
                cf_str_eq(mnemonic, CF_STR_LIT(".short")) || cf_str_eq(mnemonic, CF_STR_LIT(".hword")) ||
                cf_str_eq(mnemonic, CF_STR_LIT(".value")) || cf_str_eq(mnemonic, CF_STR_LIT(".half")) ||
                cf_str_eq(mnemonic, CF_STR_LIT(".long")) || cf_str_eq(mnemonic, CF_STR_LIT(".int")) ||
                cf_str_eq(mnemonic, CF_STR_LIT(".quad")) || cf_str_eq(mnemonic, CF_STR_LIT(".xword")) ||
                cf_str_eq(mnemonic, CF_STR_LIT(".2byte")) || cf_str_eq(mnemonic, CF_STR_LIT(".4byte")) ||
                cf_str_eq(mnemonic, CF_STR_LIT(".8byte"))) {
                unsigned width = cf_str_eq(mnemonic, CF_STR_LIT(".byte")) ? 1
                    : (cf_str_eq(mnemonic, CF_STR_LIT(".word")) || cf_str_eq(mnemonic, CF_STR_LIT(".short")) ||
                       cf_str_eq(mnemonic, CF_STR_LIT(".hword")) || cf_str_eq(mnemonic, CF_STR_LIT(".value")) ||
                       cf_str_eq(mnemonic, CF_STR_LIT(".half")) || cf_str_eq(mnemonic, CF_STR_LIT(".2byte"))) ? 2
                    : (cf_str_eq(mnemonic, CF_STR_LIT(".long")) || cf_str_eq(mnemonic, CF_STR_LIT(".int")) ||
                       cf_str_eq(mnemonic, CF_STR_LIT(".4byte"))) ? 4 : 8;
                CfStr ot = operand_text;
                for (;;) {
                    unsigned depth = 0;
                    size_t take = 0;
                    while (take < ot.len) {
                        char ch = ot.ptr[take];
                        if (ch == '"' || ch == '\'') {
                            take++;
                            while (take < ot.len && ot.ptr[take] != ch) {
                                if (ot.ptr[take] == '\\') take++;
                                take++;
                            }
                        } else if (ch == '(' || ch == '[') depth++;
                        else if (ch == ')' || ch == ']') depth--;
                        else if (ch == ',' && depth == 0) break;
                        take++;
                    }
                    CfStr one = asm_trim(cf_str(ot.ptr, take));
                    uint32_t field_off = streams[cur_stream].buf.len;
                    bool encoded = false;
                    {
                        CfStr probe = one;
                        bool neg = asm_take(&probe, CF_STR_LIT("-"));
                        uint64_t v = 0;
                        bool any = false;
                        if (asm_take(&probe, CF_STR_LIT("0x")) || asm_take(&probe, CF_STR_LIT("0X"))) {
                            while (probe.len && isxdigit((unsigned char)*probe.ptr)) {
                                char c = *probe.ptr++;
                                probe.len--;
                                v = v * 16u + (c <= '9' ? (uint64_t)(c - '0') : (uint64_t)((c | 32) - 'a' + 10));
                                any = true;
                            }
                        } else if (probe.len && asm_digit(probe)) {
                            while (probe.len && asm_digit(probe)) {
                                v = v * 10u + (uint64_t)(*probe.ptr++ - '0');
                                probe.len--;
                                any = true;
                            }
                        }
                        asm_skip_space(&probe);
                        if (any && !probe.len) {
                            if (neg) v = (uint64_t)(-(int64_t)v);
                            uint8_t tmp[8];
                            for (unsigned b = 0; b < width; b++) tmp[b] = (uint8_t)(v >> (8 * b));
                            ASMBUF_PUT(&streams[cur_stream].buf, tmp, width);
                            encoded = true;
                        }
                    }
                    if (!encoded) {
                        X86AsmArg darg;
                        uint8_t dsize = width == 1 ? 1 : width == 2 ? 2 : width == 4 ? 0 : 3;
                        CfStr one_copy = one;
                        /* Symbolic %c expressions: `%c0 + %c1 - .`, `%c0 - .`,
                         * `%c0` where %c0 resolves to a core/global/extern
                         * symbol and the other terms are constants/dot. */
                        bool sym_done = false;
                        {
                            CfStr t = asm_trim(asm_strip_wrapping_parens(one));
                            int64_t val = 0;
                            int sign = 1;
                            bool dot_minus = false, have_sym = false, bad = false, used_c = false;
                            uint8_t sym_kind = 0;
                            uint32_t sym_id = 0;
                            while (!bad && t.len) {
                                t = asm_trim(t);
                                if (!t.len) break;
                                if (t.ptr[0] == '%' && t.len >= 2 &&
                                    (t.ptr[1] == 'c' || t.ptr[1] == 'x')) {
                                    used_c = true;
                                    CfStr rest = cf_str(t.ptr + 2, t.len - 2);
                                    int idx = -1;
                                    if (rest.len && rest.ptr[0] == '[') {
                                        const char *endb = memchr(rest.ptr + 1, ']', rest.len - 1);
                                        if (!endb) { bad = true; break; }
                                        idx = x86_asm_find_operand(ops, count, -1,
                                                                   cf_str_between(rest.ptr + 1, endb));
                                        rest = cf_str(endb + 1, (size_t)(rest.ptr + rest.len - endb - 1));
                                    } else if (rest.len && asm_digit(rest)) {
                                        unsigned id = 0;
                                        while (rest.len && asm_digit(rest)) {
                                            id = id * 10u + (unsigned)(*rest.ptr++ - '0');
                                            rest.len--;
                                        }
                                        idx = (int)id;
                                    } else { bad = true; break; }
                                    if (idx < 0 || (unsigned)idx >= count) { bad = true; break; }
                                    const Node *nd = ops[idx].wire != WIRE_NONE
                                        ? &g_cf.nodes[ops[idx].wire] : NULL;
                                    while (nd && nd->op == OP_FFLOP_RD) {
                                        const Node *def = NULL;
                                        for (uint32_t wi = ops[idx].wire; wi-- > 0;) {
                                            if (g_cf.nodes[wi].op == OP_FFLOP_WR &&
                                                g_cf.nodes[wi].imm == nd->imm) {
                                                if (g_cf.nodes[wi].in0 != WIRE_NONE)
                                                    def = &g_cf.nodes[g_cf.nodes[wi].in0];
                                                break;
                                            }
                                        }
                                        if (!def) break;
                                        nd = def;
                                    }
                                    if (!nd) { bad = true; break; }
                                    int64_t cval;
                                    if (nd->op == OP_CONST) {
                                        val += sign * g_cf.consts[nd->imm];
                                    } else if (nd->op != OP_CORE_ADDR && nd->op != OP_GLOB_ADDR &&
                                               asm_wire_const_eval(ops[idx].wire, &cval, 0)) {
                                        val += sign * cval;
                                    } else if (nd->op == OP_CORE_ADDR && sign > 0 && !have_sym) {
                                        have_sym = true;
                                        sym_kind = nd->aux ? CF_ASMSEC_SYM_EXTERN : CF_ASMSEC_SYM_CORE;
                                        sym_id = (uint32_t)nd->imm;
                                    } else if (nd->op == OP_STR_ADDR && sign > 0 && !have_sym) {
                                        have_sym = true;
                                        sym_kind = CF_ASMSEC_SYM_STRING;
                                        sym_id = (uint32_t)nd->imm;
                                    } else if (nd->op == OP_GLOB_ADDR && sign > 0 && !have_sym) {
                                        int gi = -1;
                                        for (uint32_t gi2 = 0; gi2 < g_cf.global_count; gi2++)
                                            if ((int32_t)g_cf.globals[gi2].data_off == nd->imm) { gi = (int)gi2; break; }
                                        if (gi < 0) { bad = true; break; }
                                        have_sym = true;
                                        sym_kind = CF_ASMSEC_SYM_GLOBAL;
                                        sym_id = (uint32_t)gi;
                                    } else if (sign > 0 && !have_sym) {
                                        /* Runtime value (e.g. a parameter of a
                                         * not-yet-inlined always_inline helper):
                                         * defer; the writer/emitter rejects it
                                         * loudly if the chunk is ever emitted,
                                         * and pruned unused bodies never are. */
                                        have_sym = true;
                                        sym_kind = CF_ASMSEC_SYM_PARAM;
                                        sym_id = 0;
                                    } else if (sym_kind == CF_ASMSEC_SYM_PARAM) {
                                        /* Further runtime terms in a deferred
                                         * entry (`%c0 + %c1 - .`): ignore. */
                                    } else { bad = true; break; }
                                    t = rest;
                                } else if (asm_digit(t)) {
                                    uint64_t vv = 0;
                                    bool hex = t.len > 2 && t.ptr[0] == '0' &&
                                               (t.ptr[1] == 'x' || t.ptr[1] == 'X');
                                    if (hex) {
                                        t.ptr += 2; t.len -= 2;
                                        while (t.len && isxdigit((unsigned char)*t.ptr)) {
                                            char c = *t.ptr++;
                                            t.len--;
                                            vv = vv * 16u + (c <= '9' ? (uint64_t)(c - '0')
                                                                       : (uint64_t)((c | 32) - 'a' + 10));
                                        }
                                    } else {
                                        while (t.len && asm_digit(t)) {
                                            vv = vv * 10u + (uint64_t)(*t.ptr++ - '0');
                                            t.len--;
                                        }
                                    }
                                    while (t.len && (*t.ptr == 'u' || *t.ptr == 'U' ||
                                                     *t.ptr == 'l' || *t.ptr == 'L')) { t.ptr++; t.len--; }
                                    val += sign * (int64_t)vv;
                                } else if (t.ptr[0] == '.') {
                                    if (sign < 0 && !dot_minus) { dot_minus = true; t.ptr++; t.len--; }
                                    else { bad = true; break; }
                                } else { bad = true; break; }
                                t = asm_trim(t);
                                if (!t.len) break;
                                if (t.ptr[0] == '+' || t.ptr[0] == '-') {
                                    sign = t.ptr[0] == '-' ? -1 : 1;
                                    t.ptr++; t.len--;
                                } else { bad = true; break; }
                            }
                            if (!bad && !have_sym && used_c) {
                                /* Pure-constant %c expression: plain field. */
                                sym_done = true;
                                if (dot_minus) val -= (int64_t)field_off;
                                uint8_t tmpv[8];
                                for (unsigned b = 0; b < width; b++)
                                    tmpv[b] = (uint8_t)(val >> (8 * b));
                                ASMBUF_PUT(&streams[cur_stream].buf, tmpv, width);
                            }
                            if (!bad && have_sym && (width >= 4 || sym_kind == CF_ASMSEC_SYM_PARAM)) {
                                sym_done = true;
                                uint8_t tmp[8] = {0};
                                ASMBUF_PUT(&streams[cur_stream].buf, tmp, width);
                                TmpReloc tr;
                                memset(&tr, 0, sizeof(tr));
                                tr.off = field_off;
                                tr.type = sym_kind == CF_ASMSEC_SYM_STRING
                                    ? (dot_minus ? (width == 8 ? CF_ASMSEC_PC64_STRING : CF_ASMSEC_PC32_STRING)
                                                 : width == 8 ? CF_ASMSEC_ABS64_STRING : CF_ASMSEC_ABS32_STRING)
                                    : dot_minus
                                    ? (width == 8 ? CF_ASMSEC_PC64_SYM : CF_ASMSEC_PC32_SYM)
                                    : width == 8 ? CF_ASMSEC_ABS64_SYM : CF_ASMSEC_ABS32_SYM;
                                tr.sym_kind = sym_kind;
                                tr.sym_id = sym_id;
                                tr.target_stream = -2;
                                tr.addend = val;
                                STREAM_RELOC(&streams[cur_stream], tr);
                            }
                        }
                        if (!sym_done && x86_asm_operand(&one_copy, ops, count, dsize, true, &darg)) {
                            if (darg.kind == X86A_IMM) {
                                uint8_t tmp[8];
                                for (unsigned b = 0; b < width; b++) tmp[b] = (uint8_t)(darg.imm64 >> (8 * b));
                                ASMBUF_PUT(&streams[cur_stream].buf, tmp, width);
                            } else if (darg.kind == X86A_IRLABEL) {
                                /* `%l[x]`, `%l[x] - .`, `%l[x] + imm` forms. */
                                bool pc = false;
                                int64_t add = 0;
                                CfStr rem = asm_trim(one_copy);
                                while (rem.len) {
                                    if (rem.ptr[0] == '-' || rem.ptr[0] == '+') {
                                        CfStr after = asm_trim(cf_str(rem.ptr + 1, rem.len - 1));
                                        if (after.len && after.ptr[0] == '.') {
                                            if (rem.ptr[0] == '-') pc = true;
                                            rem = cf_str(after.ptr + 1, after.len - 1);
                                            rem = asm_trim(rem);
                                            continue;
                                        }
                                    }
                                    if (rem.ptr[0] == '.') { pc = true; rem.len--; }
                                    else if (rem.ptr[0] == '+' || rem.ptr[0] == '-') {
                                        bool neg2 = rem.ptr[0] == '-';
                                        rem.ptr++; rem.len--;
                                        rem = asm_trim(rem);
                                        uint64_t vv = 0; bool any2 = false;
                                        while (rem.len && asm_digit(rem)) {
                                            vv = vv * 10u + (uint64_t)(*rem.ptr++ - '0');
                                            rem.len--; any2 = true;
                                        }
                                        if (!any2) cf_die((int)cur_line(), "unsupported operand '%.*s' in asm data directive", CF_STR_FMT(one));
                                        add += neg2 ? -(int64_t)vv : (int64_t)vv;
                                    } else break;
                                    rem = asm_trim(rem);
                                }
                                if (rem.len)
                                    cf_die((int)cur_line(), "unsupported operand '%.*s' in asm data directive", CF_STR_FMT(one));
                                if (!pc && width < 4)
                                    cf_die((int)cur_line(), "asm label operand too wide for directive '%.*s'", CF_STR_FMT(one));
                                uint8_t tmp[8] = {0};
                                ASMBUF_PUT(&streams[cur_stream].buf, tmp, width);
                                TmpReloc tr;
                                memset(&tr, 0, sizeof(tr));
                                tr.off = field_off;
                                tr.type = pc ? (width == 8 ? CF_ASMSEC_PC64_IRLABEL : CF_ASMSEC_PC32_IRLABEL)
                                             : width == 8 ? CF_ASMSEC_ABS64_IRLABEL : CF_ASMSEC_ABS32_IRLABEL;
                                tr.sym_kind = CF_ASMSEC_SYM_IRLABEL;
                                tr.sym_id = (uint32_t)darg.imm;
                                tr.target_stream = -2;
                                tr.addend = add;
                                STREAM_RELOC(&streams[cur_stream], tr);
                            } else if (darg.kind == X86A_LABEL && darg.sym.len) {
                                uint8_t tmp[8] = {0};
                                ASMBUF_PUT(&streams[cur_stream].buf, tmp, width);
                                if (npendref >= sizeof(pendrefs) / sizeof(pendrefs[0]))
                                    cf_die((int)cur_line(), "too many inline asm label references");
                                memset(&pendrefs[npendref], 0, sizeof(pendrefs[npendref]));
                                pendrefs[npendref].stream = cur_stream;
                                pendrefs[npendref].field_off = field_off;
                                pendrefs[npendref].number = -1;
                                pendrefs[npendref].name = darg.sym;
                                pendrefs[npendref].dir = 0;
                                pendrefs[npendref].seq = occ_seq;
                                pendrefs[npendref].extra = (int64_t)width;
                                pendrefs[npendref].is_branch = 0;
                                pendrefs[npendref].number2 = -1;
                                pendrefs[npendref].name2 = (CfStr){0};
                                pendrefs[npendref].dir2 = 0;
                                pendrefs[npendref].ladd2 = darg.imm;
                                pendrefs[npendref].width = (int)width;
                                npendref++;
                            } else if (darg.kind == X86A_LABEL) {
                                uint8_t tmp[8] = {0};
                                ASMBUF_PUT(&streams[cur_stream].buf, tmp, width);
                                if (npendref >= sizeof(pendrefs) / sizeof(pendrefs[0]))
                                    cf_die((int)cur_line(), "too many inline asm label references");
                                memset(&pendrefs[npendref], 0, sizeof(pendrefs[npendref]));
                                pendrefs[npendref].stream = cur_stream;
                                pendrefs[npendref].field_off = field_off;
                                pendrefs[npendref].number = (int)darg.imm64;
                                pendrefs[npendref].name = darg.sym;
                                pendrefs[npendref].dir = darg.imm;
                                pendrefs[npendref].seq = occ_seq;
                                pendrefs[npendref].extra = (int64_t)width;
                                pendrefs[npendref].is_branch = 0;
                                npendref++;
                            } else {
                                cf_die((int)cur_line(), "unsupported operand in asm data directive");
                            }
                        } else if (!sym_done) {
                            /* LABEL[-.] / LABEL+off forms. */
                            CfStr e = one;
                            bool minus_dot = false;
                            e = asm_strip_wrapping_parens(e);
                            {
                                while (e.len && asm_space(e.ptr[e.len - 1])) e.len--;
                                if (e.len && e.ptr[e.len - 1] == '.') {
                                    CfStr probe = e;
                                    probe.len--;
                                    while (probe.len && asm_space(probe.ptr[probe.len - 1])) probe.len--;
                                    if (probe.len && probe.ptr[probe.len - 1] == '-') {
                                        minus_dot = true;
                                        e = probe;
                                        e.len--;
                                        e = asm_trim(e);
                                        e = asm_strip_wrapping_parens(e);
                                    }
                                }
                            }
                            bool ir_done = false;
                            {
                                CfStr ec = e;
                                X86AsmArg iarg;
                                if (x86_asm_operand(&ec, ops, count, 0, true, &iarg) &&
                                    iarg.kind == X86A_IRLABEL) {
                                    int64_t add = 0;
                                    CfStr rem = asm_trim(ec);
                                    bool bad = false;
                                    while (!bad && rem.len &&
                                           (rem.ptr[0] == '+' || rem.ptr[0] == '-')) {
                                        bool neg2 = rem.ptr[0] == '-';
                                        rem = asm_trim(cf_str(rem.ptr + 1, rem.len - 1));
                                        uint64_t vv = 0;
                                        bool any2 = false;
                                        while (rem.len && asm_digit(rem)) {
                                            vv = vv * 10u + (uint64_t)(*rem.ptr++ - '0');
                                            rem.len--;
                                            any2 = true;
                                        }
                                        if (!any2) bad = true;
                                        else add += neg2 ? -(int64_t)vv : (int64_t)vv;
                                        rem = asm_trim(rem);
                                    }
                                    if (!bad && !rem.len) {
                                        ir_done = true;
                                        uint8_t tmp[8] = {0};
                                        ASMBUF_PUT(&streams[cur_stream].buf, tmp, width);
                                        TmpReloc tr;
                                        memset(&tr, 0, sizeof(tr));
                                        tr.off = field_off;
                                        tr.type = minus_dot
                                            ? (width == 8 ? CF_ASMSEC_PC64_IRLABEL : CF_ASMSEC_PC32_IRLABEL)
                                            : width == 8 ? CF_ASMSEC_ABS64_IRLABEL : CF_ASMSEC_ABS32_IRLABEL;
                                        tr.sym_kind = CF_ASMSEC_SYM_IRLABEL;
                                        tr.sym_id = (uint32_t)iarg.imm;
                                        tr.target_stream = -2;
                                        tr.addend = add;
                                        STREAM_RELOC(&streams[cur_stream], tr);
                                    }
                                }
                            }
                            AsmLabelExpr le;
                            if (!ir_done && (!asm_parse_label_expr(e, &le) ||
                                (le.number < 0 && !le.name.len))) {
                                /* Integer arithmetic (`.4byte (4*32+23)`):
                                 * evaluate with the .skip expression parser. */
                                char *ebuf = malloc(one.len + 1);
                                if (!ebuf) cf_die((int)cur_line(), "out of memory");
                                memcpy(ebuf, one.ptr, one.len);
                                ebuf[one.len] = 0;
                                int64_t v = asm_pad_eval(ebuf, occs, nocc, occ_seq,
                                                         cur_stream, field_off, ops, count);
                                free(ebuf);
                                uint8_t tmpv[8];
                                for (unsigned b = 0; b < width; b++)
                                    tmpv[b] = (uint8_t)(v >> (8 * b));
                                ASMBUF_PUT(&streams[cur_stream].buf, tmpv, width);
                            } else if (!ir_done) {
                            uint8_t tmp[8] = {0};
                            ASMBUF_PUT(&streams[cur_stream].buf, tmp, width);
                            if (npendref >= sizeof(pendrefs) / sizeof(pendrefs[0]))
                                cf_die((int)cur_line(), "too many inline asm label references");
                            memset(&pendrefs[npendref], 0, sizeof(pendrefs[npendref]));
                            pendrefs[npendref].stream = cur_stream;
                            pendrefs[npendref].field_off = field_off;
                            pendrefs[npendref].number = le.number;
                            pendrefs[npendref].name = le.name;
                            pendrefs[npendref].dir = minus_dot ? (le.dir ? le.dir : -1) : le.dir;
                            pendrefs[npendref].seq = occ_seq;
                            pendrefs[npendref].extra = le.is_diff ? le.diff_op : minus_dot ? -1 : (int64_t)width;
                            pendrefs[npendref].is_branch = 0;
                            pendrefs[npendref].number2 = le.number2;
                            pendrefs[npendref].name2 = le.name2;
                            pendrefs[npendref].dir2 = le.dir2;
                            pendrefs[npendref].ladd2 = le.is_diff ? le.ladd2 : le.ladd;
                            pendrefs[npendref].width = (int)width;
                            npendref++;
                            }
                        }
                    }
                    ot.ptr += take;
                    ot.len -= take;
                    if (!ot.len) break;
                    ot.ptr++;
                    ot.len--;
                }
                continue;
            }
            if (cf_str_eq(mnemonic, CF_STR_LIT(".asciz")) || cf_str_eq(mnemonic, CF_STR_LIT(".string")) ||
                cf_str_eq(mnemonic, CF_STR_LIT(".ascii"))) {
                bool nul = !cf_str_eq(mnemonic, CF_STR_LIT(".ascii"));
                CfStr ot = operand_text;
                for (;;) {
                    asm_skip_space(&ot);
                    if (!ot.len || ot.ptr[0] != '"')
                        cf_die((int)cur_line(), "expected string in asm string directive");
                    ot.ptr++;
                    ot.len--;
                    while (ot.len && ot.ptr[0] != '"') {
                        char ch = ot.ptr[0];
                        if (ch == '\\' && ot.len > 1) {
                            ot.ptr++;
                            ot.len--;
                            ch = ot.ptr[0];
                            if (ch == 'n') ch = '\n';
                            else if (ch == 't') ch = '\t';
                            else if (ch == 'r') ch = '\r';
                            else if (ch == '0') ch = '\0';
                            else if (ch == 'x') {
                                unsigned v = 0;
                                ot.ptr++;
                                ot.len--;
                                while (ot.len && isxdigit((unsigned char)ot.ptr[0])) {
                                    char h = ot.ptr[0];
                                    v = v * 16u + (h <= '9' ? (unsigned)(h - '0') : (unsigned)((h | 32) - 'a' + 10));
                                    ot.ptr++;
                                    ot.len--;
                                }
                                uint8_t vb = (uint8_t)v;
                                ASMBUF_PUT(&streams[cur_stream].buf, &vb, 1);
                                continue;
                            }
                        }
                        ASMBUF_PUT(&streams[cur_stream].buf, &ch, 1);
                        ot.ptr++;
                        ot.len--;
                    }
                    if (ot.len) { ot.ptr++; ot.len--; }
                    asm_skip_space(&ot);
                    if (!ot.len || ot.ptr[0] != ',') break;
                    ot.ptr++;
                    ot.len--;
                }
                if (nul) { uint8_t z = 0; ASMBUF_PUT(&streams[cur_stream].buf, &z, 1); }
                continue;
            }
            if (cf_str_eq(mnemonic, CF_STR_LIT(".org")) || cf_str_eq(mnemonic, CF_STR_LIT(".skip")) ||
                cf_str_eq(mnemonic, CF_STR_LIT(".space"))) {
                bool is_org = cf_str_eq(mnemonic, CF_STR_LIT(".org"));
                if (npendpad >= sizeof(pendpads) / sizeof(pendpads[0]))
                    cf_die((int)cur_line(), "too many asm .skip/.org directives");
                CfStr ot = operand_text;
                unsigned depth = 0;
                size_t expr_len = ot.len;
                uint8_t fill = is_org ? 0 : 0x90;
                for (size_t i = 0; i < ot.len; i++) {
                    char ch = ot.ptr[i];
                    if (ch == '(') depth++;
                    else if (ch == ')') depth--;
                    else if (ch == ',' && depth == 0) { expr_len = i; break; }
                }
                if (!is_org && expr_len < ot.len) {
                    CfStr fv = asm_trim(cf_str(ot.ptr + expr_len + 1, ot.len - expr_len - 1));
                    if (fv.len && fv.ptr[0] == '%') {
                        X86AsmArg darg;
                        CfStr fc = fv;
                        if (x86_asm_operand(&fc, ops, count, 0, true, &darg) && darg.kind == X86A_IMM)
                            fill = (uint8_t)darg.imm64;
                    } else if (fv.len) {
                        fill = (uint8_t)strtol(fv.ptr, NULL, 0);
                    }
                }
                AsmPendPad *pp = &pendpads[npendpad++];
                pp->stream = cur_stream;
                pp->insert_off = streams[cur_stream].buf.len;
                pp->kind = is_org ? 1 : 0;
                pp->fill = is_org ? 0 : fill;
                pp->seq = occ_seq;
                pp->expr = malloc(expr_len + 1);
                if (!pp->expr) cf_die((int)cur_line(), "out of memory");
                memcpy(pp->expr, ot.ptr, expr_len);
                pp->expr[expr_len] = '\0';
                continue;
            }
            if (cf_str_eq(mnemonic, CF_STR_LIT(".align")) || cf_str_eq(mnemonic, CF_STR_LIT(".p2align")) ||
                cf_str_eq(mnemonic, CF_STR_LIT(".balign"))) {
                bool p2 = !cf_str_eq(mnemonic, CF_STR_LIT(".align"));
                long boundary = strtol(operand_text.ptr, NULL, 0);
                if (boundary <= 0 || boundary > (1 << 20))
                    cf_die((int)cur_line(), "unsupported asm alignment directive");
                if (p2) boundary = 1L << boundary;
                uint32_t cur = streams[cur_stream].buf.len;
                uint32_t pad = (uint32_t)((boundary - (cur % (uint32_t)boundary)) % boundary);
                uint8_t fill = cur_stream == 0 ? 0x90 : 0;
                while (pad--) ASMBUF_PUT(&streams[cur_stream].buf, &fill, 1);
                continue;
            }
            if (cf_str_eq(mnemonic, CF_STR_LIT(".rept")) || cf_str_eq(mnemonic, CF_STR_LIT(".endr")) ||
                cf_str_eq(mnemonic, CF_STR_LIT(".code32")) || cf_str_eq(mnemonic, CF_STR_LIT(".code64")))
                continue;
            if (cf_str_eq(mnemonic, CF_STR_LIT(".fill"))) {
                long vals[3] = {0, 1, 0};
                CfStr ot = operand_text;
                for (int vi = 0; vi < 3 && ot.len; vi++) {
                    asm_skip_space(&ot);
                    unsigned depth = 0;
                    size_t take = 0;
                    while (take < ot.len) {
                        char ch = ot.ptr[take];
                        if (ch == '(') depth++;
                        else if (ch == ')') depth--;
                        else if (ch == ',' && depth == 0) break;
                        take++;
                    }
                    CfStr one = asm_trim(cf_str(ot.ptr, take));
                    {
                        X86AsmArg darg;
                        CfStr oc = one;
                        if (one.len && one.ptr[0] == '%' &&
                            x86_asm_operand(&oc, ops, count, 0, true, &darg) && darg.kind == X86A_IMM)
                            vals[vi] = (long)darg.imm64;
                        else if (one.len)
                            vals[vi] = strtol(one.ptr, NULL, 0);
                    }
                    ot.ptr += take;
                    ot.len -= take;
                    if (ot.len) { ot.ptr++; ot.len--; }
                }
                if (vals[0] < 0 || vals[0] > 65536 || vals[1] < 1 || vals[1] > 8)
                    cf_die((int)cur_line(), "unsupported asm .fill directive");
                for (long r = 0; r < vals[0]; r++)
                    for (long b = 0; b < vals[1]; b++) {
                        uint8_t vb = (uint8_t)(vals[2] >> (8 * b));
                        ASMBUF_PUT(&streams[cur_stream].buf, &vb, 1);
                    }
                continue;
            }
            cf_die((int)cur_line(), "unsupported inline assembly directive '%.*s'", CF_STR_FMT(mnemonic));
        }

        uint8_t seg_prefix = cf_str_eq(mnemonic, CF_STR_LIT("cs")) ? 0x2E
            : cf_str_eq(mnemonic, CF_STR_LIT("ss")) ? 0x36
            : cf_str_eq(mnemonic, CF_STR_LIT("ds")) ? 0x3E
            : cf_str_eq(mnemonic, CF_STR_LIT("es")) ? 0x26
            : cf_str_eq(mnemonic, CF_STR_LIT("fs")) ? 0x64
            : cf_str_eq(mnemonic, CF_STR_LIT("gs")) ? 0x65 : 0;
        /* rep/repe/repz = F3, repne/repnz = F2 (GAS aliases) */
        bool rep_prefix = cf_str_eq(mnemonic, CF_STR_LIT("rep")) ||
                          cf_str_eq(mnemonic, CF_STR_LIT("repe")) ||
                          cf_str_eq(mnemonic, CF_STR_LIT("repz")) ||
                          cf_str_eq(mnemonic, CF_STR_LIT("repne")) ||
                          cf_str_eq(mnemonic, CF_STR_LIT("repnz"));
        if (rep_prefix || cf_str_eq(mnemonic, CF_STR_LIT("lock")) || seg_prefix) {
            uint8_t prefix = seg_prefix ? seg_prefix
                : (cf_str_eq(mnemonic, CF_STR_LIT("repne")) ||
                   cf_str_eq(mnemonic, CF_STR_LIT("repnz"))) ? 0xF2
                : rep_prefix ? 0xF3 : 0xF0;
            if (!asm_trim(operand_text).len) {
                /* Semicolon form (`rep; bsf ...`): the prefix belongs to
                 * the next statement's instruction. */
                pending_prefix = prefix;
                continue;
            }
            ASMBUF_PUT(&streams[cur_stream].buf, &prefix, 1);
            statement = asm_trim(operand_text);
            len = 0;
            while (len < statement.len && !asm_space(statement.ptr[len])) len++;
            mnemonic = cf_str(statement.ptr, len);
            operand_text = cf_str(statement.ptr + len, statement.len - len);
            asm_skip_space(&operand_text);
        }

        uint8_t size = x86_asm_size(mnemonic);
        X86AsmArg args[4];
        unsigned nargs = 0;
        CfStr ot = operand_text;
        while (ot.len) {
            if (nargs == 4) cf_die((int)cur_line(), "too many operands in one x86-64 assembly instruction");
            unsigned depth = 0;
            size_t take = 0;
            while (take < ot.len) {
                char ch = ot.ptr[take];
                if (ch == '(') depth++;
                else if (ch == ')') depth--;
                else if (ch == ',' && depth == 0) break;
                take++;
            }
            CfStr one = asm_trim(cf_str(ot.ptr, take));
            if (!x86_asm_operand(&one, ops, count, size, true, &args[nargs]))
                cf_die((int)cur_line(), "unsupported x86-64 assembly operand '%.*s'", CF_STR_FMT(one));
            nargs++;
            ot.ptr += take;
            ot.len -= take;
            if (ot.len) { ot.ptr++; ot.len--; }
        }

        X86AsmInsn insn;
        if (pending_prefix) {
            ASMBUF_PUT(&streams[cur_stream].buf, &pending_prefix, 1);
            pending_prefix = 0;
        }
        uint32_t insn_off = streams[cur_stream].buf.len;
        if (!cf_x64_asm_encode(mnemonic, args, nargs, &insn))
            cf_die((int)cur_line(), "unsupported inline assembly instruction '%.*s' (x86-64)", CF_STR_FMT(statement));
        ASMBUF_PUT(&streams[cur_stream].buf, insn.bytes, insn.len);
        for (unsigned ai = 0; ai < nargs; ai++) {
            X86AsmArg *a = &args[ai];
            if (a->kind == X86A_IRLABEL) {
                TmpReloc tr;
                memset(&tr, 0, sizeof(tr));
                tr.off = insn_off + insn.len - 4;
                tr.type = CF_ASMSEC_PC32_IRBRANCH;
                tr.sym_kind = CF_ASMSEC_SYM_IRLABEL;
                tr.sym_id = (uint32_t)a->imm;
                tr.target_stream = -2;
                STREAM_RELOC(&streams[cur_stream], tr);
            } else if (a->kind == X86A_LABEL && a->sym.len) {
                /* Named label: pendref resolves template-locally when a
                 * matching label exists, else an external symbol. */
                if (npendref >= sizeof(pendrefs) / sizeof(pendrefs[0]))
                    cf_die((int)cur_line(), "too many inline asm label references");
                memset(&pendrefs[npendref], 0, sizeof(pendrefs[npendref]));
                pendrefs[npendref].stream = cur_stream;
                pendrefs[npendref].field_off = insn_off + insn.len - 4;
                pendrefs[npendref].number = -1;
                pendrefs[npendref].name = a->sym;
                pendrefs[npendref].dir = 0;
                pendrefs[npendref].seq = occ_seq;
                pendrefs[npendref].extra = -9;
                pendrefs[npendref].is_branch = 1;
                pendrefs[npendref].number2 = -1;
                pendrefs[npendref].name2 = (CfStr){0};
                pendrefs[npendref].dir2 = 0;
                pendrefs[npendref].ladd2 = a->imm;
                pendrefs[npendref].width = 4;
                npendref++;
            } else if (a->kind == X86A_LABEL) {
                if (npendref >= sizeof(pendrefs) / sizeof(pendrefs[0]))
                    cf_die((int)cur_line(), "too many inline asm label references");
                memset(&pendrefs[npendref], 0, sizeof(pendrefs[npendref]));
                pendrefs[npendref].stream = cur_stream;
                pendrefs[npendref].field_off = insn_off + insn.len - 4;
                pendrefs[npendref].number = (int)a->imm64;
                pendrefs[npendref].name = a->sym;
                pendrefs[npendref].dir = a->imm;
                pendrefs[npendref].seq = occ_seq;
                /* $1f-style absolute imm32 (abs_disp) is not a branch
                 * displacement: resolve as ABS32S_LABEL (sentinel 32,
                 * R_X86_64_32S like GAS imm32), not PC32. */
                pendrefs[npendref].extra = a->abs_disp ? 32 : -9;
                pendrefs[npendref].is_branch = a->abs_disp ? 0 : 1;
                npendref++;
            } else if (a->kind == X86A_MEM && a->rip_rel && a->sym.len) {
                TmpReloc tr;
                memset(&tr, 0, sizeof(tr));
                tr.off = insn_off + insn.len - 4;
                tr.type = CF_ASMSEC_PC32_SYM;
                tr.sym_kind = 0xFF;
                tr.sym_id = asm_intern_sym(a->sym);
                tr.target_stream = -2;
                /* RIP-relative disp32 is relative to the end of the field. */
                tr.addend = a->imm - 4;
                STREAM_RELOC(&streams[cur_stream], tr);
            }
        }
    }

    /* Resolve .skip/.org padding in (stream, offset) order. */
    for (;;) {
        int best = -1;
        for (unsigned i = 0; i < npendpad; i++) {
            if (pendpads[i].stream < 0) continue;
            if (best < 0 || pendpads[i].stream < pendpads[best].stream ||
                (pendpads[i].stream == pendpads[best].stream &&
                 pendpads[i].insert_off < pendpads[best].insert_off))
                best = (int)i;
        }
        if (best < 0) break;
        AsmPendPad *pp = &pendpads[best];
        bool pad_saw_label = false;
        int64_t value = asm_pad_eval_ex(pp->expr, occs, nocc, pp->seq, pp->stream,
                                        pp->insert_off, ops, count, &pad_saw_label);
        uint32_t count_pad;
        if (pp->kind == 1) {
            if (value < (int64_t)pp->insert_off)
                cf_die((int)cur_line(), "asm .org moves backward");
            count_pad = (uint32_t)(value - pp->insert_off);
        } else {
            /* GAS relaxation of the ALTERNATIVE padding pattern evaluates
             * the symbolic expression negative and emits the corresponding
             * positive fill (rlen-slen). Absolute negative counts still
             * die: GAS warns and ignores those, which we do not emulate. */
            if (value < 0 && pad_saw_label) value = -value;
            if (value < 0 || value > (1 << 20))
                cf_die((int)cur_line(), "asm .skip count out of range");
            count_pad = (uint32_t)value;
        }
        if (count_pad) {
            AsmStream *s = &streams[pp->stream];
            if (s->buf.len + count_pad > s->buf.cap) {
                uint32_t nc = s->buf.cap ? s->buf.cap * 2 : 64;
                while (nc < s->buf.len + count_pad) nc *= 2;
                s->buf.data = realloc(s->buf.data, nc);
                if (!s->buf.data) cf_die((int)cur_line(), "out of memory");
                s->buf.cap = nc;
            }
            memmove(s->buf.data + pp->insert_off + count_pad,
                    s->buf.data + pp->insert_off,
                    s->buf.len - pp->insert_off);
            memset(s->buf.data + pp->insert_off, pp->fill, count_pad);
            s->buf.len += count_pad;
            for (unsigned i = 0; i < nocc; i++)
                if (occs[i].stream == pp->stream &&
                    (occs[i].off > pp->insert_off ||
                     (occs[i].off == pp->insert_off && occs[i].seq > pp->seq)))
                    occs[i].off += count_pad;
            for (unsigned i = 0; i < s->nreloc; i++)
                if (s->relocs[i].off >= pp->insert_off) s->relocs[i].off += count_pad;
            for (unsigned i = 0; i < npendref; i++)
                if (pendrefs[i].stream == pp->stream && pendrefs[i].field_off >= pp->insert_off)
                    pendrefs[i].field_off += count_pad;
            for (unsigned i = 0; i < npendpad; i++)
                if (i != (unsigned)best && pendpads[i].stream == pp->stream &&
                    pendpads[i].insert_off >= pp->insert_off)
                    pendpads[i].insert_off += count_pad;
        }
        free(pp->expr);
        pp->stream = -1;
    }

    /* Resolve pending label references. */
    for (unsigned i = 0; i < npendref; i++) {
        AsmPendRef *pr = &pendrefs[i];
        if (pr->extra == -2 || pr->extra == -3) {
            /* Label difference: patch the value into the data bytes. */
            int sa = -1, sb = -1;
            uint32_t oa = 0, ob = 0;
            RESOLVE_OCC(pr->number, pr->name, pr->dir, pr->seq, &sa, &oa);
            RESOLVE_OCC(pr->number2, pr->name2, pr->dir2, pr->seq, &sb, &ob);
            if (sa != sb)
                cf_die((int)cur_line(), "asm label difference crosses sections");
            int64_t v = pr->extra == -2 ? (int64_t)oa - (int64_t)ob : (int64_t)oa + (int64_t)ob;
            v += pr->ladd2;
            uint8_t *base = streams[pr->stream].buf.data + pr->field_off;
            for (int b = 0; b < pr->width; b++) base[b] = (uint8_t)(v >> (8 * b));
            continue;
        }
        if (pr->number < 0) {
            bool has_occ = false;
            for (unsigned oi = 0; oi < nocc; oi++)
                if (occs[oi].name.len && cf_str_eq(occs[oi].name, pr->name)) { has_occ = true; break; }
            if (!has_occ) {
                TmpReloc tr;
                memset(&tr, 0, sizeof(tr));
                tr.off = pr->field_off;
                tr.type = pr->is_branch ? CF_ASMSEC_PC32_SYM
                                        : pr->extra == 8 ? CF_ASMSEC_ABS64_SYM : CF_ASMSEC_ABS32_SYM;
                tr.sym_kind = 0xFF;
                tr.sym_id = asm_intern_sym(pr->name);
                tr.target_stream = -2;
                /* Branch disp32 is relative to the end of the field. */
                tr.addend = pr->ladd2 - (pr->is_branch ? 4 : 0);
                STREAM_RELOC(&streams[pr->stream], tr);
                continue;
            }
        }
        int tstream = -1;
        uint32_t toff = 0;
        RESOLVE_OCC(pr->number, pr->name, pr->dir, pr->seq, &tstream, &toff);
        if (pr->is_branch && tstream == pr->stream) {
            /* Same-stream branch: patch disp32 directly. */
            int32_t disp32 = (int32_t)toff - (int32_t)(pr->field_off + 4);
            uint8_t *base = streams[pr->stream].buf.data + pr->field_off;
            memcpy(base, &disp32, 4);
            continue;
        }
        TmpReloc tr;
        memset(&tr, 0, sizeof(tr));
        tr.off = pr->field_off;
        tr.target_stream = tstream;
        tr.target_off = toff;
        tr.addend = pr->ladd2;
        if (pr->is_branch) {
            /* A branch displacement is relative to the end of the 4-byte
             * field, so its PC32 addend needs the -4 that PC32_BRANCH
             * applies in the writer (PC32_LABEL is for data references
             * like `.long label - .`, which must not subtract it). */
            tr.type = CF_ASMSEC_PC32_BRANCH;
        } else if (pr->extra == -1) {
            tr.type = CF_ASMSEC_PC32_LABEL;
        } else {
            tr.type = pr->extra == 8 ? CF_ASMSEC_ABS64_LABEL
                    : pr->extra == 32 ? CF_ASMSEC_ABS32S_LABEL : CF_ASMSEC_ABS32_LABEL;
        }
        STREAM_RELOC(&streams[pr->stream], tr);
    }

    uint32_t segments_reloc_base = g_cf.asmsec_reloc_count;
    /* Flush segments in stream order and emit chunk nodes. The text
     * stream's segment must be emitted at this point in the node stream
     * (side chunks emit no code and can follow in any order relative to
     * it, but keep template order per stream). */
    for (unsigned si = 0; si < nstreams; si++) {
        AsmStream *s = &streams[si];
        if (s->buf.len == s->seg_start && !s->nreloc) {
            /* An empty stream that still defines a label (empty old
             * instruction in ALTERNATIVE) needs a chunk so relocations
             * targeting the label map to a segment at this position. */
            bool has_occ = false;
            for (unsigned oi = 0; oi < nocc; oi++)
                if (occs[oi].stream == (int)si) { has_occ = true; break; }
            if (!has_occ) continue;
        }
        uint32_t seglen = s->buf.len - s->seg_start;
        uint32_t boff = cf_store_literal(s->buf.data + s->seg_start, seglen);
        if (g_cf.asmsec_chunk_count >= g_cf.asmsec_chunk_cap) {
            uint32_t nc = g_cf.asmsec_chunk_cap ? g_cf.asmsec_chunk_cap * 2 : 64;
            g_cf.asmsec_chunks = realloc(g_cf.asmsec_chunks, nc * sizeof(CfAsmSecChunk));
            if (!g_cf.asmsec_chunks) cf_die((int)cur_line(), "out of memory");
            g_cf.asmsec_chunk_cap = nc;
        }
        uint32_t ci = g_cf.asmsec_chunk_count++;
        CfAsmSecChunk *ch = &g_cf.asmsec_chunks[ci];
        memset(ch, 0, sizeof(*ch));
        ch->name_off = s->name_off;
        ch->flags = s->flags;
        ch->bytes_off = boff;
        ch->len = seglen;
        ch->reloc_start = g_cf.asmsec_reloc_count;
        for (uint32_t ri = 0; ri < s->nreloc; ri++) {
            TmpReloc *tr = &s->relocs[ri];
            if (tr->off < s->seg_start || tr->off >= s->buf.len) continue;
            if (g_cf.asmsec_reloc_count >= g_cf.asmsec_reloc_cap) {
                uint32_t nc = g_cf.asmsec_reloc_cap ? g_cf.asmsec_reloc_cap * 2 : 64;
                g_cf.asmsec_relocs = realloc(g_cf.asmsec_relocs, nc * sizeof(CfAsmSecReloc));
                if (!g_cf.asmsec_relocs) cf_die((int)cur_line(), "out of memory");
                g_cf.asmsec_reloc_cap = nc;
            }
            CfAsmSecReloc *gr = &g_cf.asmsec_relocs[g_cf.asmsec_reloc_count++];
            memset(gr, 0, sizeof(*gr));
            gr->chunk = ci;
            gr->off = tr->off - s->seg_start;
            gr->type = tr->type;
            gr->sym_kind = tr->sym_kind;
            gr->sym_id = tr->sym_id;
            gr->target_chunk = 0xFFFFFFFFu;
            gr->target_off = tr->target_off;
            gr->addend = tr->addend;
            if (tr->target_stream >= 0) gr->sym_id = (uint32_t)tr->target_stream;
            ch->nreloc++;
        }
        if (nsegments < sizeof(segments) / sizeof(segments[0])) {
            segments[nsegments].stream = (int)si;
            segments[nsegments].seg_start = s->seg_start;
            segments[nsegments].seg_end = s->buf.len;
            segments[nsegments].chunk = ci;
            nsegments++;
        }
        emit_node(OP_ASM_SECTION_DATA, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)ci);
        s->seg_start = s->buf.len;
        s->nreloc = 0;
    }
    /* Record named label definitions from this statement as TU-local
     * symbols for the writer (e.g. int3_selftest_ip referenced from C). */
    (void)occ_base;
    for (unsigned oi = 0; oi < nocc; oi++) {
        if (!occs[oi].name.len || occs[oi].number >= 0) continue;
        for (unsigned segi = 0; segi < nsegments; segi++) {
            AsmSegment *seg = &segments[segi];
            if (seg->stream == occs[oi].stream && occs[oi].off >= seg->seg_start &&
                occs[oi].off <= seg->seg_end) {
                if (g_cf.asm_label_sym_count == g_cf.asm_label_sym_cap) {
                    uint32_t nc2 = g_cf.asm_label_sym_cap ? g_cf.asm_label_sym_cap * 2 : 16;
                    CfAsmLabelSym *na = realloc(g_cf.asm_label_syms, nc2 * sizeof(*na));
                    if (!na) cf_die((int)cur_line(), "out of memory in asm label symbols");
                    g_cf.asm_label_syms = na;
                    g_cf.asm_label_sym_cap = nc2;
                }
                uint32_t noff = asm_intern_sym(occs[oi].name);
                uint32_t loff = occs[oi].off - seg->seg_start;
                bool dup = false;
                for (uint32_t d = 0; d < g_cf.asm_label_sym_count; d++)
                    if (g_cf.asm_label_syms[d].chunk == seg->chunk &&
                        g_cf.asm_label_syms[d].off == loff &&
                        !strcmp(g_cf.str_pool + g_cf.asm_label_syms[d].name_off,
                                g_cf.str_pool + noff)) { dup = true; break; }
                if (dup) break;
                CfAsmLabelSym *ls = &g_cf.asm_label_syms[g_cf.asm_label_sym_count++];
                ls->name_off = noff;
                ls->chunk = seg->chunk;
                ls->off = loff;
                ls->sym_id = 0;
                break;
            }
        }
    }
    /* Patch label reloc targets to chunk indices via the segment map.
     * Only this statement's relocs: earlier statements' sym_id stream
     * indexes would otherwise be remapped against this statement's
     * segments (and spuriously die when their offsets exceed them). */
    for (uint32_t i = segments_reloc_base; i < g_cf.asmsec_reloc_count; i++) {
        CfAsmSecReloc *gr = &g_cf.asmsec_relocs[i];
        if (gr->type != CF_ASMSEC_PC32_LABEL && gr->type != CF_ASMSEC_PC32_BRANCH &&
            gr->type != CF_ASMSEC_ABS32_LABEL && gr->type != CF_ASMSEC_ABS64_LABEL &&
            gr->type != CF_ASMSEC_ABS32S_LABEL)
            continue;
        /* sym_id currently holds the synth-local stream index; segments
         * were recorded in flush order with (stream, seg_end, chunk).
         * The segment start is derived from the previous segment of the
         * same stream in the segments array. */
        int tstream = (int)gr->sym_id;
        uint32_t toff = gr->target_off;
        uint32_t found_chunk = 0xFFFFFFFFu;
        uint32_t found_off = 0;
        uint32_t prev_end = 0;
        for (unsigned si = 0; si < nsegments; si++) {
            if (segments[si].stream != tstream) continue;
            uint32_t seg_begin = prev_end;
            if (toff >= seg_begin && toff <= segments[si].seg_end) {
                found_chunk = segments[si].chunk;
                found_off = toff - seg_begin;
                break;
            }
            prev_end = segments[si].seg_end;
        }
        if (found_chunk == 0xFFFFFFFFu)
            cf_die((int)cur_line(), "inline asm label target outside its section segment");
        gr->target_chunk = found_chunk;
        gr->target_off = found_off;
    }
    for (unsigned si = 0; si < nstreams; si++) {
        free(streams[si].buf.data);
        free(streams[si].relocs);
    }
    free(sub);
    #undef ASMBUF_PUT
    #undef STREAM_RELOC
    #undef RESOLVE_OCC
    #undef occurs


    /* Flag outputs ("=@cc<cond>"): materialize the condition code with a
     * setcc immediately after the template, before anything clobbers flags. */
    for (unsigned i = 0; i < count; i++) {
        X86AsmOperand *op = &ops[i];
        if (!op->output || op->flag_cc < 0) continue;
        static const char *const cc_names[] = {
            "o", "no", "b", "ae", "e", "ne", "be", "a",
            "s", "ns", "p", "np", "l", "ge", "le", "g",
        };
        char mnem[8];
        snprintf(mnem, sizeof(mnem), "set%s", cc_names[op->flag_cc]);
        X86AsmArg sarg;
        memset(&sarg, 0, sizeof(sarg));
        sarg.kind = X86A_REG;
        sarg.reg = op->reg;
        sarg.size = 1;
        X86AsmInsn sinsn;
        if (!cf_x64_asm_encode(cf_str_cstr(mnem), &sarg, 1, &sinsn))
            cf_die((int)cur_line(), "unsupported flag-output condition code");
        uint32_t soff = cf_store_literal(sinsn.bytes, sinsn.len);
        emit_node(OP_ASM_BYTES, 0, sinsn.len, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)soff);
    }

    /* Store register outputs back; memory outputs are already in place. */
    for (unsigned i = 0; i < count; i++) {
        X86AsmOperand *op = &ops[i];
        if (!op->output || op->is_mem) continue;
        int32_t off = (int32_t)reserve_local_storage(make_type(TY_U64), 0);
        emit_node(OP_X86_ASM_STORE, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, off);
        g_cf.nodes[g_cf.node_count - 1].aux = op->reg;
        uint16_t addr = emit_node(OP_STACK_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, off);
        LVal tmp = { LV_MEM, 0, addr, WIRE_NONE, 0, 0, op->type };
        uint16_t value = emit_mem_load(tmp);
        if (op->target.kind == LV_FLOP) write_flop((uint16_t)op->target.slot, value);
        else if (out_addr_off[i] >= 0) {
            uint16_t taddr = emit_node(OP_STACK_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE,
                                       WIRE_NONE, out_addr_off[i]);
            LVal atmp = { LV_MEM, 0, taddr, WIRE_NONE, 0, 0, make_type(TY_U64) };
            uint16_t real_addr = emit_mem_load(atmp);
            LVal dest = { LV_MEM, 0, real_addr, WIRE_NONE, 0, 0, op->type };
            emit_mem_store(dest, value);
        } else emit_mem_store(op->target, value);
    }
    if (is_volatile || memory_clobber) asm_emit_barrier(WIRE_NONE);
    flush_and_invalidate_flops();
}

static void synth_inline_asm(void) {
    if (g_cf.cli_flags & CLI_VERILOG) cf_die((int)cur_line(), "inline assembly requires a software target");
    cf_token_pos++;
    /* Qualifiers may appear in any order: volatile, goto, inline. */
    bool is_volatile = false;
    s_asm_goto_active = false;
    for (int qi = 0; qi < 4; qi++) {
        if (peek_kind() == TOK_KW_VOLATILE ||
            tok_is_ident_eq(cur_tok(), CF_STR_LIT("__volatile__")) ||
            tok_is_ident_eq(cur_tok(), CF_STR_LIT("__volatile"))) {
            is_volatile = true;
            cf_token_pos++;
        } else if (peek_kind() == TOK_KW_GOTO || tok_is_ident_eq(cur_tok(), CF_STR_LIT("goto"))) {
            if (g_cf.target_arch != ARCH_X64)
                cf_die((int)cur_line(), "asm goto is not supported yet");
            s_asm_goto_active = true;
            cf_token_pos++;
        } else if (peek_kind() == TOK_KW_INLINE ||
                   tok_is_ident_eq(cur_tok(), CF_STR_LIT("__inline__")) ||
                   tok_is_ident_eq(cur_tok(), CF_STR_LIT("__inline")) ||
                   tok_is_ident_eq(cur_tok(), CF_STR_LIT("inline"))) {
            cf_token_pos++;
        } else break;
    }
    expect_tok(TOK_LPAREN, "'(' before inline assembly");
    CfStr text = asm_string();
    bool has_registers = false;
    if (g_cf.target_arch == ARCH_ARM64) {
        CfStr remaining = text;
        for (CfStr instruction = asm_statement(&remaining); instruction.len;
             instruction = asm_statement(&remaining)) {
            if (cf_arm64_asm_op(asm_mnemonic(&instruction))) {
                has_registers = true;
                break;
            }
        }
    }
    if (has_registers)
        synth_arm64_asm_registers(text, is_volatile);
    else if (g_cf.target_arch == ARCH_X86)
        synth_x86_asm(text, is_volatile);
    else if (g_cf.target_arch == ARCH_X64)
        synth_x64_asm(text, is_volatile);
    else
        synth_fixed_asm(text);
    expect_tok(TOK_SEMI, "';' after inline assembly");
}
