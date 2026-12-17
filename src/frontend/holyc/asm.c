#include "holyc.h"
#include "assembly.h"

#include <ctype.h>

static bool is(HcToken *t, const char *s) {
    return t && t->str && t->kind != TK_STR && !strcmp(t->str, s);
}

AholyAsm *hc_asm_parse(Aholyc *cc, HcToken **rest, int id, bool function_scope) {
    HcToken *start = *rest;
    if (!is(start->next, "{")) hc_error_tok(cc, start, "expected '{' after asm");
    AholyAsm *block = hc_xcalloc(cc, 1, sizeof(*block));
    block->tok = start;
    block->id = id;
    HcToken *t = start->next->next;
    for (; !is(t, "}"); t = t->next) {
        if (t->kind == TK_EOF) hc_error_tok(cc, start, "unterminated asm block");
        if (function_scope && is(t, "&") && t->next->kind == TK_ID) {
            AholyAsmOperand *a = hc_xcalloc(cc, 1, sizeof(*a));
            a->name = t->next->str;
            a->tok = t;
            a->require_local = true;
            if (block->operand_tail) block->operand_tail->next = a;
            else block->operands = a;
            block->operand_tail = a;
        }
    }
    block->end = t;
    *rest = is(t->next, ";") ? t->next->next : t->next;
    return block;
}

void hc_asm_bind(Aholyc *cc, HcProgram *program) {
    if (program->asms) hc_error_tok(cc, program->asms->tok, "file-scope asm is unsupported");
}

void hc_asm_emit(HcLower *p, AholyAsm *block) {
    HcToken *t = block->tok->next->next;
    while (t != block->end) {
        if (is(t, ";")) { t = t->next; continue; }
        if (!t->str || t->kind == TK_STR) hc_error_tok(p->cc, t, "expected assembly mnemonic");
        char *name = hc_xstrdup(p->cc, t->str);
        for (char *s = name; *s; s++) *s = tolower((unsigned char)*s);
        AsmInsn ins = cf_asm_fixed(g_cf.target_arch, cf_str_cstr(name), CF_STR_LIT(""));
        if (!ins.size) hc_error_tok(p->cc, t, "unsupported asm instruction '%s'", name);
        hc_emit(p, OP_ASM_FIXED, 0, ins.size, WIRE_NONE, WIRE_NONE, WIRE_NONE, ins.bits);
        t = t->next;
    }
}
