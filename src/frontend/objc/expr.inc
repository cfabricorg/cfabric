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

/* A selector literal has the same keywords as a send, without expressions. */
static unsigned objc_selector(char *selector, size_t size, ExprVal *args) {
    unsigned count = 0;
    size_t used = 0;
    do {
        objc_identifier(selector + used, size - used);
        if (peek_kind() != TOK_COLON) {
            if (count) cf_die(cur_line(), "expected ':' after Objective-C keyword");
            break;
        }
        cf_token_pos++;
        used = strlen(selector);
        if (used + 1 >= size) cf_die(cur_line(), "Objective-C selector too long");
        selector[used++] = ':';
        selector[used] = 0;
        if (args) {
            if (count == MAX_CALL_ARGS - 2) cf_die(cur_line(), "too many Objective-C arguments");
            args[count] = synth_assign();
        }
        count++;
    } while (peek_kind() == TOK_IDENT);
    return count;
}

static ExprVal objc_expression(void) {
    char cls[64] = "", selector[128] = "";
    ExprVal args[MAX_CALL_ARGS];
    unsigned count;
    if (peek_kind() == TOK_OBJC_AT) {
        cf_token_pos++;
        if (peek_kind() == TOK_IDENT && cf_str_eq(tok_name(cur_tok()), CF_STR_LIT("selector"))) {
            cf_token_pos++;
            expect_tok(TOK_LPAREN, "'(' after @selector");
            objc_selector(selector, sizeof(selector), NULL);
            expect_tok(TOK_RPAREN, "')' after selector");
            return objc_lookup("sel_registerName", selector);
        }
        if (peek_kind() != TOK_STR) cf_die(cur_line(), "expected NSString literal or @selector");
        strcpy(cls, "NSString");
        strcpy(selector, "stringWithUTF8String:");
        args[0] = objc_lookup("objc_getClass", cls);
        args[2] = synth_postfix(NULL, false);
        count = 1;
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
        count = objc_selector(selector, sizeof(selector), args + 2);
        expect_tok(TOK_RBRACK, "']' after Objective-C message");
    }
    const CfObjcMethod *method = cf_objc_method(selector, *cls ? cls : NULL);
    if (!method || strlen(method->arguments) != count)
        cf_die(cur_line(), "unsupported Objective-C selector '%s'", selector);
    args[1] = objc_lookup("sel_registerName", selector);
    return objc_call(cf_objc_dispatch(method), args);
}
