/* Included by the C expression parser. Keep C lvalues, conversions and
 * argument evaluation in the normal C frontend. */
#include "frontend/objc/abi.h"

static ExprVal objc_call(int id, const ExprVal *args) {
    ExternFn *e = &g_cf.externs[id];
    return emit_extern_call(cf_str_cstr(e->name), cur_line(), id, args, e->num_params);
}

static ExprVal objc_lookup(const char *symbol, const char *name) {
    uint32_t off = cf_store_literal(name, strlen(name) + 1);
    ExprVal arg = {emit_node(OP_STR_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, off),
                   cf_objc_type('*')};
    return objc_call(cf_objc_extern(symbol, '@', "*"), &arg);
}

static void objc_identifier(char *buf, size_t size) {
    if (peek_kind() != TOK_IDENT) cf_die(cur_line(), "expected Objective-C identifier");
    CfStr s = tok_name(cur_tok());
    if (s.len >= size) cf_die(cur_line(), "Objective-C identifier too long");
    cf_str_terminate(buf, s);
    cf_token_pos++;
}

static ExprVal objc_expression(void) {
    char cls[64] = "", selector[128] = "";
    ExprVal args[3];
    bool has_arg = false;
    if (peek_kind() == TOK_OBJC_AT) {
        cf_token_pos++;
        if (peek_kind() == TOK_IDENT && cf_str_eq(tok_name(cur_tok()), CF_STR_LIT("selector"))) {
            cf_token_pos++;
            expect_tok(TOK_LPAREN, "'(' after @selector");
            objc_identifier(selector, sizeof(selector) - 1);
            if (peek_kind() == TOK_COLON) {
                cf_token_pos++;
                strcat(selector, ":");
            }
            expect_tok(TOK_RPAREN, "')' after selector");
            return objc_lookup("sel_registerName", selector);
        }
        if (peek_kind() != TOK_STR) cf_die(cur_line(), "expected NSString literal or @selector");
        strcpy(cls, "NSString");
        strcpy(selector, "stringWithUTF8String:");
        args[0] = objc_lookup("objc_getClass", cls);
        args[2] = synth_postfix(NULL, false);
        has_arg = true;
    } else {
        expect_tok(TOK_LBRACK, "'[' before message");
        if (peek_kind() == TOK_IDENT &&
            (cf_str_eq(tok_name(cur_tok()), CF_STR_LIT("NSString")) ||
             cf_str_eq(tok_name(cur_tok()), CF_STR_LIT("NSNumber")))) {
            objc_identifier(cls, sizeof(cls));
            args[0] = objc_lookup("objc_getClass", cls);
        } else {
            args[0] = synth_assign();
            if (!args[0].type.ptr_depth) cf_die(cur_line(), "expected Objective-C object receiver");
        }
        objc_identifier(selector, sizeof(selector) - 1);
        if (peek_kind() == TOK_COLON) {
            cf_token_pos++;
            strcat(selector, ":");
            args[2] = synth_assign();
            has_arg = true;
        }
        expect_tok(TOK_RBRACK, "']' after Objective-C message");
    }
    const CfObjcMethod *method = cf_objc_method(selector, *cls ? cls : NULL);
    if (!method || strlen(method->arguments) != (size_t)has_arg)
        cf_die(cur_line(), "unsupported Objective-C selector '%s'", selector);
    args[1] = objc_lookup("sel_registerName", selector);
    return objc_call(cf_objc_dispatch(method), args);
}
