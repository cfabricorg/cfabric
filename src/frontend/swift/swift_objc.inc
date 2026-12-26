#include "frontend/objc/abi.h"

static uint16_t sw_objc_lookup(SwiftParser *p, const char *symbol, const char *name) {
    uint32_t off = cf_store_literal(name, strlen(name) + 1);
    uint16_t string = sw_node(OP_STR_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, off);
    return sw_call_import(p, cf_objc_extern(symbol, '@', "*"), &string, 1);
}

static uint16_t sw_objc_send(SwiftParser *p, const char *cls, const char *selector,
                             uint16_t receiver, const uint16_t *params, unsigned count) {
    const CfObjcMethod *method = cf_objc_method(selector, cls);
    if (!method || strlen(method->arguments) != count || count > 3)
        sw_die(p->lex.t.line, "invalid Objective-C binding for '%s'", selector);
    uint16_t args[5] = {receiver, sw_objc_lookup(p, "sel_registerName", selector)};
    for (unsigned i = 0; i < count; i++) args[2 + i] = params[i];
    return sw_call_import(p, cf_objc_dispatch(method), args, (uint8_t)(2 + count));
}

/* Keep the immutable UTF-8 value in Swift storage. Materialize a temporary
 * NSString for dispatch so no borrowed pointer escapes the expression. */
static SwVal sw_nsstring_length(SwiftParser *p, SwVal value, int line) {
    if (!cf_target_darwin() || (g_cf.cli_flags & CLI_VERILOG))
        sw_die(line, "NSString requires native macOS");
    uint16_t bytes = sw_packed_bytes(p, value, 0, line);
    uint16_t cls = sw_objc_lookup(p, "objc_getClass", "NSString");
    uint16_t object = sw_objc_send(p, "NSString", "alloc", cls, NULL, 0);
    uint16_t args[] = {bytes, value.w[1], sw_const(4)}; /* NSUTF8StringEncoding */
    object = sw_objc_send(p, NULL, "initWithBytes:length:encoding:", object, args, 3);
    uint16_t length = sw_objc_send(p, NULL, "length", object, NULL, 0);
    sw_objc_send(p, NULL, "release", object, NULL, 0);
    return (SwVal){.type = SW_TYPE_INT, .n = 1, .w = {length}};
}
