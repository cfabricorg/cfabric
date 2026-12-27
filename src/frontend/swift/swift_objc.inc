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
static uint16_t sw_nsstring_object(SwiftParser *p, SwVal value, int line) {
    if (!cf_target_darwin() || (g_cf.cli_flags & CLI_VERILOG))
        sw_die(line, "NSString requires native macOS");
    uint16_t bytes = sw_packed_bytes(p, value, 0, line);
    uint16_t cls = sw_objc_lookup(p, "objc_getClass", "NSString");
    uint16_t object = sw_objc_send(p, "NSString", "alloc", cls, NULL, 0);
    uint16_t args[] = {bytes, value.w[1], sw_const(4)}; /* NSUTF8StringEncoding */
    return sw_objc_send(p, NULL, "initWithBytes:length:encoding:", object, args, 3);
}

static SwVal sw_nsstring_length(SwiftParser *p, SwVal value, int line) {
    uint16_t object = sw_nsstring_object(p, value, line);
    uint16_t length = sw_objc_send(p, NULL, "length", object, NULL, 0);
    sw_objc_send(p, NULL, "release", object, NULL, 0);
    return (SwVal){.type = SW_TYPE_INT, .n = 1, .w = {length}};
}

/* These factory methods return process-wide objects. Only the temporary
 * Foundation references used to load the framework need a local pool. */
static uint16_t sw_system_singleton(SwiftParser *p, SwTKind kind, int line) {
    int center = kind == SW_T_NOTIFICATION_CENTER;
    const char *name = center ? "UNUserNotificationCenter" : "NSUserDefaults";
    uint16_t pool = sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPush", '@', ""), NULL, 0);
    if (center) {
        /* Both JIT and standalone executables initially load only Foundation. */
        const char path[] = "/System/Library/Frameworks/UserNotifications.framework";
        uint16_t str = sw_nsstring_object(p, sw_string_value(p, path, sizeof(path) - 1, line), line);
        uint16_t cls = sw_objc_lookup(p, "objc_getClass", "NSBundle");
        uint16_t bundle = sw_objc_send(p, "NSBundle", "bundleWithPath:", cls, &str, 1);
        sw_objc_send(p, NULL, "release", str, NULL, 0);
        sw_objc_send(p, NULL, "load", bundle, NULL, 0);
    }
    uint16_t cls = sw_objc_lookup(p, "objc_getClass", name);
    uint16_t ref = sw_objc_send(p, name, center ? "currentNotificationCenter" : "standardUserDefaults",
                                cls, NULL, 0);
    sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPop", 'v', "@"), &pool, 1);
    uint32_t ok = cf_new_label(line);
    sw_node(OP_BRNZ, 0, 0, ref, WIRE_NONE, WIRE_NONE, ok);
    sw_node(OP_BREAKPOINT, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, 0);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, ok);
    return ref;
}

static SwVal sw_system_member(SwiftParser *p, SwVal v, const char *field, int line) {
    uint16_t flag;
    if (p->types[v.type].kind == SW_T_NOTIFICATION_CENTER && !strcmp(field, "supportsContentExtensions")) {
        flag = sw_objc_send(p, NULL, "supportsContentExtensions", v.w[0], NULL, 0);
    } else if (p->types[v.type].kind == SW_T_USER_DEFAULTS && !strcmp(field, "bool")) {
        sw_expect_sym(p, "(");
        if (p->lex.t.kind != SW_ID || strcmp(p->lex.t.text, "forKey"))
            sw_die(line, "expected forKey: in UserDefaults.bool");
        sw_next(&p->lex);
        sw_expect_sym(p, ":");
        SwVal key = sw_convert(p, sw_expr(p, 1), SW_TYPE_STRING, line);
        sw_expect_sym(p, ")");
        uint16_t str = sw_nsstring_object(p, key, line);
        flag = sw_objc_send(p, NULL, "boolForKey:", v.w[0], &str, 1);
        sw_objc_send(p, NULL, "release", str, NULL, 0);
    } else sw_die(line, "unsupported system property or method '%s'", field);
    return (SwVal){.type = SW_TYPE_BOOL, .n = 1, .w = {sw_actor_norm(flag, 1, true)}};
}

static SwVal sw_nsstring_copy(SwiftParser *p, uint16_t object, int type, int line) {
    uint16_t encoding = sw_const(4);
    uint16_t len = sw_objc_send(p, NULL, "lengthOfBytesUsingEncoding:", object, &encoding, 1);
    uint16_t bytes = sw_objc_send(p, NULL, "UTF8String", object, NULL, 0);
    uint16_t fits = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LS, len,
                            sw_const(p->string_limit), WIRE_NONE, 0);
    uint32_t ok = cf_new_label(line);
    uint32_t fail = cf_new_label(line);
    sw_node(OP_BRZ, 0, 0, bytes, WIRE_NONE, WIRE_NONE, fail);
    sw_node(OP_BRNZ, 0, 0, fits, WIRE_NONE, WIRE_NONE, ok);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, fail);
    sw_node(OP_BREAKPOINT, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, 0);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, ok);
    uint16_t dst = sw_glob_addr(sw_string_alloc_site(p, p->string_limit, "NSString result", line));
    sw_unpack_bytes(p, dst, bytes, len, line);
    return (SwVal){.type = type, .n = 2, .w = {dst, len}};
}

SwVal sw_native_call(SwiftParser *p, SwFunc *f, SwVal *args, int line) {
    bool strings = f->ret_type != SW_TYPE_INT;
    for (int i = 0; i < f->nparams; i++) strings |= f->ptypes[i] != SW_TYPE_INT;
    uint16_t pool = WIRE_NONE;
    if (strings) {
        if (!cf_target_darwin() || (g_cf.cli_flags & CLI_VERILOG))
            sw_die(line, "NSString requires native macOS");
        pool = sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPush", '@', ""), NULL, 0);
    }
    CType params[16];
    uint16_t wires[16];
    for (int i = 0; i < f->nparams; i++) {
        bool integer = f->ptypes[i] == SW_TYPE_INT;
        params[i] = cf_objc_type(integer ? 'q' : '@');
        wires[i] = integer ? args[i].w[0] : sw_nsstring_object(p, args[i], line);
    }
    CType ret = cf_objc_type(f->ret_type == SW_TYPE_INT ? 'q' : '@');
    uint16_t wire = sw_extern_call(p, f->name, ret, wires, f->nparams, params, line);
    SwVal result = {.type = f->ret_type, .n = 1, .w = {wire}};
    /* The +0 result may alias an argument or belong to this pool. */
    if (f->ret_type != SW_TYPE_INT) result = sw_nsstring_copy(p, wire, f->ret_type, line);
    if (strings) {
        for (int i = 0; i < f->nparams; i++)
            if (f->ptypes[i] != SW_TYPE_INT)
                sw_objc_send(p, NULL, "release", wires[i], NULL, 0);
        sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPop", 'v', "@"), &pool, 1);
    }
    return result;
}

static SwVal sw_nsstring_member(SwiftParser *p, SwVal value, const char *field, int line) {
    if (!strcmp(field, "length")) return sw_nsstring_length(p, value, line);
    const char *selector;
    SwVal args[2];
    unsigned count = 0;
    if (!strcmp(field, "uppercased")) selector = "uppercaseString";
    else if (!strcmp(field, "lowercased")) selector = "lowercaseString";
    else if (!strcmp(field, "appending")) {
        selector = "stringByAppendingString:";
        sw_expect_sym(p, "(");
        args[count++] = sw_convert(p, sw_expr(p, 1), SW_TYPE_STRING, line);
        sw_expect_sym(p, ")");
    } else if (!strcmp(field, "replacingOccurrences")) {
        selector = "stringByReplacingOccurrencesOfString:withString:";
        sw_expect_sym(p, "(");
        const char *labels[] = {"of", "with"};
        for (; count < 2; count++) {
            if (count) sw_expect_sym(p, ",");
            if (p->lex.t.kind != SW_ID || strcmp(p->lex.t.text, labels[count]))
                sw_die(line, "expected '%s:' in replacingOccurrences", labels[count]);
            sw_next(&p->lex);
            sw_expect_sym(p, ":");
            args[count] = sw_convert(p, sw_expr(p, 1), SW_TYPE_STRING, line);
        }
        sw_expect_sym(p, ")");
    } else sw_die(line, "unsupported NSString member '%s'", field);

    uint16_t pool = sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPush", '@', ""), NULL, 0);
    uint16_t receiver = sw_nsstring_object(p, value, line);
    uint16_t objects[2];
    for (unsigned i = 0; i < count; i++) objects[i] = sw_nsstring_object(p, args[i], line);
    uint16_t result = sw_objc_send(p, NULL, selector, receiver, objects, count);
    SwVal text = sw_nsstring_copy(p, result, SW_TYPE_STRING, line);
    for (unsigned i = 0; i < count; i++) sw_objc_send(p, NULL, "release", objects[i], NULL, 0);
    sw_objc_send(p, NULL, "release", receiver, NULL, 0);
    sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPop", 'v', "@"), &pool, 1);
    return text;
}
