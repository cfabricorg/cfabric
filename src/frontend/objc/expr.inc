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

#include "decl.inc"
#include "geometry.inc"

static ExprVal objc_objects(ExprVal *values, unsigned n) {
    uint16_t address = emit_const_int(0);
    if (n) {
        CType storage = cf_objc_type('@');
        storage.is_array = true;
        storage.array_len = n;
        uint32_t off = reserve_local_storage(storage, 0);
        address = emit_node(OP_STACK_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)off);
        for (unsigned i = 0; i < n; i++)
            emit_node(OP_MEM_ST, 0, MEM_AUX(MEM_I64, 0), address, WIRE_NONE, values[i].wire, i * 8);
    }
    return (ExprVal){address, cf_objc_type('@')};
}

static ExprVal objc_collection(bool dictionary) {
    cf_token_pos++;
    ExprVal values[MAX_CALL_ARGS], keys[MAX_CALL_ARGS];
    unsigned n = 0;
    int end = dictionary ? TOK_RBRACE : TOK_RBRACK;
    while (peek_kind() != end) {
        if (n == MAX_CALL_ARGS) cf_die(cur_line(), "too many Objective-C collection elements");
        if (dictionary) {
            keys[n] = synth_assign();
            if (!keys[n].type.ptr_depth) cf_die(cur_line(), "expected Objective-C key");
            expect_tok(TOK_COLON, "':' after dictionary key");
        }
        values[n] = synth_assign();
        if (!values[n++].type.ptr_depth) cf_die(cur_line(), "expected object in Objective-C collection");
        if (peek_kind() != TOK_COMMA) break;
        cf_token_pos++;
    }
    expect_tok(end, "end of Objective-C collection");
    const char *cls = dictionary ? "NSDictionary" : "NSArray";
    const char *sel = dictionary ? "dictionaryWithObjects:forKeys:count:" : "arrayWithObjects:count:";
    ExprVal args[5] = {objc_lookup("objc_getClass", cls), objc_lookup("sel_registerName", sel)};
    args[2] = objc_objects(values, n);
    if (dictionary) args[3] = objc_objects(keys, n);
    args[dictionary ? 4 : 3] = (ExprVal){emit_const_int(n), cf_objc_type('Q')};
    return objc_call(cf_objc_dispatch(objc_method(sel, cls)), args);
}

/* AUDIT[ORANGE] OBJC-14 (source): @YES/@NO box as numberWithLong; @-1 and @("str") fail */
static ExprVal objc_box(void) {
    ExprVal value;
    if (peek_kind() == TOK_LPAREN) {
        cf_token_pos++;
        value = synth_expr();
        expect_tok(TOK_RPAREN, "')' after boxed value");
    } else value = synth_postfix(NULL, false);
    if (value.type.ptr_depth || ty_is_struct(value.type)) cf_die(cur_line(), "expected numeric boxed value");
    const char *sel = ty_is_float(value.type) ? "numberWithDouble:" :
                      value.type.base == TY_U64 ? "numberWithUnsignedLong:" : "numberWithLong:";
    ExprVal args[] = {objc_lookup("objc_getClass", "NSNumber"), objc_lookup("sel_registerName", sel), value};
    return objc_call(cf_objc_dispatch(objc_method(sel, "NSNumber")), args);
}

static ExprVal objc_expression(void) {
    char cls[64] = "", selector[128] = "";
    ExprVal args[MAX_CALL_ARGS];
    unsigned count;
    bool super_send = false;
    bool literal = peek_kind() == TOK_OBJC_AT;
    if (literal) {
        cf_token_pos++;
        if (peek_kind() == TOK_IDENT && cf_str_eq(tok_name(cur_tok()), CF_STR_LIT("selector"))) {
            cf_token_pos++;
            expect_tok(TOK_LPAREN, "'(' after @selector");
            objc_selector(selector, sizeof(selector), NULL);
            expect_tok(TOK_RPAREN, "')' after selector");
            return objc_lookup("sel_registerName", selector);
        }
        if (tok_is_ident_eq(cur_tok(), CF_STR_LIT("protocol"))) {
            cf_token_pos++;
            expect_tok(TOK_LPAREN, "'(' after @protocol");
            objc_identifier(cls, sizeof(cls));
            expect_tok(TOK_RPAREN, "')' after protocol name");
            return objc_lookup("objc_getProtocol", cls);
        }
        if (peek_kind() == TOK_LBRACK || peek_kind() == TOK_LBRACE)
            return objc_collection(peek_kind() == TOK_LBRACE);
        if (peek_kind() == TOK_LPAREN || peek_kind() == TOK_INT || peek_kind() == TOK_FLOAT ||
            peek_kind() == TOK_CHAR) return objc_box();
        if (peek_kind() != TOK_STR) cf_die(cur_line(), "expected string, array or @selector");
        strcpy(cls, "NSString");
        strcpy(selector, "stringWithUTF8String:");
        args[0] = objc_lookup("objc_getClass", cls);
        args[2] = synth_postfix(NULL, false);
        count = 1;
    } else {
        expect_tok(TOK_LBRACK, "'[' before message");
        if (tok_is_ident_eq(cur_tok(), CF_STR_LIT("__cf_super"))) {
            super_send = true;
            cf_token_pos++;
            bool meta = tok_is_ident_eq(cur_tok(), CF_STR_LIT("meta"));
            expect_tok(TOK_IDENT, "super receiver kind");
            char parent[64];
            objc_identifier(parent, sizeof(parent));
            if (meta) strcpy(cls, parent);
            ExprVal self = synth_assign();
            ExprVal start = objc_lookup(meta ? "objc_getMetaClass" : "objc_getClass", parent);
            CType pair = cf_objc_type('@');
            pair.is_array = true;
            pair.array_len = 2;
            uint32_t off = reserve_local_storage(pair, 0);
            uint16_t addr = emit_node(OP_STACK_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, off);
            emit_node(OP_MEM_ST, 0, MEM_AUX(MEM_I64, 0), addr, WIRE_NONE, self.wire, 0);
            emit_node(OP_MEM_ST, 0, MEM_AUX(MEM_I64, 0), addr, WIRE_NONE, start.wire, 8);
            args[0] = (ExprVal){addr, cf_objc_type('@')};
        } else if (objc_class(cur_tok())) {
            objc_identifier(cls, sizeof(cls));
            args[0] = objc_lookup("objc_getClass", cls);
        } else {
            args[0] = synth_assign();
            if (!args[0].type.ptr_depth) cf_die(cur_line(), "expected Objective-C object receiver");
        }
        count = objc_selector(selector, sizeof(selector), args + 2);
    }
    const CfObjcMethod *method = objc_method(selector, *cls ? cls : NULL);
    if (!method || strlen(method->arguments) != count)
        cf_die(cur_line(), "unsupported Objective-C selector '%s'", selector);
    args[1] = objc_lookup("sel_registerName", selector);
    if (objc_geometry(method)) {
        if (super_send) cf_die(cur_line(), "structure super sends are unsupported");
        expect_tok(TOK_RBRACK, "']' after structure message");
        return objc_invoke(method, args);
    }
    int id;
    if (super_send) {
        char signature[MAX_CALL_ARGS + 1] = "@@";
        strcpy(signature + 2, method->arguments);
        id = cf_objc_prototype("objc_msgSendSuper", method->result, signature, method->variadic);
    } else id = cf_objc_dispatch(method);
    if (method->variadic) {
        while (peek_kind() == TOK_COMMA) {
            if (count == MAX_CALL_ARGS - 2) cf_die(cur_line(), "too many Objective-C arguments");
            cf_token_pos++;
            args[2 + count++] = synth_assign();
        }
    }
    if (!literal) expect_tok(TOK_RBRACK, "']' after Objective-C message");
    return emit_extern_call(cf_str_cstr(g_cf.externs[id].name), cur_line(), id, args, count + 2);
}
