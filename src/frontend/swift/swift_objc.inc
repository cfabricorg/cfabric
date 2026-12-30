#include "frontend/objc/abi.h"

static uint16_t sw_objc_lookup(SwiftParser *p, const char *symbol, const char *name) {
    uint32_t off = cf_store_literal(name, strlen(name) + 1);
    uint16_t string = sw_node(OP_STR_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, off);
    return sw_call_import(p, cf_objc_extern(symbol, '@', "*"), &string, 1);
}

static uint16_t sw_objc_send(SwiftParser *p, const char *cls, const char *selector,
                             uint16_t receiver, const uint16_t *params, unsigned count) {
    const CfObjcMethod *method = cf_objc_method(selector, cls);
    if (!method || strlen(method->arguments) != count || count > MAX_CALL_ARGS - 2)
        sw_die(p->lex.t.line, "invalid Objective-C binding for '%s'", selector);
    uint16_t args[MAX_CALL_ARGS] = {receiver, sw_objc_lookup(p, "sel_registerName", selector)};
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

static void sw_require_objc(uint16_t value, int line);

/* Resolve IOKit in the target process so both the JIT and native linker
 * can call the power management API without a host function address. */
static SwVal sw_power_assertion(SwiftParser *p, const char *name, int line) {
    int word = sw_type_intern(p, SW_T_UINT32, 0, 0);
    uint16_t args[4];
    SwVar *out = NULL;
    sw_expect_sym(p, "(");
    if (!strcmp(name, "IOPMAssertionCreateWithName")) {
        for (int j = 0; j < 3; j++) {
            SwVal arg = sw_expr(p, 1);
            if (j == 1) args[j] = sw_convert(p, arg, word, line).w[0];
            else {
                if (arg.type < 0 || p->types[arg.type].kind != SW_T_NSSTRING)
                    sw_die(line, "expected CFString assertion type or name");
                arg.type = SW_TYPE_STRING;
                args[j] = sw_nsstring_object(p, arg, line);
            }
            sw_expect_sym(p, ",");
        }
        sw_expect_sym(p, "&");
        out = sw_var(p, p->lex.t.text, line);
        if (!out->is_var || out->type != word) sw_die(line, "expected mutable IOPMAssertionID");
        sw_next(&p->lex);
        args[3] = sw_stack_buffer(p, 8);
        sw_node(OP_MEM_ST, 0, MEM_I64, args[3], WIRE_NONE, sw_read_var(p, out).w[0], 0);
    } else args[0] = sw_convert(p, sw_expr(p, 1), word, line).w[0];
    sw_expect_sym(p, ")");
    const char path[] = "/System/Library/Frameworks/IOKit.framework/IOKit";
    uint16_t open[] = {sw_node(OP_STR_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                               cf_store_literal(path, sizeof(path))), sw_const(1)};
    uint16_t lib = sw_call_import(p, cf_objc_extern("dlopen", '@', "*i"), open, 2);
    sw_require_objc(lib, line);
    uint16_t lookup[] = {lib, sw_node(OP_STR_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                                     cf_store_literal(name, strlen(name) + 1))};
    uint16_t fn = sw_call_import(p, cf_objc_extern("dlsym", '@', "@*"), lookup, 2);
    sw_require_objc(fn, line);
    SwVal status = sw_call_target(p, 0, fn, args, out ? 4 : 1, SW_TYPE_INT, NULL, 0, line);
    status.w[0] = sw_actor_norm(status.w[0], 32, false);
    sw_call_import(p, cf_objc_extern("dlclose", 'i', "@"), &lib, 1);
    if (out) {
        sw_objc_reference(p, args[0], 0);
        sw_objc_reference(p, args[2], 0);
        uint16_t id = sw_node(OP_MEM_LD, 0, MEM_I64, args[3], WIRE_NONE, WIRE_NONE, 0);
        sw_write_slot(out->slots[0], sw_actor_norm(id, 32, true));
    }
    return status;
}

static void sw_load_framework(SwiftParser *p, const char *path, int line) {
    /* Both JIT and standalone executables initially load only Foundation. */
    uint16_t str = sw_nsstring_object(p, sw_string_value(p, path, strlen(path), line), line);
    uint16_t cls = sw_objc_lookup(p, "objc_getClass", "NSBundle");
    uint16_t bundle = sw_objc_send(p, "NSBundle", "bundleWithPath:", cls, &str, 1);
    sw_objc_send(p, NULL, "release", str, NULL, 0);
    sw_objc_send(p, NULL, "load", bundle, NULL, 0);
}

/* These factory methods return process-wide objects. Only the temporary
 * Foundation references used to load the framework need a local pool. */
uint16_t sw_system_singleton(SwiftParser *p, SwTKind kind, int line) {
    int center = kind == SW_T_NOTIFICATION_CENTER;
    int session = kind == SW_T_URL_SESSION;
    int manager = kind == SW_T_FILE_MANAGER;
    const char *name = manager ? "NSFileManager" : session ? "NSURLSession" : center ? "UNUserNotificationCenter" : "NSUserDefaults";
    const char *selector = manager ? "defaultManager" : session ? "sharedSession" : center ? "currentNotificationCenter" : "standardUserDefaults";
    uint16_t pool = sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPush", '@', ""), NULL, 0);
    if (center) sw_load_framework(p, "/System/Library/Frameworks/UserNotifications.framework", line);
    if (kind == SW_T_NS_APPLICATION) {
        sw_load_framework(p, "/System/Library/Frameworks/AppKit.framework", line);
        name = "NSApplication";
        selector = "sharedApplication";
    }
    uint16_t cls = sw_objc_lookup(p, "objc_getClass", name);
    uint16_t ref = sw_objc_send(p, name, selector,
                                cls, NULL, 0);
    sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPop", 'v', "@"), &pool, 1);
    uint32_t ok = cf_new_label(line);
    sw_node(OP_BRNZ, 0, 0, ref, WIRE_NONE, WIRE_NONE, ok);
    sw_node(OP_BREAKPOINT, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, 0);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, ok);
    return ref;
}

static SwVal sw_request_authorization(SwiftParser *p, uint16_t center, int line) {
    sw_expect_sym(p, "(");
    sw_expect_word(p, "options");
    sw_expect_sym(p, ":");
    sw_expect_sym(p, "[");
    unsigned options = 0;
    while (!sw_accept_sym(p, "]")) {
        sw_expect_sym(p, ".");
        if (!strcmp(p->lex.t.text, "badge")) options |= 1;
        else if (!strcmp(p->lex.t.text, "sound")) options |= 2;
        else if (!strcmp(p->lex.t.text, "alert")) options |= 4;
        else sw_die(line, "unsupported authorization option '%s'", p->lex.t.text);
        sw_next(&p->lex);
        if (!sw_accept_sym(p, ",")) {
            sw_expect_sym(p, "]");
            break;
        }
    }
    sw_expect_sym(p, ")");
    uint16_t context;
    uint16_t block = sw_completion_block(p, &p->authorization_core, &context, line);
    uint16_t args[] = {sw_const(options), block};
    sw_objc_send(p, NULL, "requestAuthorizationWithOptions:completionHandler:", center, args, 2);
    uint16_t granted = sw_wait_completion(p, context, line);
    uint16_t ok = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), context, WIRE_NONE, WIRE_NONE, 16);
    int effect = sw_type_intern(p, SW_T_EFFECT_RESULT, SW_THROWS | SW_ASYNC, SW_TYPE_BOOL);
    return sw_effect_result(p, (SwVal){.type = effect, .n = 2, .w = {ok, granted}}, p->try_mode, line);
}

static uint16_t sw_await_object(SwiftParser *p, uint16_t receiver, const char *selector, int line) {
    if (!p->awaiting) sw_die(line, "async call requires await");
    sw_expect_sym(p, "(");
    sw_expect_sym(p, ")");
    uint16_t context;
    uint16_t block = sw_completion_block(p, &p->object_completion_core, &context, line);
    sw_objc_send(p, NULL, selector, receiver, &block, 1);
    return sw_wait_completion(p, context, line);
}

static SwVal json_read_result(SwiftParser *p, uint16_t obj, int type, int line);

/* Bridge a homogeneous property-list dictionary directly. No JSON text
 * is produced. The reader shares the NSNumber/NSString type checks. */
static uint16_t sw_property_dictionary(SwiftParser *p, SwVal value, int line) {
    int elem = p->types[value.type].inner;
    int width = 2 + sw_type_nvals(p, elem);
    uint16_t cls = sw_objc_lookup(p, "objc_getClass", "NSMutableDictionary");
    uint16_t dict = sw_objc_send(p, "NSMutableDictionary", "dictionary", cls, NULL, 0);
    unsigned index = sw_new_slot(p->core);
    sw_write_slot(index, sw_const(0));
    uint32_t loop = cf_new_label(line), done = cf_new_label(line);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, loop);
    uint16_t i = sw_read_slot(index);
    uint16_t more = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, i, value.w[1], WIRE_NONE, 0);
    sw_node(OP_BRZ, 0, 0, more, WIRE_NONE, WIRE_NONE, done);
    uint16_t entry = sw_sequence_address(p, value, i, width, line);
    uint16_t fields[4];
    for (int j = 0; j < width; j++)
        fields[j] = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), entry, WIRE_NONE, WIRE_NONE, 8*j);
    SwVal key = {.type = SW_TYPE_STRING, .n = 2, .w = {fields[0], fields[1]}};
    uint16_t object;
    if (elem == SW_TYPE_STRING) {
        SwVal text = {.type = elem, .n = 2, .w = {fields[2], fields[3]}};
        object = sw_nsstring_object(p, text, line);
    } else {
        const char *selector = elem == SW_TYPE_DOUBLE ? "numberWithDouble:" :
                               elem == SW_TYPE_BOOL ? "numberWithBool:" : "numberWithLong:";
        uint16_t number = elem == SW_TYPE_DOUBLE ? sw_double_bits(p, fields[2], 1) : fields[2];
        uint16_t box = sw_objc_lookup(p, "objc_getClass", "NSNumber");
        object = sw_objc_send(p, "NSNumber", selector, box, &number, 1);
    }
    uint16_t pair[] = {object, sw_nsstring_object(p, key, line)};
    sw_objc_send(p, NULL, "setObject:forKey:", dict, pair, 2);
    sw_objc_reference(p, pair[1], 0);
    if (elem == SW_TYPE_STRING) sw_objc_reference(p, object, 0);
    sw_write_slot(index, sw_node(OP_ADD, FLAG_PURE, 0, i, sw_const(1), WIRE_NONE, 0));
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, loop);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
    return dict;
}

static SwVal sw_native_bytes_optional(SwiftParser *p, uint16_t obj, int text, int line);

static uint16_t sw_nsdata_object(SwiftParser *p, SwVal data, int line) {
    uint16_t cls = sw_objc_lookup(p, "objc_getClass", "NSData");
    uint16_t bytes[] = {sw_packed_bytes(p, data, 0, line), data.w[1]};
    return sw_objc_send(p, "NSData", "dataWithBytes:length:", cls, bytes, 2);
}

static SwVal sw_defaults_member(SwiftParser *p, uint16_t defaults, const char *field, int line) {
    int write = !strcmp(field, "set"), remove = !strcmp(field, "removeObject");
    sw_expect_sym(p, "(");
    SwVal value = {0};
    if (write) {
        value = sw_expr(p, 1);
        sw_expect_sym(p, ",");
    }
    sw_expect_word(p, "forKey");
    sw_expect_sym(p, ":");
    SwVal key = sw_convert(p, sw_expr(p, 1), SW_TYPE_STRING, line);
    sw_expect_sym(p, ")");
    int data = write ? value.type >= 0 && p->types[value.type].kind == SW_T_DATA : !strcmp(field, "data");
    const char *scalar = !write ? NULL : value.type == SW_TYPE_BOOL ? "setBool:forKey:" :
        value.type == SW_TYPE_INT ? "setInteger:forKey:" :
        value.type == SW_TYPE_DOUBLE ? "setDouble:forKey:" : NULL;
    int string = write && value.type == SW_TYPE_STRING;
    if (!data && !remove && !scalar && !string) {
        if (!write) {
            sw_expect_word(p, "as");
            sw_expect_sym(p, "?");
            value.type = sw_parse_base_type(p);
        }
        if (value.type < 0 || p->types[value.type].kind != SW_T_DICT || p->types[value.type].ref != SW_TYPE_STRING)
            sw_die(line, "expected a String-keyed preferences dictionary");
        int elem = p->types[value.type].inner;
        if (elem != SW_TYPE_DOUBLE && elem != SW_TYPE_STRING && elem != SW_TYPE_INT && elem != SW_TYPE_BOOL)
            sw_die(line, "unsupported preferences dictionary element");
    }
    uint16_t pool = sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPush", '@', ""), NULL, 0);
    uint16_t name = sw_nsstring_object(p, key, line);
    SwVal result = sw_void_value();
    if (remove) sw_objc_send(p, NULL, "removeObjectForKey:", defaults, &name, 1);
    else if (scalar) {
        uint16_t args[] = {value.type == SW_TYPE_DOUBLE ? sw_double_bits(p, value.w[0], 1) : value.w[0], name};
        sw_objc_send(p, NULL, scalar, defaults, args, 2);
    } else if (write) {
        uint16_t obj = string ? sw_nsstring_object(p, value, line) :
                       data ? sw_nsdata_object(p, value, line) : sw_property_dictionary(p, value, line);
        uint16_t args[] = {obj, name};
        sw_objc_send(p, NULL, "setObject:forKey:", defaults, args, 2);
        if (string) sw_objc_reference(p, obj, 0);
    } else if (data) {
        uint16_t obj = sw_objc_send(p, NULL, "dataForKey:", defaults, &name, 1);
        result = sw_native_bytes_optional(p, obj, 0, line);
    } else {
        uint16_t dict = sw_objc_send(p, NULL, "dictionaryForKey:", defaults, &name, 1);
        result = json_read_result(p, dict, value.type, line);
        result.type = sw_type_intern(p, SW_T_OPTIONAL, 0, value.type);
    }
    sw_objc_reference(p, name, 0);
    sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPop", 'v', "@"), &pool, 1);
    return result;
}


/* Snapshot the immutable request fields before releasing the callback's
 * NSArray. Delivered notifications wrap the same request layout. */
static SwVal sw_notification_list(SwiftParser *p, uint16_t center, int delivered, int line) {
    uint16_t array = sw_await_object(p, center, delivered ?
        "getDeliveredNotificationsWithCompletionHandler:" :
        "getPendingNotificationRequestsWithCompletionHandler:", line);
    int elem = sw_named_type(p, delivered ? "UNNotification" : "UNNotificationRequest");
    int info = sw_dict_type(p, SW_TYPE_STRING, sw_type_intern(p, SW_T_ANY, 0, 0), line);
    uint16_t count = sw_objc_send(p, NULL, "count", array, NULL, 0);
    uint16_t stride = sw_const(6);
    uint16_t words = sw_node(OP_MUL, FLAG_PURE, 0, count, stride, WIRE_NONE, 0);
    uint16_t base = sw_field_arena_alloc_words(p, sw_node(OP_ADD, FLAG_PURE, 0, words, sw_const(1), WIRE_NONE, 0), line);
    unsigned slot = sw_new_slot(p->core);
    sw_write_slot(slot, sw_const(0));
    uint32_t loop = cf_new_label(line), done = cf_new_label(line);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, loop);
    uint16_t i = sw_read_slot(slot);
    uint16_t more = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, i, count, WIRE_NONE, 0);
    sw_node(OP_BRZ, 0, 0, more, WIRE_NONE, WIRE_NONE, done);
    uint16_t offset = sw_node(OP_MUL, FLAG_PURE, 0, i, stride, WIRE_NONE, 0);
    uint16_t entry = sw_array_elem_addr(p, base, offset, line);
    uint16_t request = sw_objc_send(p, NULL, "objectAtIndex:", array, &i, 1);
    if (delivered) request = sw_objc_send(p, NULL, "request", request, NULL, 0);
    uint16_t content = sw_objc_send(p, NULL, "content", request, NULL, 0);
    const char *fields[] = {"identifier", "title", "userInfo"};
    for (int j = 0; j < 3; j++) {
        uint16_t obj = sw_objc_send(p, NULL, fields[j], j ? content : request, NULL, 0);
        SwVal value = json_read_result(p, obj, j == 2 ? info : SW_TYPE_STRING, line);
        sw_require_objc(value.w[0], line);
        for (int k = 0; k < 2; k++)
            sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), entry, WIRE_NONE, value.w[k+1], 16*j + 8*k);
    }
    sw_write_slot(slot, sw_node(OP_ADD, FLAG_PURE, 0, i, sw_const(1), WIRE_NONE, 0));
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, loop);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
    sw_objc_reference(p, array, 0);
    return (SwVal){.type = sw_array_type(p, elem, line), .n = 2, .w = {base, count}};
}

static uint16_t sw_string_array_object(SwiftParser *p, SwVal value, int line);

static uint16_t sw_box_foundation_value(SwiftParser *p, SwVal input, int line);

void sw_notification_set(SwiftParser *p, SwVal target, const char *name, int line) {
    if (!strcmp(name, "sound")) {
        sw_expect_sym(p, ".");
        sw_expect_word(p, "default");
        uint16_t cls = sw_objc_lookup(p, "objc_getClass", "UNNotificationSound");
        uint16_t obj = sw_objc_send(p, "UNNotificationSound", "defaultSound", cls, NULL, 0);
        sw_objc_send(p, NULL, "setSound:", target.w[0], &obj, 1);
    } else if (!strcmp(name, "userInfo")) {
        int type = sw_dict_type(p, SW_TYPE_STRING, sw_type_intern(p, SW_T_ANY, 0, 0), line);
        SwVal value = sw_convert(p, sw_typed_expr(p, type), type, line);
        uint16_t pool = sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPush", '@', ""), NULL, 0);
        uint16_t obj = sw_box_foundation_value(p, value, line);
        sw_require_objc(obj, line);
        sw_objc_send(p, NULL, "setUserInfo:", target.w[0], &obj, 1);
        sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPop", 'v', "@"), &pool, 1);
    } else {
        const char *sel = !strcmp(name, "title") ? "setTitle:" :
                          !strcmp(name, "threadIdentifier") ? "setThreadIdentifier:" : NULL;
        if (!sel) sw_die(line, "unsupported notification property '%s'", name);
        SwVal text = sw_convert(p, sw_expr(p, 1), SW_TYPE_STRING, line);
        uint16_t obj = sw_nsstring_object(p, text, line);
        sw_objc_send(p, NULL, sel, target.w[0], &obj, 1);
        sw_objc_reference(p, obj, 0);
    }
}

static SwVal sw_objc_throwing_unit(SwiftParser *p, uint16_t raw, int line);

static void sw_foundation_label(SwiftParser *p, const char *name) {
    if (p->lex.t.kind != SW_ID || strcmp(p->lex.t.text, name))
        sw_die(p->lex.t.line, "expected %s:", name);
    sw_next(&p->lex);
    sw_expect_sym(p, ":");
}

static SwVal sw_notification_add(SwiftParser *p, uint16_t center, int line) {
    if (!p->awaiting) sw_die(line, "async call requires await");
    sw_expect_sym(p, "(");
    if (sw_accept_sym(p, ".")) sw_expect_word(p, "init");
    else sw_expect_word(p, "UNNotificationRequest");
    sw_expect_sym(p, "(");
    sw_foundation_label(p, "identifier");
    SwVal id = sw_convert(p, sw_expr(p, 1), SW_TYPE_STRING, line);
    sw_expect_sym(p, ",");
    sw_foundation_label(p, "content");
    SwVal content = sw_expr(p, 1);
    if (content.type < 0 || p->types[content.type].kind != SW_T_NOTIFICATION_CONTENT)
        sw_die(line, "expected mutable notification content");
    sw_expect_sym(p, ",");
    sw_foundation_label(p, "trigger");
    int type = sw_type_intern(p, SW_T_OPTIONAL, 0, sw_type_intern(p, SW_T_NOTIFICATION_TRIGGER, 0, 0));
    SwVal trigger = sw_convert(p, sw_typed_expr(p, type), type, line);
    sw_expect_sym(p, ")");
    sw_expect_sym(p, ")");
    uint16_t pool = sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPush", '@', ""), NULL, 0);
    uint16_t cls = sw_objc_lookup(p, "objc_getClass", "UNNotificationRequest");
    uint16_t args[] = {sw_nsstring_object(p, id, line), content.w[0],
                       sw_node(OP_MUX, FLAG_PURE, 0, trigger.w[1], sw_const(0), trigger.w[0], 0)};
    uint16_t request = sw_objc_send(p, "UNNotificationRequest", "requestWithIdentifier:content:trigger:", cls, args, 3);
    sw_objc_reference(p, args[0], 0);
    sw_require_objc(request, line);
    uint16_t context;
    uint16_t block = sw_completion_block(p, &p->object_completion_core, &context, line);
    uint16_t params[] = {request, block};
    sw_objc_send(p, NULL, "addNotificationRequest:withCompletionHandler:", center, params, 2);
    uint16_t error = sw_wait_completion(p, context, line);
    uint16_t ok = sw_node(OP_LNOT, FLAG_PURE | FLAG_BOOL, 0, error, WIRE_NONE, WIRE_NONE, 0);
    sw_objc_reference(p, error, 0);
    sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPop", 'v', "@"), &pool, 1);
    return sw_objc_throwing_unit(p, ok, line);
}

static SwVal sw_event_optional(SwiftParser *p, uint16_t obj, int line) {
    int type = sw_type_intern(p, SW_T_OPTIONAL, 0, sw_named_type(p, "NSEvent"));
    SwVal result = {.type = type, .n = 2, .w = {sw_compare(CC_NE, obj, sw_const(0)), obj}};
    sw_owned_result(p, result, line);
    return result;
}

static SwVal sw_system_member(SwiftParser *p, SwVal v, const char *field, int line) {
    if (p->types[v.type].kind == SW_T_NS_APPLICATION) {
        uint16_t result;
        if (!strcmp(field, "currentEvent")) {
            uint16_t obj = sw_objc_send(p, "NSApplication", field, v.w[0], NULL, 0);
            sw_objc_reference(p, obj, 1);
            return sw_event_optional(p, obj, line);
        }
        if (!strcmp(field, "isActive")) {
            result = sw_objc_send(p, NULL, field, v.w[0], NULL, 0);
        } else if (!strcmp(field, "setActivationPolicy")) {
            sw_expect_sym(p, "(");
            sw_expect_sym(p, ".");
            int policy = !strcmp(p->lex.t.text, "regular") ? 0 :
                         !strcmp(p->lex.t.text, "accessory") ? 1 :
                         !strcmp(p->lex.t.text, "prohibited") ? 2 : -1;
            if (policy < 0) sw_die(line, "unknown application activation policy");
            sw_next(&p->lex);
            sw_expect_sym(p, ")");
            uint16_t arg = sw_const(policy);
            result = sw_objc_send(p, NULL, "setActivationPolicy:", v.w[0], &arg, 1);
        } else if (!strcmp(field, "activate")) {
            sw_expect_sym(p, "(");
            sw_foundation_label(p, "ignoringOtherApps");
            SwVal arg = sw_convert(p, sw_expr(p, 1), SW_TYPE_BOOL, line);
            sw_expect_sym(p, ")");
            sw_objc_send(p, NULL, "activateIgnoringOtherApps:", v.w[0], arg.w, 1);
            return sw_void_value();
        } else if (!strcmp(field, "run")) {
            sw_expect_sym(p, "(");
            sw_expect_sym(p, ")");
            sw_objc_send(p, NULL, "run", v.w[0], NULL, 0);
            return sw_void_value();
        } else sw_die(line, "unsupported NSApplication member '%s'", field);
        return (SwVal){.type = SW_TYPE_BOOL, .n = 1, .w = {sw_actor_norm(result, 1, true)}};
    }
    if (p->types[v.type].kind == SW_T_USER_DEFAULTS && (!strcmp(field, "dictionary") ||
        !strcmp(field, "set") || !strcmp(field, "data") || !strcmp(field, "removeObject")))
        return sw_defaults_member(p, v.w[0], field, line);
    if (p->types[v.type].kind == SW_T_NOTIFICATION_CENTER && !strcmp(field, "add"))
        return sw_notification_add(p, v.w[0], line);
    if (p->types[v.type].kind == SW_T_NOTIFICATION_CENTER &&
        (!strcmp(field, "removePendingNotificationRequests") || !strcmp(field, "removeDeliveredNotifications"))) {
        sw_expect_sym(p, "(");
        sw_expect_word(p, "withIdentifiers");
        sw_expect_sym(p, ":");
        uint16_t ids = sw_string_array_object(p, sw_expr(p, 1), line);
        sw_expect_sym(p, ")");
        sw_objc_send(p, NULL, !strcmp(field, "removePendingNotificationRequests") ?
            "removePendingNotificationRequestsWithIdentifiers:" :
            "removeDeliveredNotificationsWithIdentifiers:", v.w[0], &ids, 1);
        sw_objc_reference(p, ids, 0);
        return sw_void_value();
    }
    if (p->types[v.type].kind == SW_T_NOTIFICATION_CENTER &&
        (!strcmp(field, "pendingNotificationRequests") || !strcmp(field, "deliveredNotifications")))
        return sw_notification_list(p, v.w[0], !strcmp(field, "deliveredNotifications"), line);
    if (p->types[v.type].kind == SW_T_NOTIFICATION_CENTER && !strcmp(field, "notificationSettings")) {
        uint16_t obj = sw_await_object(p, v.w[0], "getNotificationSettingsWithCompletionHandler:", line);
        SwVal settings = {.type = sw_type_intern(p, SW_T_NOTIFICATION_SETTINGS, 0, 0), .n = 1, .w = {obj}};
        sw_owned_result(p, settings, line);
        return settings;
    }
    if (p->types[v.type].kind == SW_T_NOTIFICATION_SETTINGS && !strcmp(field, "authorizationStatus")) {
        int type = sw_named_type(p, "UNAuthorizationStatus");
        return (SwVal){.type = type, .n = 1, .w = {sw_objc_send(p, NULL, "authorizationStatus", v.w[0], NULL, 0)}};
    }
    uint16_t flag;
    if (p->types[v.type].kind == SW_T_NOTIFICATION_CENTER && !strcmp(field, "requestAuthorization"))
        return sw_request_authorization(p, v.w[0], line);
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
    if (sw_is_optional(p, type)) sw_node(OP_BRZ, 0, 0, object, WIRE_NONE, WIRE_NONE, ok);
    sw_node(OP_BRZ, 0, 0, bytes, WIRE_NONE, WIRE_NONE, fail);
    sw_node(OP_BRNZ, 0, 0, fits, WIRE_NONE, WIRE_NONE, ok);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, fail);
    sw_node(OP_BREAKPOINT, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, 0);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, ok);
    uint16_t dst = sw_glob_addr(sw_string_alloc_site(p, p->string_limit, "NSString result", line));
    sw_unpack_bytes(p, dst, bytes, len, line);
    if (sw_is_optional(p, type))
        return (SwVal){.type = type, .n = 3, .w = {sw_compare(CC_NE, object, sw_const(0)), dst, len}};
    return (SwVal){.type = type, .n = 2, .w = {dst, len}};
}


static SwVal sw_owned_calendar_object(SwiftParser *p, int kind, uint16_t obj, int line) {
    sw_require_objc(obj, line);
    SwVal value = {.type = sw_type_intern(p, kind, 0, 0), .n = 1, .w = {obj}};
    sw_owned_result(p, value, line);
    return value;
}

static SwVal sw_date_components(SwiftParser *p, int line) {
    static const char *names[] = {"year", "month", "day", "hour", "minute", "second"};
    static const char *setters[] = {"setYear:", "setMonth:", "setDay:", "setHour:", "setMinute:", "setSecond:"};
    if (!cf_target_darwin() || (g_cf.cli_flags & CLI_VERILOG))
        sw_die(line, "DateComponents requires native macOS");
    uint16_t cls = sw_objc_lookup(p, "objc_getClass", "NSDateComponents");
    uint16_t obj = sw_objc_send(p, "NSObject", "alloc", cls, NULL, 0);
    obj = sw_objc_send(p, NULL, "init", obj, NULL, 0);
    unsigned i = 0;
    sw_expect_sym(p, "(");
    while (!sw_accept_sym(p, ")")) {
        unsigned n = sizeof(names) / sizeof(*names);
        while (i < n && strcmp(names[i], p->lex.t.text)) i++;
        if (i == n) sw_die(line, "unsupported or out-of-order DateComponents argument '%s'", p->lex.t.text);
        sw_foundation_label(p, names[i]);
        int type = sw_type_intern(p, SW_T_OPTIONAL, 0, SW_TYPE_INT);
        SwVal value = sw_convert(p, sw_expr(p, 1), type, line);
        uint16_t arg = sw_node(OP_MUX, FLAG_PURE, 0, value.w[1], sw_const(INT64_MAX), value.w[0], 0);
        sw_objc_send(p, NULL, setters[i++], obj, &arg, 1);
        if (!sw_accept_sym(p, ",")) {
            sw_expect_sym(p, ")");
            break;
        }
    }
    return sw_owned_calendar_object(p, SW_T_DATE_COMPONENTS, obj, line);
}

static SwVal sw_gregorian_calendar(SwiftParser *p, int line) {
    sw_foundation_label(p, "identifier");
    sw_expect_sym(p, ".");
    sw_expect_word(p, "gregorian");
    sw_expect_sym(p, ")");
    uint16_t cls = sw_objc_lookup(p, "objc_getClass", "NSCalendar");
    uint16_t cal = sw_objc_send(p, "NSObject", "alloc", cls, NULL, 0);
    uint16_t id = sw_nsstring_object(p, sw_string_value(p, "gregorian", 9, line), line);
    cal = sw_objc_send(p, NULL, "initWithCalendarIdentifier:", cal, &id, 1);
    sw_objc_reference(p, id, 0);
    return sw_owned_calendar_object(p, SW_T_CALENDAR, cal, line);
}

static SwVal sw_fixed_zone(SwiftParser *p, int line) {
    sw_expect_sym(p, "(");
    sw_foundation_label(p, "secondsFromGMT");
    SwVal offset = sw_convert(p, sw_expr(p, 1), SW_TYPE_INT, line);
    sw_expect_sym(p, ")");
    uint16_t cls = sw_objc_lookup(p, "objc_getClass", "NSTimeZone");
    uint16_t obj = sw_objc_send(p, "NSTimeZone", "timeZoneForSecondsFromGMT:", cls, offset.w, 1);
    sw_objc_reference(p, obj, 1);
    int zone = sw_type_intern(p, SW_T_TIME_ZONE, 0, 0);
    SwVal value = {.type = sw_type_intern(p, SW_T_OPTIONAL, 0, zone), .n = 2,
                   .w = {sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE, obj, sw_const(0), WIRE_NONE, 0), obj}};
    sw_owned_result(p, value, line);
    return value;
}

SwVal sw_calendar_zone(SwiftParser *p, SwVal cal, SwVal zone, int line) {
    if (zone.type < 0 || p->types[zone.type].kind != SW_T_TIME_ZONE) sw_die(line, "expected TimeZone");
    /* Calendar is a Swift value even though its backing object is mutable. */
    uint16_t copy = sw_objc_send(p, NULL, "copy", cal.w[0], NULL, 0);
    sw_objc_send(p, NULL, "setTimeZone:", copy, zone.w, 1);
    return sw_owned_calendar_object(p, SW_T_CALENDAR, copy, line);
}

static SwVal sw_calendar_trigger(SwiftParser *p, int line) {
    sw_expect_sym(p, "(");
    sw_foundation_label(p, "dateMatching");
    SwVal components = sw_expr(p, 1);
    if (components.type < 0 || p->types[components.type].kind != SW_T_DATE_COMPONENTS)
        sw_die(line, "expected DateComponents");
    sw_expect_sym(p, ",");
    sw_foundation_label(p, "repeats");
    SwVal repeats = sw_convert(p, sw_expr(p, 1), SW_TYPE_BOOL, line);
    sw_expect_sym(p, ")");
    uint16_t args[] = {components.w[0], repeats.w[0]};
    sw_load_framework(p, "/System/Library/Frameworks/UserNotifications.framework", line);
    uint16_t cls = sw_objc_lookup(p, "objc_getClass", "UNCalendarNotificationTrigger");
    uint16_t obj = sw_objc_send(p, "UNCalendarNotificationTrigger",
                                "triggerWithDateMatchingComponents:repeats:", cls, args, 2);
    sw_objc_reference(p, obj, 1);
    return sw_owned_calendar_object(p, SW_T_NOTIFICATION_TRIGGER, obj, line);
}

SwVal sw_current_calendar(SwiftParser *p, int line) {
    if (!cf_target_darwin() || (g_cf.cli_flags & CLI_VERILOG))
        sw_die(line, "Calendar.current requires native macOS");
    uint16_t pool = sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPush", '@', ""), NULL, 0);
    uint16_t cls = sw_objc_lookup(p, "objc_getClass", "NSCalendar");
    uint16_t cal = sw_objc_send(p, "NSCalendar", "currentCalendar", cls, NULL, 0);
    sw_objc_reference(p, cal, 1);
    sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPop", 'v', "@"), &pool, 1);
    SwVal value = {.type = sw_type_intern(p, SW_T_CALENDAR, 0, 0), .n = 1, .w = {cal}};
    sw_owned_result(p, value, line);
    return value;
}

static uint16_t sw_nsdate(SwiftParser *p, SwVal value, int line) {
    if (value.type < 0 || p->types[value.type].kind != SW_T_DATE) sw_die(line, "expected Date");
    uint16_t cls = sw_objc_lookup(p, "objc_getClass", "NSDate");
    uint16_t seconds = sw_double_bits(p, value.w[0], 1);
    return sw_objc_send(p, "NSDate", "dateWithTimeIntervalSinceReferenceDate:", cls, &seconds, 1);
}

/* NSCalendarUnit bit positions from CFCalendar.h. */
static uint16_t sw_calendar_unit(SwiftParser *p, int line) {
    static const char *names[] = {[2] = "year", "month", "day", "hour", "minute", "second",
                                  [13] = "weekOfYear", [20] = "calendar", [21] = "timeZone"};
    sw_expect_sym(p, ".");
    for (unsigned i = 0; i < sizeof(names) / sizeof(*names); i++) {
        if (names[i] && !strcmp(names[i], p->lex.t.text)) {
            sw_next(&p->lex);
            return sw_const(1 << i);
        }
    }
    sw_die(line, "unsupported Calendar component '%s'", p->lex.t.text);
    return WIRE_NONE;
}

static uint16_t sw_date_seconds(SwiftParser *p, uint16_t date) {
    uint16_t seconds = sw_objc_send(p, NULL, "timeIntervalSinceReferenceDate", date, NULL, 0);
    return sw_double_bits(p, seconds, 0);
}

static SwVal sw_calendar_member(SwiftParser *p, SwVal cal, const char *name, int line) {
    if (!strcmp(name, "timeZone")) {
        uint16_t pool = sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPush", '@', ""), NULL, 0);
        uint16_t zone = sw_objc_send(p, NULL, "timeZone", cal.w[0], NULL, 0);
        sw_objc_reference(p, zone, 1);
        sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPop", 'v', "@"), &pool, 1);
        SwVal value = {.type = sw_type_intern(p, SW_T_TIME_ZONE, 0, 0), .n = 1, .w = {zone}};
        sw_owned_result(p, value, line);
        return value;
    }
    if (!strcmp(name, "dateComponents")) {
        sw_expect_sym(p, "(");
        sw_expect_sym(p, "[");
        uint16_t units = sw_const(0);
        while (!sw_accept_sym(p, "]")) {
            units = sw_node(OP_OR, FLAG_PURE, 0, units, sw_calendar_unit(p, line), WIRE_NONE, 0);
            if (!sw_accept_sym(p, ",")) {
                sw_expect_sym(p, "]");
                break;
            }
        }
        sw_expect_sym(p, ",");
        sw_foundation_label(p, "from");
        SwVal date = sw_expr(p, 1);
        sw_expect_sym(p, ")");
        uint16_t args[] = {units, sw_nsdate(p, date, line)};
        uint16_t obj = sw_objc_send(p, NULL, "components:fromDate:", cal.w[0], args, 2);
        sw_objc_reference(p, obj, 1);
        return sw_owned_calendar_object(p, SW_T_DATE_COMPONENTS, obj, line);
    }
    if (!strcmp(name, "dateInterval")) {
        sw_expect_sym(p, "(");
        sw_foundation_label(p, "of");
        uint16_t unit = sw_calendar_unit(p, line);
        sw_expect_sym(p, ",");
        sw_foundation_label(p, "for");
        SwVal date = sw_expr(p, 1);
        sw_expect_sym(p, ")");
        uint16_t pool = sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPush", '@', ""), NULL, 0);
        uint16_t start = sw_stack_buffer(p, 8), duration = sw_stack_buffer(p, 8);
        sw_node(OP_MEM_ST, 0, MEM_I64, start, WIRE_NONE, sw_const(0), 0);
        sw_node(OP_MEM_ST, 0, MEM_I64, duration, WIRE_NONE, sw_const(0), 0);
        uint16_t args[] = {unit, start, duration, sw_nsdate(p, date, line)};
        uint16_t ok = sw_objc_send(p, NULL, "rangeOfUnit:startDate:interval:forDate:", cal.w[0], args, 4);
        uint16_t first = sw_node(OP_MEM_LD, 0, MEM_I64, start, WIRE_NONE, WIRE_NONE, 0);
        uint16_t seconds = sw_date_seconds(p, first);
        uint16_t length = sw_node(OP_MEM_LD, 0, MEM_I64, duration, WIRE_NONE, WIRE_NONE, 0);
        sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPop", 'v', "@"), &pool, 1);
        int type = sw_type_intern(p, SW_T_DATE_INTERVAL, 0, 0);
        return (SwVal){.type = sw_type_intern(p, SW_T_OPTIONAL, 0, type), .n = 3,
                       .w = {sw_actor_norm(ok, 1, true), seconds, length}};
    }
    int adding = !strcmp(name, "date");
    if (adding || !strcmp(name, "component")) {
        sw_expect_sym(p, "(");
        if (adding) sw_foundation_label(p, "byAdding");
        uint16_t unit = sw_calendar_unit(p, line);
        sw_expect_sym(p, ",");
        uint16_t amount = WIRE_NONE;
        if (adding) {
            sw_foundation_label(p, "value");
            amount = sw_int_wire(p, sw_expr(p, 1), "calendar offset", line);
            sw_expect_sym(p, ",");
        }
        sw_foundation_label(p, adding ? "to" : "from");
        SwVal date = sw_expr(p, 1);
        sw_expect_sym(p, ")");
        uint16_t pool = sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPush", '@', ""), NULL, 0);
        uint16_t obj = sw_nsdate(p, date, line);
        SwVal result;
        if (adding) {
            uint16_t args[] = {unit, amount, obj, sw_const(0)};
            uint16_t next = sw_objc_send(p, NULL, "dateByAddingUnit:value:toDate:options:", cal.w[0], args, 4);
            result = (SwVal){.type = sw_type_intern(p, SW_T_OPTIONAL, 0, date.type), .n = 2,
                .w = {sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE, next, sw_const(0), WIRE_NONE, 0),
                      sw_date_seconds(p, next)}};
        } else {
            uint16_t args[] = {unit, obj};
            result = (SwVal){.type = SW_TYPE_INT, .n = 1,
                .w = {sw_objc_send(p, NULL, "component:fromDate:", cal.w[0], args, 2)}};
        }
        sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPop", 'v', "@"), &pool, 1);
        return result;
    }
    if (strcmp(name, "isDate")) sw_die(line, "unsupported Calendar member '%s'", name);
    sw_expect_sym(p, "(");
    SwVal first = sw_expr(p, 1);
    sw_expect_sym(p, ",");
    sw_foundation_label(p, "inSameDayAs");
    SwVal second = sw_expr(p, 1);
    sw_expect_sym(p, ")");
    uint16_t pool = sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPush", '@', ""), NULL, 0);
    uint16_t args[] = {sw_nsdate(p, first, line), sw_nsdate(p, second, line)};
    uint16_t same = sw_objc_send(p, NULL, "isDate:inSameDayAsDate:", cal.w[0], args, 2);
    sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPop", 'v', "@"), &pool, 1);
    return (SwVal){.type = SW_TYPE_BOOL, .n = 1, .w = {sw_actor_norm(same, 1, true)}};
}

void sw_formatter_set(SwiftParser *p, SwVal formatter, const char *name, SwVal value, int line) {
    const char *selector = NULL;
    int string = !strcmp(name, "dateFormat");
    if (string && value.type == SW_TYPE_STRING) selector = "setDateFormat:";
    if (!strcmp(name, "calendar") && value.type >= 0 && p->types[value.type].kind == SW_T_CALENDAR)
        selector = "setCalendar:";
    if (!strcmp(name, "timeZone") && value.type >= 0 && p->types[value.type].kind == SW_T_TIME_ZONE)
        selector = "setTimeZone:";
    if (!strcmp(name, "locale") && value.type >= 0 && p->types[value.type].kind == SW_T_LOCALE)
        selector = "setLocale:";
    if (p->types[formatter.type].ref && strcmp(name, "timeZone"))
        selector = !strcmp(name, "formatOptions") ? "setFormatOptions:" : NULL;
    if (!selector) sw_die(line, "unsupported DateFormatter assignment to '%s'", name);
    uint16_t pool = sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPush", '@', ""), NULL, 0);
    uint16_t arg = string ? sw_nsstring_object(p, value, line) : value.w[0];
    sw_objc_send(p, NULL, selector, formatter.w[0], &arg, 1);
    if (string) sw_objc_reference(p, arg, 0);
    sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPop", 'v', "@"), &pool, 1);
}

static SwVal sw_localized_date(SwiftParser *p, SwVal value, int line) {
    sw_expect_sym(p, "(");
    sw_foundation_label(p, "date");
    sw_expect_sym(p, ".");
    sw_expect_word(p, "abbreviated");
    sw_expect_sym(p, ",");
    sw_foundation_label(p, "time");
    sw_expect_sym(p, ".");
    sw_expect_word(p, "shortened");
    sw_expect_sym(p, ")");
    uint16_t pool = sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPush", '@', ""), NULL, 0);
    uint16_t cls = sw_objc_lookup(p, "objc_getClass", "NSDateFormatter");
    /* Medium date and short time use the current locale and time zone. */
    uint16_t args[] = {sw_nsdate(p, value, line), sw_const(2), sw_const(1)};
    uint16_t result = sw_objc_send(p, "NSDateFormatter", "localizedStringFromDate:dateStyle:timeStyle:", cls, args, 3);
    SwVal text = sw_nsstring_copy(p, result, SW_TYPE_STRING, line);
    sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPop", 'v', "@"), &pool, 1);
    return text;
}

static SwVal sw_formatter_apply(SwiftParser *p, uint16_t fmt, SwVal input, int parse, int throws, int line) {
    SwVal result;
    if (parse) {
        uint16_t text = sw_nsstring_object(p, sw_convert(p, input, SW_TYPE_STRING, line), line);
        uint16_t date = sw_objc_send(p, NULL, "dateFromString:", fmt, &text, 1);
        sw_objc_reference(p, text, 0);
        int type = sw_type_intern(p, SW_T_DATE, 0, 0);
        result = (SwVal){.type = sw_type_intern(p, throws ? SW_T_EFFECT_RESULT : SW_T_OPTIONAL, throws ? SW_THROWS : 0, type), .n = 2,
                         .w = {sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE, date, sw_const(0), WIRE_NONE, 0),
                               sw_date_seconds(p, date)}};
    } else {
        uint16_t date = sw_nsdate(p, input, line);
        uint16_t text = sw_objc_send(p, NULL, "stringFromDate:", fmt, &date, 1);
        result = sw_nsstring_copy(p, text, SW_TYPE_STRING, line);
    }
    return result;
}

SwVal sw_iso_options(SwiftParser *p, int line) {
    int flags = 0;
    int list = sw_accept_sym(p, "[");
    while (!list || strcmp(p->lex.t.text, "]")) {
        sw_expect_sym(p, ".");
        if (!strcmp(p->lex.t.text, "withInternetDateTime")) flags |= 0x773;
        else if (!strcmp(p->lex.t.text, "withFractionalSeconds")) flags |= 0x800;
        else if (!strcmp(p->lex.t.text, "withFullDate")) flags |= 0x113;
        else if (!strcmp(p->lex.t.text, "withFullTime")) flags |= 0x660;
        else sw_die(line, "unsupported ISO8601 format option");
        sw_next(&p->lex);
        if (!list || !sw_accept_sym(p, ",")) break;
    }
    if (list) sw_expect_sym(p, "]");
    return (SwVal){.type = sw_type_intern(p, SW_T_ISO_OPTIONS, 0, 0), .n = 1, .w = {sw_const(flags)}};
}

static SwVal sw_format_date(SwiftParser *p, SwVal formatter, const char *field, int line) {
    if (p->types[formatter.type].ref && !strcmp(field, "formatOptions")) {
        uint16_t flags = sw_objc_send(p, NULL, field, formatter.w[0], NULL, 0);
        if (!sw_accept_sym(p, "."))
            return (SwVal){.type = sw_type_intern(p, SW_T_ISO_OPTIONS, 0, 0), .n = 1, .w = {flags}};
        sw_expect_word(p, "insert");
        sw_expect_sym(p, "(");
        SwVal member = sw_iso_options(p, line);
        sw_expect_sym(p, ")");
        SwVal updated = member;
        updated.w[0] = sw_node(OP_OR, FLAG_PURE, 0, flags, member.w[0], WIRE_NONE, 0);
        sw_formatter_set(p, formatter, field, updated, line);
        int types[] = {SW_TYPE_BOOL, member.type};
        char labels[][48] = {"inserted", "memberAfterInsert"};
        uint16_t changed = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE, flags, updated.w[0], WIRE_NONE, 0);
        return (SwVal){.type = sw_tuple_type(p, types, labels, 2, line), .n = 2,
                       .w = {changed, member.w[0]}};
    }
    int parse = !strcmp(field, "date");
    if (!parse && strcmp(field, "string")) sw_die(line, "unsupported DateFormatter member '%s'", field);
    sw_expect_sym(p, "(");
    sw_foundation_label(p, "from");
    SwVal value = sw_expr(p, 1);
    sw_expect_sym(p, ")");
    uint16_t pool = sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPush", '@', ""), NULL, 0);
    SwVal result = sw_formatter_apply(p, formatter.w[0], value, parse, 0, line);
    sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPop", 'v', "@"), &pool, 1);
    return result;
}

static SwVal sw_home_directory(SwiftParser *p, int line) {
    if (!cf_target_darwin() || (g_cf.cli_flags & CLI_VERILOG))
        sw_die(line, "NSHomeDirectory requires native macOS");
    uint16_t pool = sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPush", '@', ""), NULL, 0);
    uint16_t home = sw_call_import(p, cf_objc_extern("NSHomeDirectory", '@', ""), NULL, 0);
    SwVal value = sw_nsstring_copy(p, home, SW_TYPE_STRING, line);
    sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPop", 'v', "@"), &pool, 1);
    return value;
}

static uint16_t sw_foundation_url(SwiftParser *p, SwVal value, int line);
static SwVal sw_objc_throwing_unit(SwiftParser *p, uint16_t raw, int line);

static SwVal sw_file_argument(SwiftParser *p, const char *label, int line) {
    sw_foundation_label(p, label);
    SwVal value = sw_expr(p, 1);
    if (value.type < 0 || p->types[value.type].kind != SW_T_URL)
        sw_die(line, "expected file URL");
    return value;
}

/* Plain try can propagate the NSError to a catch across a call boundary.
 * try? and try! only inspect success and need no NSError out parameter. */
static uint16_t sw_file_error_out(SwiftParser *p) {
    if (p->try_mode != 3) return sw_const(0);
    uint16_t out = sw_stack_buffer(p, 8);
    sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), out, WIRE_NONE, sw_const(0), 0);
    return out;
}

static uint16_t sw_file_status(SwiftParser *p, uint16_t ok, uint16_t out, int line) {
    if (p->try_mode != 3) return ok;
    unsigned slot = sw_new_slot(p->core);
    sw_write_slot(slot, ok);
    uint32_t done = cf_new_label(line);
    sw_node(OP_BRNZ, 0, 0, ok, WIRE_NONE, WIRE_NONE, done);
    uint16_t error = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), out, WIRE_NONE, WIRE_NONE, 0);
    uint16_t domain = sw_objc_send(p, NULL, "domain", error, NULL, 0);
    uint16_t cocoa = sw_nsstring_object(p, sw_string_value(p, "NSCocoaErrorDomain", 18, line), line);
    uint16_t match = sw_objc_send(p, NULL, "isEqualToString:", domain, &cocoa, 1);
    sw_objc_reference(p, cocoa, 0);
    sw_node(OP_BRZ, 0, 0, match, WIRE_NONE, WIRE_NONE, done);
    uint16_t code = sw_objc_send(p, NULL, "code", error, NULL, 0);
    SwVal value = {.type = sw_type_intern(p, SW_T_COCOA_ERROR, 0, 0), .n = 1, .w = {code}};
    sw_write_slot(slot, sw_error_status(p, value, line));
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
    return sw_read_slot(slot);
}

static SwVal sw_file_unit(SwiftParser *p, uint16_t raw, uint16_t out, uint16_t pool, int line) {
    uint16_t status = sw_file_status(p, sw_actor_norm(raw, 1, true), out, line);
    sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPop", 'v', "@"), &pool, 1);
    int unit = sw_type_intern(p, SW_T_UNIT, 0, 0);
    int result = sw_type_intern(p, SW_T_EFFECT_RESULT, SW_THROWS, unit);
    SwVal value = {.type = result, .n = 2, .w = {status, sw_const(0)}};
    return sw_effect_result(p, value, p->try_mode, line);
}

static SwVal sw_native_bytes_optional(SwiftParser *p, uint16_t obj, int text, int line) {
    uint16_t encoding = sw_const(4);
    uint16_t len = text ? sw_objc_send(p, NULL, "lengthOfBytesUsingEncoding:", obj, &encoding, 1)
                        : sw_objc_send(p, NULL, "length", obj, NULL, 0);
    uint16_t bytes = sw_objc_send(p, NULL, text ? "UTF8String" : "bytes", obj, NULL, 0);
    uint16_t dst = sw_field_arena_alloc_words(p, sw_node(OP_MUX, FLAG_PURE, 0, len, sw_const(1), len, 0), line);
    sw_unpack_bytes(p, dst, bytes, len, line);
    uint16_t ok = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE, obj, sw_const(0), WIRE_NONE, 0);
    int type = text ? SW_TYPE_STRING : sw_type_intern(p, SW_T_DATA, 0, 0);
    return (SwVal){.type = sw_type_intern(p, SW_T_OPTIONAL, 0, type), .n = 3, .w = {ok, dst, len}};
}

/* Store UTType by canonical identifier. No autoreleased object crosses
 * the pool boundary, including the nil result of a failed lookup. */
static SwVal sw_uniform_type(SwiftParser *p, SwVal input, int mime, int property, int line) {
    uint16_t pool = sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPush", '@', ""), NULL, 0);
    sw_load_framework(p, "/System/Library/Frameworks/UniformTypeIdentifiers.framework", line);
    uint16_t cls = sw_objc_lookup(p, "objc_getClass", "UTType");
    sw_require_objc(cls, line);
    input.type = SW_TYPE_STRING;
    uint16_t str = sw_nsstring_object(p, input, line);
    uint16_t type = sw_objc_send(p, "UTType", mime ? "typeWithMIMEType:" : "typeWithIdentifier:", cls, &str, 1);
    sw_objc_send(p, NULL, "release", str, NULL, 0);
    uint16_t value = sw_objc_send(p, NULL, property ? "preferredMIMEType" : "identifier", type, NULL, 0);
    SwVal result = sw_native_bytes_optional(p, value, 1, line);
    if (!property) result.type = sw_type_intern(p, SW_T_OPTIONAL, 0, sw_named_type(p, "UTType"));
    sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPop", 'v', "@"), &pool, 1);
    return result;
}

static SwVal sw_base64_data(SwiftParser *p, int line) {
    sw_foundation_label(p, "base64Encoded");
    SwVal input = sw_convert(p, sw_expr(p, 1), SW_TYPE_STRING, line);
    sw_expect_sym(p, ")");
    uint16_t cls = sw_objc_lookup(p, "objc_getClass", "NSData");
    uint16_t obj = sw_objc_send(p, "NSObject", "alloc", cls, NULL, 0);
    uint16_t args[] = {sw_nsstring_object(p, input, line), sw_const(0)};
    obj = sw_objc_send(p, NULL, "initWithBase64EncodedString:options:", obj, args, 2);
    sw_objc_reference(p, args[0], 0);
    SwVal data = sw_native_bytes_optional(p, obj, 0, line);
    sw_objc_reference(p, obj, 0);
    return data;
}

static SwVal sw_file_bytes_result(SwiftParser *p, uint16_t obj, uint16_t pool, uint16_t error, int text, int line) {
    SwVal out = sw_native_bytes_optional(p, obj, text, line);
    out.w[0] = sw_file_status(p, out.w[0], error, line);
    sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPop", 'v', "@"), &pool, 1);
    out.type = sw_type_intern(p, SW_T_EFFECT_RESULT, SW_THROWS, p->types[out.type].inner);
    return sw_effect_result(p, out, p->try_mode, line);
}

static SwVal sw_data_file(SwiftParser *p, const SwVal *data, int text, int line) {
    if (!cf_target_darwin() || (g_cf.cli_flags & CLI_VERILOG))
        sw_die(line, "Data file access requires native macOS");
    if (data) sw_expect_sym(p, "(");
    int by_path = text && !data && p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "contentsOfFile");
    SwVal file;
    if (by_path) {
        sw_foundation_label(p, "contentsOfFile");
        file = sw_convert(p, sw_expr(p, 1), SW_TYPE_STRING, line);
    } else {
        file = sw_file_argument(p, data ? "to" : "contentsOf", line);
    }
    uint16_t options = sw_const(0);
    if (text) {
        if (data) {
            sw_expect_sym(p, ",");
            sw_foundation_label(p, "atomically");
            options = sw_bool_wire(p, sw_expr(p, 1), "atomically", line);
        }
        sw_expect_sym(p, ",");
        sw_foundation_label(p, "encoding");
        sw_expect_sym(p, ".");
        sw_expect_word(p, "utf8");
    }
    if (!text && sw_accept_sym(p, ",")) {
        sw_foundation_label(p, "options");
        int list = sw_accept_sym(p, "["), flags = 0;
        while (!list || strcmp(p->lex.t.text, "]")) {
            sw_expect_sym(p, ".");
            if (data && !strcmp(p->lex.t.text, "atomic")) flags |= 1;
            else if (!data && !strcmp(p->lex.t.text, "mappedIfSafe")) flags |= 1;
            else if (!data && !strcmp(p->lex.t.text, "uncached")) flags |= 2;
            else if (!data && !strcmp(p->lex.t.text, "alwaysMapped")) flags |= 8;
            else sw_die(line, "unsupported Data file option");
            sw_next(&p->lex);
            if (!list || !sw_accept_sym(p, ",")) break;
        }
        if (list) sw_expect_sym(p, "]");
        options = sw_const(flags);
    }
    sw_expect_sym(p, ")");
    uint16_t pool = sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPush", '@', ""), NULL, 0);
    uint16_t cls = sw_objc_lookup(p, "objc_getClass", text && !data ? "NSString" : "NSData");
    uint16_t url;
    if (by_path) {
        uint16_t path = sw_nsstring_object(p, file, line);
        uint16_t nsurl = sw_objc_lookup(p, "objc_getClass", "NSURL");
        url = sw_objc_send(p, "NSURL", "fileURLWithPath:", nsurl, &path, 1);
        sw_objc_reference(p, path, 0);
    } else {
        url = sw_foundation_url(p, file, line);
    }
    uint16_t args[] = {url, text && !data ? sw_const(4) : options, sw_file_error_out(p)};
    if (data) {
        uint16_t bytes[] = {sw_packed_bytes(p, *data, 0, line), data->w[1]};
        uint16_t obj = sw_objc_send(p, "NSData", "dataWithBytes:length:", cls, bytes, 2);
        uint16_t raw = sw_objc_send(p, NULL, "writeToURL:options:error:", obj, args, 3);
        return sw_file_unit(p, raw, args[2], pool, line);
    }
    uint16_t obj = text ? sw_objc_send(p, "NSString", "stringWithContentsOfURL:encoding:error:", cls, args, 3)
                        : sw_objc_send(p, "NSData", "dataWithContentsOfURL:options:error:", cls, args, 3);
    return sw_file_bytes_result(p, obj, pool, args[2], text, line);
}

static SwVal sw_copy_foundation_entries(SwiftParser *p, uint16_t keys, uint16_t env, int urls, int line);

static uint16_t sw_permission_attributes(SwiftParser *p, uint16_t mode, uint32_t done) {
    /* Never fall back to default permissions when the key is unavailable. */
    static const char name[] = "NSFilePosixPermissions";
    uint32_t off = cf_store_literal(name, sizeof(name));
    uint16_t lookup[] = {sw_const(-2), sw_node(OP_STR_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, off)};
    uint16_t symbol = sw_call_import(p, cf_objc_extern("dlsym", '@', "@*"), lookup, 2);
    sw_node(OP_BRZ, 0, 0, symbol, WIRE_NONE, WIRE_NONE, done);
    uint16_t key = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), symbol, WIRE_NONE, WIRE_NONE, 0);
    uint16_t num = sw_objc_lookup(p, "objc_getClass", "NSNumber");
    uint16_t pair[] = {sw_objc_send(p, "NSNumber", "numberWithLong:", num, &mode, 1), key};
    uint16_t cls = sw_objc_lookup(p, "objc_getClass", "NSDictionary");
    uint16_t attributes = sw_objc_send(p, "NSDictionary", "dictionaryWithObject:forKey:", cls, pair, 2);
    sw_node(OP_BRZ, 0, 0, attributes, WIRE_NONE, WIRE_NONE, done);
    return attributes;
}

static uint16_t sw_creation_permissions(SwiftParser *p, int line) {
    uint16_t mode = WIRE_NONE;
    if (sw_accept_sym(p, ",")) {
        sw_foundation_label(p, "attributes");
        if (sw_accept_sym(p, "[")) {
            if (!sw_accept_sym(p, ":")) {
                sw_expect_sym(p, ".");
                sw_expect_word(p, "posixPermissions");
                sw_expect_sym(p, ":");
                mode = sw_int_wire(p, sw_expr(p, 1), "posixPermissions", line);
            }
            sw_expect_sym(p, "]");
        } else sw_expect_word(p, "nil");
    }
    return mode;
}

static SwVal sw_create_file(SwiftParser *p, SwVal manager, int line) {
    sw_expect_sym(p, "(");
    sw_foundation_label(p, "atPath");
    SwVal path = sw_convert(p, sw_expr(p, 1), SW_TYPE_STRING, line);
    sw_expect_sym(p, ",");
    sw_foundation_label(p, "contents");
    SwVal data = sw_expr(p, 1);
    int type = sw_type_intern(p, SW_T_DATA, 0, 0);
    if (data.type != SW_TYPE_NIL && data.type != type && data.type != sw_type_intern(p, SW_T_OPTIONAL, 0, type))
        sw_die(line, "createFile contents must be Data?");
    uint16_t mode = sw_creation_permissions(p, line);
    sw_expect_sym(p, ")");
    uint16_t pool = sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPush", '@', ""), NULL, 0);
    unsigned result = sw_new_slot(p->core);
    sw_write_slot(result, sw_const(0));
    uint32_t done = cf_new_label(line);
    uint16_t attributes = sw_const(0);
    if (mode != WIRE_NONE) {
        attributes = sw_permission_attributes(p, mode, done);
    }
    uint16_t contents = sw_const(0);
    if (data.type != SW_TYPE_NIL) {
        int optional = data.type != type;
        SwVal payload = optional ? sw_optional_payload(p, data, line) : data;
        uint16_t cls = sw_objc_lookup(p, "objc_getClass", "NSData");
        uint16_t bytes[] = {sw_packed_bytes(p, payload, 0, line), payload.w[1]};
        contents = sw_objc_send(p, "NSData", "dataWithBytes:length:", cls, bytes, 2);
        if (optional) contents = sw_node(OP_MUX, FLAG_PURE, 0, contents, sw_const(0), data.w[0], 0);
    }
    uint16_t args[] = {sw_nsstring_object(p, path, line), contents, attributes};
    sw_write_slot(result, sw_objc_send(p, NULL, "createFileAtPath:contents:attributes:", manager.w[0], args, 3));
    sw_objc_reference(p, args[0], 0);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
    sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPop", 'v', "@"), &pool, 1);
    return (SwVal){.type = SW_TYPE_BOOL, .n = 1, .w = {sw_read_slot(result)}};
}

static SwVal sw_file_attribute(SwiftParser *p, uint16_t attrs, int line) {
    sw_expect_sym(p, "[");
    sw_expect_sym(p, ".");
    static const char *names[] = {"modificationDate", "type", "size", "posixPermissions", "systemFileNumber"};
    static const char *keys[] = {"NSFileModificationDate", "NSFileType", "NSFileSize", "NSFilePosixPermissions",
                                 "NSFileSystemFileNumber"};
    int index = 0;
    while (index < 5 && strcmp(p->lex.t.text, names[index])) index++;
    if (index == 5) sw_die(line, "unsupported file attribute '%s'", p->lex.t.text);
    sw_next(&p->lex);
    sw_expect_sym(p, "]");
    sw_expect_word(p, "as");
    sw_expect_sym(p, "?");
    sw_expect_word(p, index == 0 ? "Date" : index == 1 ? "FileAttributeType" : "NSNumber");
    uint16_t key = sw_nsstring_object(p, sw_string_value(p, keys[index], strlen(keys[index]), line), line);
    uint16_t obj = sw_objc_send(p, NULL, "objectForKey:", attrs, &key, 1);
    sw_objc_reference(p, key, 0);
    uint16_t has = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE, obj, sw_const(0), WIRE_NONE, 0);
    int type;
    uint16_t value;
    if (!index) {
        type = sw_type_intern(p, SW_T_DATE, 0, 0);
        value = sw_date_seconds(p, obj);
    } else if (index == 1) {
        SwEnum *en = sw_enum_find(p, "FileAttributeType");
        if (!en || !en->string_raw) sw_die(line, "expected FileAttributeType");
        type = en->type_id;
        value = sw_const(en->cases[en->ncases - 1].value);
        for (int i = 0; i < en->ncases - 1; i++) {
            SwEnumCase *ec = &en->cases[i];
            uint16_t raw = sw_nsstring_object(p, sw_string_value(p, ec->raw, ec->raw_len, line), line);
            uint16_t equal = sw_objc_send(p, NULL, "isEqualToString:", obj, &raw, 1);
            value = sw_node(OP_MUX, FLAG_PURE, 0, sw_const(ec->value), value, equal, 0);
            sw_objc_reference(p, raw, 0);
        }
    } else {
        type = sw_type_intern(p, SW_T_ATTRIBUTE_NUMBER, 0, 0);
        value = sw_objc_send(p, NULL, "longValue", obj, NULL, 0);
    }
    return (SwVal){.type = sw_type_intern(p, SW_T_OPTIONAL, 0, type), .n = 2, .w = {has, value}};
}

static uint16_t sw_objc_new(SwiftParser *p, const char *name);

static uint16_t sw_resource_keys(SwiftParser *p, int set, int line) {
    if (!set && p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "nil")) {
        sw_next(&p->lex);
        return sw_const(0);
    }
    int key = p->resource_key_type;
    if (!key) sw_die(line, "expected URLResourceKey");
    int type = set ? sw_set_type(p, key, line) : sw_array_type(p, key, line);
    SwVal input = sw_convert(p, sw_typed_expr(p, type), type, line);
    uint16_t array = sw_objc_new(p, "NSMutableArray");
    unsigned index = sw_new_slot(p->core);
    sw_write_slot(index, sw_const(0));
    uint32_t loop = cf_new_label(line), done = cf_new_label(line);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, loop);
    uint16_t i = sw_read_slot(index);
    uint16_t more = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, i, input.w[1], WIRE_NONE, 0);
    sw_node(OP_BRZ, 0, 0, more, WIRE_NONE, WIRE_NONE, done);
    uint16_t addr = sw_array_elem_addr(p, input.w[0], i, line);
    SwVal item = {.type = key, .n = 1, .w = {sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), addr, WIRE_NONE, WIRE_NONE, 0)}};
    uint16_t raw = sw_nsstring_object(p, sw_enum_raw_string(p, item, line), line);
    sw_objc_send(p, NULL, "addObject:", array, &raw, 1);
    sw_objc_reference(p, raw, 0);
    sw_write_slot(index, sw_node(OP_ADD, FLAG_PURE, 0, i, sw_const(1), WIRE_NONE, 0));
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, loop);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
    return array;
}

static SwVal sw_resource_values(SwiftParser *p, SwVal url, int line) {
    sw_expect_sym(p, "(");
    sw_foundation_label(p, "forKeys");
    uint16_t keys = sw_resource_keys(p, 1, line);
    sw_expect_sym(p, ")");
    uint16_t pool = sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPush", '@', ""), NULL, 0);
    uint16_t args[] = {keys, sw_file_error_out(p)};
    uint16_t dict = sw_objc_send(p, NULL, "resourceValuesForKeys:error:", sw_foundation_url(p, url, line), args, 2);
    sw_objc_reference(p, keys, 0);
    uint16_t ok = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE, dict, sw_const(0), WIRE_NONE, 0);
    int type = sw_named_type(p, "URLResourceValues");
    int effect = sw_type_intern(p, SW_T_EFFECT_RESULT, SW_THROWS, type);
    SwVal result = {.type = effect, .n = 1, .w = {sw_file_status(p, ok, args[1], line)}};
    SwEnum *en = &p->enums[p->types[p->resource_key_type].ref];
    uint16_t number = sw_objc_lookup(p, "objc_getClass", "NSNumber");
    for (int i = 0; i < en->ncases; i++) {
        SwEnumCase *ec = &en->cases[i];
        uint16_t key = sw_nsstring_object(p, sw_string_value(p, ec->raw, ec->raw_len, line), line);
        uint16_t obj = sw_objc_send(p, NULL, "objectForKey:", dict, &key, 1);
        sw_objc_reference(p, key, 0);
        uint16_t valid = sw_objc_send(p, NULL, "isKindOfClass:", obj, &number, 1);
        obj = sw_node(OP_MUX, FLAG_PURE, 0, obj, sw_const(0), valid, 0);
        result.w[result.n++] = valid;
        result.w[result.n++] = sw_objc_send(p, NULL, i < 3 ? "boolValue" : "longValue", obj, NULL, 0);
    }
    sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPop", 'v', "@"), &pool, 1);
    return sw_effect_result(p, result, p->try_mode, line);
}

static SwVal sw_directory_enumerator(SwiftParser *p, SwVal manager, int line) {
    sw_expect_sym(p, "(");
    SwVal root = sw_file_argument(p, "at", line);
    sw_expect_sym(p, ",");
    sw_foundation_label(p, "includingPropertiesForKeys");
    uint16_t keys = sw_resource_keys(p, 0, line);
    int options = 0;
    uint16_t block = sw_const(0);
    unsigned handler = 0;
    if (sw_accept_sym(p, ",")) {
        if (!strcmp(p->lex.t.text, "options")) {
            sw_foundation_label(p, "options");
            sw_expect_sym(p, "[");
            if (!sw_accept_sym(p, "]")) {
                sw_expect_sym(p, ".");
                sw_expect_word(p, "skipsHiddenFiles");
                sw_expect_sym(p, "]");
                options = 4;
            }
            if (sw_accept_sym(p, ",")) sw_expect_word(p, "errorHandler");
        } else sw_expect_word(p, "errorHandler");
        if (sw_accept_sym(p, ":")) {
            /* The URL and NSError are borrowed Objective-C objects. Only
             * ignored parameters are supported until both have bridges. */
            SwLexer look = p->lex;
            const char *tokens[] = {"{", "_", ",", "_", "in"};
            for (int i = 0; i < 5; i++) {
                if (strcmp(look.t.text, tokens[i])) sw_die(line, "expected { _, _ in ... } directory error handler");
                sw_next(&look);
            }
            if (p->directory_handler_count == SW_MAX_FUNCS) sw_die(line, "too many directory handlers");
            unsigned index = p->directory_handler_count++;
            p->directory_handlers[index].core = p->core;
            SwCaptureUpdates *updates = &p->directory_handlers[index].updates;
            int args[] = {SW_TYPE_INT, SW_TYPE_INT};
            int type = sw_type_intern(p, SW_T_CALLBACK, sw_callback_parameters(p, args, 2), SW_TYPE_BOOL);
            SwVal callback = sw_argument_closure(p, type, line, updates);
            block = sw_native_block(p, &p->directory_error_core, callback.w[0], line);
            if (updates->count) handler = index + 1;
        }
    }
    sw_expect_sym(p, ")");
    uint16_t pool = sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPush", '@', ""), NULL, 0);
    uint16_t args[] = {sw_foundation_url(p, root, line), keys, sw_const(options), block};
    uint16_t obj = sw_objc_send(p, NULL, "enumeratorAtURL:includingPropertiesForKeys:options:errorHandler:",
                                manager.w[0], args, 4);
    sw_objc_reference(p, keys, 0);
    sw_objc_reference(p, obj, 1);
    sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPop", 'v', "@"), &pool, 1);
    int type = sw_type_intern(p, SW_T_DIRECTORY_ENUMERATOR, handler, 0);
    uint16_t ok = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE, obj, sw_const(0), WIRE_NONE, 0);
    SwVal out = {.type = sw_type_intern(p, SW_T_OPTIONAL, 0, type), .n = 2, .w = {ok, obj}};
    sw_owned_result(p, out, line);
    return out;
}

static SwVal sw_url_snapshot(SwiftParser *p, uint16_t url, int line);

static SwVal sw_replace_item(SwiftParser *p, SwVal manager, int line) {
    sw_expect_sym(p, "(");
    int type = sw_type_intern(p, SW_T_URL, 0, 0);
    SwVal dest = sw_convert(p, sw_expr(p, 1), type, line);
    sw_expect_sym(p, ",");
    SwVal source = sw_file_argument(p, "withItemAt", line);
    sw_expect_sym(p, ")");
    uint16_t pool = sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPush", '@', ""), NULL, 0);
    uint16_t out = sw_stack_buffer(p, 8);
    sw_node(OP_MEM_ST, 0, MEM_I64, out, WIRE_NONE, sw_const(0), 0);
    uint16_t args[] = {sw_foundation_url(p, dest, line), sw_foundation_url(p, source, line),
                       sw_const(0), sw_const(0), out, sw_file_error_out(p)};
    const char *selector = "replaceItemAtURL:withItemAtURL:backupItemName:options:resultingItemURL:error:";
    uint16_t ok = sw_objc_send(p, NULL, selector, manager.w[0], args, 6);
    uint16_t status = sw_file_status(p, ok, args[5], line);
    uint16_t obj = sw_node(OP_MEM_LD, 0, MEM_I64, out, WIRE_NONE, WIRE_NONE, 0);
    SwVal url = sw_url_snapshot(p, obj, line);
    uint16_t has = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE, obj, sw_const(0), WIRE_NONE, 0);
    sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPop", 'v', "@"), &pool, 1);
    int optional = sw_type_intern(p, SW_T_OPTIONAL, 0, type);
    SwVal result = {.type = sw_type_intern(p, SW_T_EFFECT_RESULT, SW_THROWS, optional),
                    .n = 5, .w = {status, has, url.w[0], url.w[1], url.w[2]}};
    return sw_effect_result(p, result, p->try_mode, line);
}

static SwVal sw_file_manager_member(SwiftParser *p, SwVal manager, const char *field, int line) {
    if (!strcmp(field, "temporaryDirectory")) {
        uint16_t url = sw_objc_send(p, NULL, field, manager.w[0], NULL, 0);
        return sw_url_snapshot(p, url, line);
    }
    if (!strcmp(field, "replaceItemAt")) return sw_replace_item(p, manager, line);
    if (!strcmp(field, "enumerator")) return sw_directory_enumerator(p, manager, line);
    if (!strcmp(field, "createFile")) return sw_create_file(p, manager, line);
    int link = !strcmp(field, "destinationOfSymbolicLink");
    if (link || !strcmp(field, "contentsOfDirectory")) {
        sw_expect_sym(p, "(");
        int urls = !link && p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "at");
        SwVal path;
        uint16_t keys = sw_const(0);
        int options = 0;
        if (urls) {
            path = sw_file_argument(p, "at", line);
            sw_expect_sym(p, ",");
            sw_foundation_label(p, "includingPropertiesForKeys");
            keys = sw_resource_keys(p, 0, line);
            if (sw_accept_sym(p, ",")) {
                sw_foundation_label(p, "options");
                sw_expect_sym(p, "[");
                if (!sw_accept_sym(p, "]")) {
                    sw_expect_sym(p, ".");
                    sw_expect_word(p, "skipsHiddenFiles");
                    options = 4;
                    sw_expect_sym(p, "]");
                }
            }
        } else {
            sw_foundation_label(p, "atPath");
            path = sw_convert(p, sw_expr(p, 1), SW_TYPE_STRING, line);
        }
        sw_expect_sym(p, ")");
        uint16_t pool = sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPush", '@', ""), NULL, 0);
        uint16_t args[] = {urls ? sw_foundation_url(p, path, line) : sw_nsstring_object(p, path, line),
                           keys, sw_const(options), sw_const(0)};
        const char *selector = urls ? "contentsOfDirectoryAtURL:includingPropertiesForKeys:options:error:" :
            link ? "destinationOfSymbolicLinkAtPath:error:" : "contentsOfDirectoryAtPath:error:";
        uint16_t error = sw_file_error_out(p);
        args[urls ? 3 : 1] = error;
        uint16_t names = sw_objc_send(p, NULL, selector, manager.w[0], args, urls ? 4 : 2);
        sw_objc_reference(p, urls ? keys : args[0], 0);
        if (link) return sw_file_bytes_result(p, names, pool, error, 1, line);
        SwVal list = sw_copy_foundation_entries(p, names, WIRE_NONE, urls, line);
        uint16_t ok = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE, names, sw_const(0), WIRE_NONE, 0);
        ok = sw_file_status(p, ok, error, line);
        sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPop", 'v', "@"), &pool, 1);
        int effect = sw_type_intern(p, SW_T_EFFECT_RESULT, SW_THROWS, list.type);
        SwVal result = {.type = effect, .n = 3, .w = {ok, list.w[0], list.w[1]}};
        return sw_effect_result(p, result, p->try_mode, line);
    }
    if (!strcmp(field, "setAttributes")) {
        sw_expect_sym(p, "(");
        sw_expect_sym(p, "[");
        sw_expect_sym(p, ".");
        sw_foundation_label(p, "posixPermissions");
        uint16_t mode = sw_int_wire(p, sw_expr(p, 1), "posixPermissions", line);
        sw_expect_sym(p, "]");
        sw_expect_sym(p, ",");
        sw_foundation_label(p, "ofItemAtPath");
        SwVal path = sw_convert(p, sw_expr(p, 1), SW_TYPE_STRING, line);
        sw_expect_sym(p, ")");
        uint16_t pool = sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPush", '@', ""), NULL, 0);
        uint16_t error = sw_file_error_out(p);
        unsigned success = sw_new_slot(p->core);
        sw_write_slot(success, sw_const(0));
        uint32_t done = cf_new_label(line);
        uint16_t attrs = sw_permission_attributes(p, mode, done);
        uint16_t args[] = {attrs, sw_nsstring_object(p, path, line), error};
        sw_write_slot(success, sw_objc_send(p, NULL, "setAttributes:ofItemAtPath:error:", manager.w[0], args, 3));
        sw_objc_reference(p, args[1], 0);
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
        return sw_file_unit(p, sw_read_slot(success), error, pool, line);
    }
    if (!strcmp(field, "attributesOfItem")) {
        sw_expect_sym(p, "(");
        sw_foundation_label(p, "atPath");
        SwVal path = sw_convert(p, sw_expr(p, 1), SW_TYPE_STRING, line);
        sw_expect_sym(p, ")");
        uint16_t pool = sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPush", '@', ""), NULL, 0);
        uint16_t args[] = {sw_nsstring_object(p, path, line), sw_file_error_out(p)};
        uint16_t attrs = sw_objc_send(p, NULL, "attributesOfItemAtPath:error:", manager.w[0], args, 2);
        sw_objc_reference(p, args[0], 0);
        uint16_t ok = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE, attrs, sw_const(0), WIRE_NONE, 0);
        uint16_t status = sw_file_status(p, ok, args[1], line);
        int project = p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "[");
        SwVal value;
        if (project) value = sw_file_attribute(p, attrs, line);
        else {
            sw_objc_reference(p, attrs, 1);
            value = (SwVal){.type = sw_type_intern(p, SW_T_FILE_ATTRIBUTES, 0, 0), .n = 1, .w = {attrs}};
        }
        sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPop", 'v', "@"), &pool, 1);
        int effect = sw_type_intern(p, SW_T_EFFECT_RESULT, SW_THROWS, value.type);
        SwVal result = {.type = effect, .n = value.n + 1, .w = {status}};
        for (int i = 0; i < value.n; i++) result.w[i+1] = value.w[i];
        if (!project) sw_owned_result(p, result, line);
        return sw_effect_result(p, result, p->try_mode, line);
    }
    int remove = !strcmp(field, "removeItem");
    int move = !strcmp(field, "moveItem");
    int transfer = move || !strcmp(field, "copyItem");
    if (remove || transfer || !strcmp(field, "createDirectory")) {
        sw_expect_sym(p, "(");
        SwVal file = sw_file_argument(p, "at", line);
        SwVal destination = {0};
        uint16_t parents = WIRE_NONE, mode = WIRE_NONE;
        if (transfer) {
            sw_expect_sym(p, ",");
            destination = sw_file_argument(p, "to", line);
        } else if (!remove) {
            sw_expect_sym(p, ",");
            sw_foundation_label(p, "withIntermediateDirectories");
            parents = sw_bool_wire(p, sw_expr(p, 1), field, line);
            mode = sw_creation_permissions(p, line);
        }
        sw_expect_sym(p, ")");
        uint16_t pool = sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPush", '@', ""), NULL, 0);
        uint16_t args[] = {sw_foundation_url(p, file, line), remove ? sw_const(0) : parents, sw_const(0), sw_const(0)};
        if (transfer) args[1] = sw_foundation_url(p, destination, line);
        const char *selector = transfer ? (move ? "moveItemAtURL:toURL:error:" : "copyItemAtURL:toURL:error:") :
            remove ? "removeItemAtURL:error:" :
            "createDirectoryAtURL:withIntermediateDirectories:attributes:error:";
        int nargs = transfer ? 3 : remove ? 2 : 4;
        args[nargs - 1] = sw_file_error_out(p);
        if (mode != WIRE_NONE) {
            unsigned success = sw_new_slot(p->core);
            sw_write_slot(success, sw_const(0));
            uint32_t done = cf_new_label(line);
            args[2] = sw_permission_attributes(p, mode, done);
            sw_write_slot(success, sw_objc_send(p, NULL, selector, manager.w[0], args, nargs));
            sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
            return sw_file_unit(p, sw_read_slot(success), args[3], pool, line);
        }
        uint16_t raw = sw_objc_send(p, NULL, selector, manager.w[0], args, nargs);
        return sw_file_unit(p, raw, args[nargs - 1], pool, line);
    }
    const char *check = !strcmp(field, "isExecutableFile") ? "isExecutableFileAtPath:" :
                        !strcmp(field, "isReadableFile") ? "isReadableFileAtPath:" :
                        !strcmp(field, "isWritableFile") ? "isWritableFileAtPath:" :
                        !strcmp(field, "isDeletableFile") ? "isDeletableFileAtPath:" : NULL;
    int exists = !strcmp(field, "fileExists");
    SwVal path = {0};
    SwVar *directory = NULL;
    if (exists || check) {
        sw_expect_sym(p, "(");
        sw_foundation_label(p, "atPath");
        path = sw_convert(p, sw_expr(p, 1), SW_TYPE_STRING, line);
        if (exists && sw_accept_sym(p, ",")) {
            sw_foundation_label(p, "isDirectory");
            sw_expect_sym(p, "&");
            directory = sw_var(p, p->lex.t.text, line);
            if (!directory->is_var || p->types[directory->type].kind != SW_T_OBJC_BOOL)
                sw_die(line, "isDirectory requires a mutable ObjCBool");
            sw_next(&p->lex);
        }
        sw_expect_sym(p, ")");
    }
    uint16_t pool = sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPush", '@', ""), NULL, 0);
    SwVal value;
    if (exists || check) {
        uint16_t str = sw_nsstring_object(p, path, line);
        uint16_t flag;
        if (directory) {
            uint16_t ptr = sw_stack_buffer(p, 8);
            sw_node(OP_MEM_ST, 0, MEM_AUX(MEM_U8, 0), ptr, WIRE_NONE, sw_read_slot(directory->slots[0]), 0);
            uint16_t args[] = {str, ptr};
            flag = sw_objc_send(p, NULL, "fileExistsAtPath:isDirectory:", manager.w[0], args, 2);
            uint16_t byte = sw_node(OP_MEM_LD, 0, MEM_AUX(MEM_U8, 0), ptr, WIRE_NONE, WIRE_NONE, 0);
            sw_write_slot(directory->slots[0], sw_actor_norm(byte, 1, true));
        } else flag = sw_objc_send(p, NULL, check ? check : "fileExistsAtPath:", manager.w[0], &str, 1);
        sw_objc_send(p, NULL, "release", str, NULL, 0);
        value = (SwVal){.type = SW_TYPE_BOOL, .n = 1, .w = {sw_actor_norm(flag, 1, true)}};
    } else if (!strcmp(field, "currentDirectoryPath")) {
        uint16_t str = sw_objc_send(p, NULL, field, manager.w[0], NULL, 0);
        value = sw_nsstring_copy(p, str, SW_TYPE_STRING, line);
    } else sw_die(line, "unsupported FileManager member '%s'", field);
    sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPop", 'v', "@"), &pool, 1);
    return value;
}

static SwVal sw_foundation_trim_set(SwiftParser *p, SwVal text, int line) {
    SwVal characters = sw_expr(p, 1);
    if (characters.type < 0 || p->types[characters.type].kind != SW_T_CHARACTER_SET)
        sw_die(line, "expected a CharacterSet");
    sw_expect_sym(p, ")");
    if (!cf_target_darwin() || (g_cf.cli_flags & CLI_VERILOG))
        sw_die(line, "custom CharacterSet trimming requires native macOS");
    uint16_t pool = sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPush", '@', ""), NULL, 0);
    uint16_t str = sw_nsstring_object(p, text, line);
    uint16_t chars = sw_nsstring_object(p, characters, line);
    uint16_t cls = sw_objc_lookup(p, "objc_getClass", "NSCharacterSet");
    uint16_t set = sw_objc_send(p, "NSCharacterSet", "characterSetWithCharactersInString:", cls, &chars, 1);
    uint16_t trimmed = sw_objc_send(p, NULL, "stringByTrimmingCharactersInSet:", str, &set, 1);
    SwVal result = sw_nsstring_copy(p, trimmed, SW_TYPE_STRING, line);
    sw_objc_send(p, NULL, "release", chars, NULL, 0);
    sw_objc_send(p, NULL, "release", str, NULL, 0);
    sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPop", 'v', "@"), &pool, 1);
    return result;
}

static uint16_t sw_range_invocation(SwiftParser *p, uint16_t target, const char *selector) {
    uint16_t sel = sw_objc_lookup(p, "sel_registerName", selector);
    uint16_t sig = sw_objc_send(p, NULL, "methodSignatureForSelector:", target, &sel, 1);
    uint16_t cls = sw_objc_lookup(p, "objc_getClass", "NSInvocation");
    uint16_t call = sw_objc_send(p, "NSInvocation", "invocationWithMethodSignature:", cls, &sig, 1);
    sw_objc_send(p, NULL, "setSelector:", call, &sel, 1);
    return call;
}

static int sw_read_compare_options(SwiftParser *p, int line) {
    int flags = 0;
    sw_foundation_label(p, "options");
    int list = sw_accept_sym(p, "[");
    while (!list || strcmp(p->lex.t.text, "]")) {
        sw_expect_sym(p, ".");
        if (!strcmp(p->lex.t.text, "caseInsensitive")) flags |= 1;
        else if (!strcmp(p->lex.t.text, "widthInsensitive")) flags |= 256;
        else if (!strcmp(p->lex.t.text, "literal")) flags |= 2;
        else if (!strcmp(p->lex.t.text, "diacriticInsensitive")) flags |= 128;
        else if (!strcmp(p->lex.t.text, "backwards")) flags |= 4;
        else if (!strcmp(p->lex.t.text, "anchored")) flags |= 8;
        else if (!strcmp(p->lex.t.text, "regularExpression")) flags |= 1024;
        else sw_die(line, "unsupported String search option");
        sw_next(&p->lex);
        if (!list || !sw_accept_sym(p, ",")) break;
    }
    if (list) sw_expect_sym(p, "]");
    return flags;
}

static int sw_compare_options(SwiftParser *p, int line) {
    return sw_accept_sym(p, ",") ? sw_read_compare_options(p, line) : 0;
}

static SwVal sw_foundation_fold(SwiftParser *p, SwVal text, int line) {
    if (!cf_target_darwin() || (g_cf.cli_flags & CLI_VERILOG))
        sw_die(line, "String folding requires native macOS");
    sw_expect_sym(p, "(");
    int flags = sw_read_compare_options(p, line);
    sw_expect_sym(p, ",");
    sw_foundation_label(p, "locale");
    SwVal locale = sw_expr(p, 1);
    sw_expect_sym(p, ")");
    if (locale.type != SW_TYPE_NIL && (locale.type < 0 || p->types[locale.type].kind != SW_T_LOCALE))
        sw_die(line, "expected Locale or nil");
    uint16_t pool = sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPush", '@', ""), NULL, 0);
    uint16_t src = sw_nsstring_object(p, text, line);
    uint16_t args[] = {sw_const(flags), locale.type == SW_TYPE_NIL ? sw_const(0) : locale.w[0]};
    uint16_t obj = sw_objc_send(p, NULL, "stringByFoldingWithOptions:locale:", src, args, 2);
    SwVal out = sw_nsstring_copy(p, obj, SW_TYPE_STRING, line);
    sw_objc_reference(p, src, 0);
    sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPop", 'v', "@"), &pool, 1);
    return out;
}

static SwVal sw_foundation_replace(SwiftParser *p, SwVal text, int line) {
    sw_expect_sym(p, "(");
    sw_foundation_label(p, "of");
    SwVal needle = sw_convert(p, sw_expr(p, 1), SW_TYPE_STRING, line);
    if (!strcmp(p->lex.t.text, ")")) sw_die(line, "'replacingOccurrences' expects 2 arguments, got 1");
    sw_expect_sym(p, ",");
    sw_foundation_label(p, "with");
    SwVal replacement = sw_convert(p, sw_expr(p, 1), SW_TYPE_STRING, line);
    int flags = sw_compare_options(p, line);
    sw_expect_sym(p, ")");
    if (!flags) return sw_string_replace(p, text, needle, replacement, line);
    uint16_t pool = sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPush", '@', ""), NULL, 0);
    uint16_t src = sw_nsstring_object(p, text, line);
    uint16_t args[] = {sw_nsstring_object(p, needle, line), sw_nsstring_object(p, replacement, line),
                       sw_const(flags), sw_const(0), sw_objc_send(p, NULL, "length", src, NULL, 0)};
    uint16_t obj = sw_objc_send(p, NULL, "stringByReplacingOccurrencesOfString:withString:options:range:", src, args, 5);
    SwVal out = sw_nsstring_copy(p, obj, SW_TYPE_STRING, line);
    sw_objc_reference(p, args[0], 0);
    sw_objc_reference(p, args[1], 0);
    sw_objc_reference(p, src, 0);
    sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPop", 'v', "@"), &pool, 1);
    return out;
}

/* Foundation offsets count UTF-16 code units. A nonempty prefix with
 * no UTF-8 representation ends between the two halves of a surrogate. */
static SwVal sw_string_index_range(SwiftParser *p, uint16_t src, uint16_t match, uint16_t found, int line) {
    unsigned valid = sw_new_slot(p->core);
    sw_write_slot(valid, sw_const(0));
    unsigned bounds[2] = {sw_new_slot(p->core), sw_new_slot(p->core)};
    for (int i = 0; i < 2; i++) sw_write_slot(bounds[i], sw_const(0));
    uint32_t done = cf_new_label(line);
    sw_node(OP_BRZ, 0, 0, found, WIRE_NONE, WIRE_NONE, done);
    uint16_t lo = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), match, WIRE_NONE, WIRE_NONE, 0);
    uint16_t size = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), match, WIRE_NONE, WIRE_NONE, 8);
    uint16_t length = sw_objc_send(p, NULL, "length", src, NULL, 0);
    uint16_t remaining = sw_node(OP_SUB, FLAG_PURE, 0, length, lo, WIRE_NONE, 0);
    uint16_t fits = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LS, lo, length, WIRE_NONE, 0);
    sw_node(OP_BRZ, 0, 0, fits, WIRE_NONE, WIRE_NONE, done);
    fits = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LS, size, remaining, WIRE_NONE, 0);
    sw_node(OP_BRZ, 0, 0, fits, WIRE_NONE, WIRE_NONE, done);
    uint16_t positions[] = {lo, sw_node(OP_ADD, FLAG_PURE, 0, lo, size, WIRE_NONE, 0)};
    uint16_t encoding = sw_const(4);
    for (int i = 0; i < 2; i++) {
        uint16_t prefix = sw_objc_send(p, NULL, "substringToIndex:", src, &positions[i], 1);
        uint16_t bytes = sw_objc_send(p, NULL, "lengthOfBytesUsingEncoding:", prefix, &encoding, 1);
        uint16_t empty = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, positions[i], sw_const(0), WIRE_NONE, 0);
        uint16_t ok = sw_node(OP_OR, FLAG_PURE, 0, bytes, empty, WIRE_NONE, 0);
        sw_node(OP_BRZ, 0, 0, ok, WIRE_NONE, WIRE_NONE, done);
        sw_write_slot(bounds[i], bytes);
    }
    sw_write_slot(valid, sw_const(1));
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
    int index = sw_type_intern(p, SW_T_STRING_INDEX, 0, 0);
    int range = sw_type_intern(p, SW_T_RANGE, index, 0);
    return (SwVal){.type = sw_type_intern(p, SW_T_OPTIONAL, 0, range), .n = 3,
                   .w = {sw_read_slot(valid), sw_read_slot(bounds[0]), sw_read_slot(bounds[1])}};
}

static SwVal sw_foundation_range(SwiftParser *p, SwVal text, int lines, int line) {
    sw_expect_sym(p, "(");
    SwVal needle = {0};
    int flags = 0, bounded = lines;
    if (!lines) {
        sw_foundation_label(p, "of");
        needle = sw_convert(p, sw_expr(p, 1), SW_TYPE_STRING, line);
        if (sw_accept_sym(p, ",")) {
            if (!strcmp(p->lex.t.text, "options")) {
                flags = sw_read_compare_options(p, line);
                bounded = sw_accept_sym(p, ",");
            } else bounded = 1;
        }
    }
    uint16_t bounds = WIRE_NONE;
    if (bounded) {
        sw_foundation_label(p, lines ? "for" : "range");
        SwVal range = sw_expr(p, 1);
        int index = sw_type_intern(p, SW_T_STRING_INDEX, 0, 0);
        if (range.type != sw_type_intern(p, SW_T_RANGE, index, 0)) sw_die(line, "expected Range<String.Index>");
        uint16_t order = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LS, range.w[0], range.w[1], WIRE_NONE, 0);
        uint16_t fits = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LS, range.w[1], text.w[1], WIRE_NONE, 0);
        uint32_t ok = cf_new_label(line);
        sw_node(OP_BRNZ, 0, 0, sw_node(OP_AND, FLAG_PURE, 0, order, fits, WIRE_NONE, 0), WIRE_NONE, WIRE_NONE, ok);
        sw_node(OP_BREAKPOINT, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, 0);
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, ok);
        SwVal prefix = text;
        prefix.w[1] = range.w[0];
        uint16_t lo = sw_nsstring_length(p, prefix, line).w[0];
        prefix.w[1] = range.w[1];
        uint16_t hi = sw_nsstring_length(p, prefix, line).w[0];
        bounds = sw_stack_buffer(p, 16);
        sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), bounds, WIRE_NONE, lo, 0);
        sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), bounds, WIRE_NONE, sw_node(OP_SUB, FLAG_PURE, 0, hi, lo, WIRE_NONE, 0), 8);
    }
    sw_expect_sym(p, ")");
    uint16_t pool = sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPush", '@', ""), NULL, 0);
    uint16_t src = sw_nsstring_object(p, text, line), query = lines ? WIRE_NONE : sw_nsstring_object(p, needle, line);
    uint16_t match = sw_stack_buffer(p, 16), found;
    if (bounded || (flags & 1024)) {
        /* NSString handles ICU patterns. CFStringFindWithOptions has no regex flag. */
        uint16_t call = sw_range_invocation(p, src, lines ? "lineRangeForRange:" :
                                            bounded ? "rangeOfString:options:range:" : "rangeOfString:options:");
        uint16_t slot = sw_stack_buffer(p, 8);
        for (int i = 0; !lines && i < 2; i++) {
            sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), slot, WIRE_NONE, i ? sw_const(flags) : query, 0);
            uint16_t arg[] = {slot, sw_const(2 + i)};
            sw_objc_send(p, NULL, "setArgument:atIndex:", call, arg, 2);
        }
        if (bounded) {
            uint16_t arg[] = {bounds, sw_const(lines ? 2 : 4)};
            sw_objc_send(p, NULL, "setArgument:atIndex:", call, arg, 2);
        }
        sw_objc_send(p, NULL, "invokeWithTarget:", call, &src, 1);
        sw_objc_send(p, NULL, "getReturnValue:", call, &match, 1);
        uint16_t location = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), match, WIRE_NONE, WIRE_NONE, 0);
        found = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE, location, sw_const(INT64_MAX), WIRE_NONE, 0);
    } else {
        int cf_flags = (flags & ~2) | ((flags & 2) ? 0 : 16);
        uint16_t len = sw_objc_send(p, NULL, "length", src, NULL, 0);
        uint16_t args[] = {src, query, sw_const(0), len, sw_const(cf_flags), match};
        found = sw_actor_norm(sw_call_import(p, cf_objc_extern("CFStringFindWithOptions", 'B', "@@qqQ*"), args, 6), 1, true);
    }
    SwVal result = sw_string_index_range(p, src, match, found, line);
    if (!lines) sw_objc_send(p, NULL, "release", query, NULL, 0);
    sw_objc_send(p, NULL, "release", src, NULL, 0);
    sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPop", 'v', "@"), &pool, 1);
    return lines ? sw_optional_payload(p, result, line) : result;
}

static SwVal sw_nsrange_argument(SwiftParser *p, int line) {
    SwStruct *range = sw_struct_find(p, "NSRange");
    if (!range) sw_die(line, "expected NSRange");
    return sw_convert(p, sw_typed_expr(p, range->type_id), range->type_id, line);
}

static SwVal sw_match_ranges(SwiftParser *p, uint16_t match, uint16_t call, uint16_t index, int line) {
    unsigned inner = sw_new_slot(p->core);
    uint16_t zero = sw_const(0);
    uint16_t n = sw_objc_send(p, NULL, "numberOfRanges", match, NULL, 0);
    uint16_t size = sw_node(OP_MUL, FLAG_PURE, 0, n, sw_const(2), WIRE_NONE, 0);
    uint16_t ranges = sw_field_arena_alloc_words(p, size, line);
    uint32_t capture = cf_new_label(line);
    sw_write_slot(inner, zero);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, capture);
    uint16_t j = sw_read_slot(inner);
    sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), index, WIRE_NONE, j, 0);
    uint16_t param[] = {index, sw_const(2)};
    sw_objc_send(p, NULL, "setArgument:atIndex:", call, param, 2);
    sw_objc_send(p, NULL, "invokeWithTarget:", call, &match, 1);
    uint16_t dest = sw_array_elem_addr(p, ranges, sw_node(OP_MUL, FLAG_PURE, 0, j, sw_const(2), WIRE_NONE, 0), line);
    sw_objc_send(p, NULL, "getReturnValue:", call, &dest, 1);
    uint16_t next = sw_node(OP_ADD, FLAG_PURE, 0, j, sw_const(1), WIRE_NONE, 0);
    sw_write_slot(inner, next);
    sw_node(OP_BRNZ, 0, 0, sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, next, n, WIRE_NONE, 0),
            WIRE_NONE, WIRE_NONE, capture);
    return (SwVal){.type = p->checking_result, .n = 2, .w = {ranges, n}};
}

static SwVal sw_range_from_nsrange(SwiftParser *p, int line) {
    sw_expect_sym(p, "(");
    SwVal range = sw_nsrange_argument(p, line);
    sw_expect_sym(p, ",");
    sw_foundation_label(p, "in");
    SwVal text = sw_convert(p, sw_expr(p, 1), SW_TYPE_STRING, line);
    sw_expect_sym(p, ")");
    uint16_t pool = sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPush", '@', ""), NULL, 0);
    uint16_t src = sw_nsstring_object(p, text, line);
    uint16_t match = sw_stack_buffer(p, 16);
    for (int j = 0; j < 2; j++)
        sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), match, WIRE_NONE, range.w[j], j*8);
    SwVal result = sw_string_index_range(p, src, match, sw_const(1), line);
    sw_objc_reference(p, src, 0);
    sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPop", 'v', "@"), &pool, 1);
    return result;
}

static SwVal sw_regex_search_range(SwiftParser *p, int line) {
    sw_expect_sym(p, ",");
    if (!strcmp(p->lex.t.text, "options")) {
        sw_foundation_label(p, "options");
        sw_expect_sym(p, "[");
        sw_expect_sym(p, "]");
        sw_expect_sym(p, ",");
    }
    sw_foundation_label(p, "range");
    SwLexer look = p->lex;
    if (strcmp(look.t.text, "NSRange")) return sw_nsrange_argument(p, line);
    sw_next(&look);
    if (strcmp(look.t.text, "(")) return sw_nsrange_argument(p, line);
    sw_next(&look);
    if (!strcmp(look.t.text, "location")) return sw_nsrange_argument(p, line);
    sw_expect_word(p, "NSRange");
    sw_expect_sym(p, "(");
    SwVal start = sw_expr(p, 6);
    if (start.type < 0 || p->types[start.type].kind != SW_T_STRING_INDEX) sw_die(line, "expected String.Index");
    sw_expect_sym(p, "...");
    sw_expect_sym(p, ",");
    sw_foundation_label(p, "in");
    SwVal source = sw_convert(p, sw_expr(p, 1), SW_TYPE_STRING, line);
    sw_expect_sym(p, ")");
    uint32_t ok = cf_new_label(line);
    uint16_t fits = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LS, start.w[0], source.w[1], WIRE_NONE, 0);
    sw_node(OP_BRNZ, 0, 0, fits, WIRE_NONE, WIRE_NONE, ok);
    sw_node(OP_BREAKPOINT, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, 0);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, ok);
    uint16_t limit = sw_nsstring_length(p, source, line).w[0];
    source.w[1] = start.w[0];
    uint16_t location = sw_nsstring_length(p, source, line).w[0];
    uint16_t length = sw_node(OP_SUB, FLAG_PURE, 0, limit, location, WIRE_NONE, 0);
    return (SwVal){.type = sw_struct_find(p, "NSRange")->type_id, .n = 2, .w = {location, length}};
}

/* Snapshot each match as an array of UTF-16 ranges, including group 0.
 * NSInvocation writes the two-word range return into the destination
 * directly, avoiding assumptions about the objc_msgSend return registers. */
static SwVal sw_regex_matches(SwiftParser *p, SwVal regex, int line) {
    sw_expect_sym(p, "(");
    sw_foundation_label(p, "in");
    SwVal input = sw_convert(p, sw_expr(p, 1), SW_TYPE_STRING, line);
    SwVal range = sw_regex_search_range(p, line);
    sw_expect_sym(p, ")");
    uint16_t pool = sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPush", '@', ""), NULL, 0);
    uint16_t text = sw_nsstring_object(p, input, line);
    uint16_t args[] = {text, sw_const(0), range.w[0], range.w[1]};
    uint16_t matches = sw_objc_send(p, NULL, "matchesInString:options:range:", regex.w[0], args, 4);
    uint16_t count = sw_objc_send(p, NULL, "count", matches, NULL, 0);
    uint16_t words = sw_node(OP_MUL, FLAG_PURE, 0, count, sw_const(2), WIRE_NONE, 0);
    uint16_t base = sw_field_arena_alloc_words(p, words, line);
    uint32_t loop = cf_new_label(line), done = cf_new_label(line);
    sw_node(OP_BRZ, 0, 0, count, WIRE_NONE, WIRE_NONE, done);
    uint16_t zero = sw_const(0);
    uint16_t first = sw_objc_send(p, NULL, "objectAtIndex:", matches, &zero, 1);
    uint16_t call = sw_range_invocation(p, first, "rangeAtIndex:");
    uint16_t index = sw_stack_buffer(p, 8);
    unsigned outer = sw_new_slot(p->core);
    sw_write_slot(outer, zero);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, loop);
    uint16_t i = sw_read_slot(outer);
    uint16_t match = sw_objc_send(p, NULL, "objectAtIndex:", matches, &i, 1);
    SwVal captures = sw_match_ranges(p, match, call, index, line);
    uint16_t row = sw_array_elem_addr(p, base, sw_node(OP_MUL, FLAG_PURE, 0, i, sw_const(2), WIRE_NONE, 0), line);
    sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), row, WIRE_NONE, captures.w[0], 0);
    sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), row, WIRE_NONE, captures.w[1], 8);
    uint16_t next = sw_node(OP_ADD, FLAG_PURE, 0, i, sw_const(1), WIRE_NONE, 0);
    sw_write_slot(outer, next);
    sw_node(OP_BRNZ, 0, 0, sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, next, count, WIRE_NONE, 0),
            WIRE_NONE, WIRE_NONE, loop);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
    sw_objc_reference(p, text, 0);
    sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPop", 'v', "@"), &pool, 1);
    return (SwVal){.type = sw_array_type(p, p->checking_result, line), .n = 2, .w = {base, count}};
}

/* A nil test only needs match existence. NSRange offsets refer to
 * UTF-16 code units, whereas Swift String.Index here holds a byte offset. */
static SwVal sw_regex_first_match(SwiftParser *p, SwVal regex, int line) {
    sw_expect_sym(p, "(");
    sw_foundation_label(p, "in");
    SwVal input = sw_convert(p, sw_expr(p, 1), SW_TYPE_STRING, line);
    SwVal range = sw_regex_search_range(p, line);
    sw_expect_sym(p, ")");
    int nil_test = p->lex.t.kind == SW_SYM &&
                   (!strcmp(p->lex.t.text, "==") || !strcmp(p->lex.t.text, "!="));
    uint16_t pool = sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPush", '@', ""), NULL, 0);
    uint16_t text = sw_nsstring_object(p, input, line);
    uint16_t args[] = {text, sw_const(0), range.w[0], range.w[1]};
    uint16_t match = sw_objc_send(p, NULL, "firstMatchInString:options:range:", regex.w[0], args, 4);
    uint16_t found = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE, match, sw_const(0), WIRE_NONE, 0);
    SwVal result = {.type = sw_type_intern(p, SW_T_OPTIONAL, 0, p->checking_result), .n = 3,
                    .w = {found, sw_const(0), sw_const(0)}};
    if (!nil_test) {
        unsigned ranges = sw_new_slot(p->core), count = sw_new_slot(p->core);
        sw_write_slot(ranges, sw_const(0));
        sw_write_slot(count, sw_const(0));
        uint32_t done = cf_new_label(line);
        sw_node(OP_BRZ, 0, 0, found, WIRE_NONE, WIRE_NONE, done);
        uint16_t call = sw_range_invocation(p, match, "rangeAtIndex:");
        SwVal captures = sw_match_ranges(p, match, call, sw_stack_buffer(p, 8), line);
        sw_write_slot(ranges, captures.w[0]);
        sw_write_slot(count, captures.w[1]);
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
        result.w[1] = sw_read_slot(ranges);
        result.w[2] = sw_read_slot(count);
    }
    sw_objc_reference(p, text, 0);
    sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPop", 'v', "@"), &pool, 1);
    return result;
}

static SwVal sw_unicode_match(SwiftParser *p, SwVal value, const char *pattern, int line) {
    if (!cf_target_darwin() || (g_cf.cli_flags & CLI_VERILOG))
        sw_die(line, "Unicode character predicates require native macOS");
    uint16_t pool = sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPush", '@', ""), NULL, 0);
    uint16_t input = sw_nsstring_object(p, value, line);
    uint16_t regex = sw_nsstring_object(p, sw_string_value(p, pattern, strlen(pattern), line), line);
    uint16_t cls = sw_objc_lookup(p, "objc_getClass", "NSRegularExpression");
    uint16_t obj = sw_objc_send(p, "NSObject", "alloc", cls, NULL, 0);
    uint16_t init[] = {regex, sw_const(0), sw_const(0)};
    obj = sw_objc_send(p, NULL, "initWithPattern:options:error:", obj, init, 3);
    uint16_t length = sw_objc_send(p, NULL, "length", input, NULL, 0);
    uint16_t args[] = {input, sw_const(0), sw_const(0), length};
    uint16_t matches = sw_objc_send(p, NULL, "numberOfMatchesInString:options:range:", obj, args, 4);
    sw_objc_send(p, NULL, "release", obj, NULL, 0);
    sw_objc_send(p, NULL, "release", regex, NULL, 0);
    sw_objc_send(p, NULL, "release", input, NULL, 0);
    sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPop", 'v', "@"), &pool, 1);
    return (SwVal){.type = SW_TYPE_BOOL, .n = 1, .w = {sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE, matches, sw_const(0), WIRE_NONE, 0)}};
}

static SwVal sw_string_all_satisfy(SwiftParser *p, SwVal value, int line) {
    sw_expect_sym(p, "(");
    sw_expect_sym(p, "\\");
    sw_expect_sym(p, ".");
    const char *pattern;
    if (!strcmp(p->lex.t.text, "isNumber")) pattern = "\\A\\P{Numeric_Type=None}*\\z";
    else if (!strcmp(p->lex.t.text, "isLetter")) pattern = "\\A\\p{Alphabetic}*\\z";
    else if (!strcmp(p->lex.t.text, "isHexDigit")) pattern = "\\A[0-9a-fA-F]*\\z";
    else if (!strcmp(p->lex.t.text, "isWhitespace")) pattern = "\\A\\p{White_Space}*\\z";
    else sw_die(line, "unsupported Character predicate");
    sw_next(&p->lex);
    sw_expect_sym(p, ")");
    return sw_unicode_match(p, value, pattern, line);
}

static SwVal sw_foundation_regex(SwiftParser *p, const SwVal *argument, int line) {
    if (!cf_target_darwin() || (g_cf.cli_flags & CLI_VERILOG))
        sw_die(line, "NSRegularExpression requires native macOS");
    int escape = sw_accept_sym(p, ".");
    if (escape) {
        if (p->lex.t.kind != SW_ID || strcmp(p->lex.t.text, "escapedPattern"))
            sw_die(line, "expected NSRegularExpression.escapedPattern");
        sw_next(&p->lex);
    }
    sw_expect_sym(p, "(");
    sw_foundation_label(p, escape ? "for" : "pattern");
    SwVal pattern = sw_convert(p, argument ? *argument : sw_expr(p, 1), SW_TYPE_STRING, line);
    int flags = 0;
    if (!escape && sw_accept_sym(p, ",")) {
        sw_foundation_label(p, "options");
        sw_expect_sym(p, "[");
        while (!sw_accept_sym(p, "]")) {
            sw_expect_sym(p, ".");
            if (p->lex.t.kind != SW_ID || strcmp(p->lex.t.text, "caseInsensitive"))
                sw_die(line, "unsupported NSRegularExpression option");
            flags |= 1;
            sw_next(&p->lex);
            if (!sw_accept_sym(p, ",")) {
                sw_expect_sym(p, "]");
                break;
            }
        }
    }
    sw_expect_sym(p, ")");
    uint16_t pool = sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPush", '@', ""), NULL, 0);
    uint16_t cls = sw_objc_lookup(p, "objc_getClass", "NSRegularExpression");
    uint16_t input = sw_nsstring_object(p, pattern, line);
    SwVal result;
    if (escape) {
        uint16_t text = sw_objc_send(p, "NSRegularExpression", "escapedPatternForString:", cls, &input, 1);
        result = sw_nsstring_copy(p, text, SW_TYPE_STRING, line);
    } else {
        uint16_t obj = sw_objc_send(p, "NSObject", "alloc", cls, NULL, 0);
        uint16_t args[] = {input, sw_const(flags), sw_const(0)};
        obj = sw_objc_send(p, NULL, "initWithPattern:options:error:", obj, args, 3);
        int type = sw_type_intern(p, SW_T_NS_REGEX, 0, 0);
        result = (SwVal){.type = sw_type_intern(p, SW_T_EFFECT_RESULT, SW_THROWS, type),
                         .n = 2, .w = {sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE,
                                               obj, sw_const(0), WIRE_NONE, 0), obj}};
        sw_owned_result(p, result, line);
    }
    sw_objc_send(p, NULL, "release", input, NULL, 0);
    sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPop", 'v', "@"), &pool, 1);
    return escape ? result : sw_effect_result(p, result, p->try_mode, line);
}

static CType sw_native_abi_type(SwiftParser *p, int type) {
    if (type == SW_TYPE_INT) return cf_objc_type('q');
    if (p->types[type].kind == SW_T_INT32) return (CType){.base = TY_I32};
    if (p->types[type].kind == SW_T_UINT16) return (CType){.base = TY_U16};
    return cf_objc_type('@');
}

SwVal sw_native_call(SwiftParser *p, SwFunc *f, SwVal *args, int line) {
    /* Process-wide Foundation services cross the C boundary as borrowed
     * object pointers. Only NSString needs conversion and a local pool. */
    bool strings = p->types[f->ret_type].kind == SW_T_NSSTRING;
    for (int i = 0; i < f->nparams; i++) strings |= p->types[f->ptypes[i]].kind == SW_T_NSSTRING;
    uint16_t pool = WIRE_NONE;
    if (strings) {
        if (!cf_target_darwin() || (g_cf.cli_flags & CLI_VERILOG))
            sw_die(line, "NSString requires native macOS");
        pool = sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPush", '@', ""), NULL, 0);
    }
    CType params[16];
    uint16_t wires[16];
    for (int i = 0; i < f->nparams; i++) {
        params[i] = sw_native_abi_type(p, f->ptypes[i]);
        wires[i] = p->types[f->ptypes[i]].kind == SW_T_NSSTRING ? sw_nsstring_object(p, args[i], line) : args[i].w[0];
    }
    CType ret = sw_native_abi_type(p, f->ret_type);
    const char *symbol = p->extern_names[f - p->funcs];
    uint16_t wire = sw_extern_call(p, *symbol ? symbol : f->name, ret, wires, f->nparams, params, line);
    if (ret.base == TY_I32) wire = sw_actor_norm(wire, 32, false);
    if (ret.base == TY_U16) wire = sw_actor_norm(wire, 16, true);
    SwVal result = {.type = f->ret_type, .n = 1, .w = {wire}};
    /* The +0 result may alias an argument or belong to this pool. */
    if (p->types[f->ret_type].kind == SW_T_NSSTRING) result = sw_nsstring_copy(p, wire, f->ret_type, line);
    if (strings) {
        for (int i = 0; i < f->nparams; i++)
            if (p->types[f->ptypes[i]].kind == SW_T_NSSTRING)
                sw_objc_send(p, NULL, "release", wires[i], NULL, 0);
        sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPop", 'v', "@"), &pool, 1);
    }
    return result;
}

static SwVal sw_foundation_text(SwiftParser *p, uint16_t obj, int line) {
    uint16_t encoding = sw_const(4);
    uint16_t len = sw_objc_send(p, NULL, "lengthOfBytesUsingEncoding:", obj, &encoding, 1);
    uint16_t bytes = sw_objc_send(p, NULL, "UTF8String", obj, NULL, 0);
    uint16_t dst = sw_field_arena_alloc_words(p, len, line);
    sw_unpack_bytes(p, dst, bytes, len, line);
    return (SwVal){.type = SW_TYPE_STRING, .n = 2, .w = {dst, len}};
}

static SwVal sw_nsstring_range(SwiftParser *p, SwVal value, int search, int line) {
    sw_expect_sym(p, "(");
    SwVal needle = {0}, range = {0};
    int from = !search && !strcmp(p->lex.t.text, "from");
    if (search) {
        sw_foundation_label(p, "of");
        needle = sw_convert(p, sw_expr(p, 1), SW_TYPE_STRING, line);
        sw_expect_sym(p, ",");
        sw_foundation_label(p, "range");
    } else sw_foundation_label(p, from ? "from" : "with");
    if (from) range = sw_convert(p, sw_expr(p, 1), SW_TYPE_INT, line);
    else range = sw_nsrange_argument(p, line);
    sw_expect_sym(p, ")");
    uint16_t pool = sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPush", '@', ""), NULL, 0);
    uint16_t text = sw_nsstring_object(p, value, line);
    SwVal result;
    if (search) {
        /* Use the out-parameter form to keep both UTF-16 range words
         * across the C call without a platform-specific struct return. */
        uint16_t str = sw_nsstring_object(p, needle, line);
        uint16_t out = sw_stack_buffer(p, 16);
        uint16_t args[] = {text, str, range.w[0], range.w[1], sw_const(0), out};
        CType ptr = {.base = TY_VOID, .ptr_depth = 1}, word = {.base = TY_I64};
        CType params[] = {ptr, ptr, word, word, word, ptr};
        sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), out, WIRE_NONE, sw_const(0), 0);
        sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), out, WIRE_NONE, sw_const(0), 8);
        uint16_t found = sw_extern_call(p, "CFStringFindWithOptions", (CType){.base = TY_U8}, args, 6, params, line);
        result = (SwVal){.type = range.type, .n = 2};
        for (int j = 0; j < 2; j++) {
            uint16_t part = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), out, WIRE_NONE, WIRE_NONE, 8*j);
            result.w[j] = sw_node(OP_MUX, FLAG_PURE, 0, part, sw_const(j ? 0 : INT64_MAX), found, 0);
        }
        sw_objc_reference(p, str, 0);
    } else {
        uint16_t part = sw_objc_send(p, NULL, from ? "substringFromIndex:" : "substringWithRange:",
                                     text, range.w, range.n);
        result = sw_foundation_text(p, part, line);
    }
    sw_objc_reference(p, text, 0);
    sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPop", 'v', "@"), &pool, 1);
    return result;
}

static SwVal sw_nsstring_member(SwiftParser *p, SwVal value, const char *field, int line) {
    if (!strcmp(field, "length")) return sw_nsstring_length(p, value, line);
    if (!strcmp(field, "range") || !strcmp(field, "substring"))
        return sw_nsstring_range(p, value, !strcmp(field, "range"), line);
    const char *selector;
    SwVal args[2];
    unsigned count = 0;
    int absolute = !strcmp(field, "isAbsolutePath");
    int contains = !strcmp(field, "localizedCaseInsensitiveContains");
    int compare = !strcmp(field, "caseInsensitiveCompare") || !strcmp(field, "localizedCaseInsensitiveCompare") ||
                  !strcmp(field, "localizedStandardCompare");
    char method[48];
    if (contains || compare) {
        snprintf(method, sizeof(method), "%s:", contains ? "localizedCaseInsensitiveContainsString" : field);
        selector = method;
        sw_expect_sym(p, "(");
        args[count++] = sw_convert(p, sw_expr(p, 1), SW_TYPE_STRING, line);
        sw_expect_sym(p, ")");
    } else if (absolute) selector = field;
    else if (!strcmp(field, "deletingPathExtension")) selector = "stringByDeletingPathExtension";
    else if (!strcmp(field, "deletingLastPathComponent")) selector = "stringByDeletingLastPathComponent";
    else if (!strcmp(field, "pathExtension") || !strcmp(field, "lastPathComponent")) selector = field;
    else if (!strcmp(field, "expandingTildeInPath")) selector = "stringByExpandingTildeInPath";
    else if (!strcmp(field, "standardizingPath")) selector = "stringByStandardizingPath";
    else if (!strcmp(field, "capitalized")) selector = "capitalizedString";
    else if (!strcmp(field, "uppercased")) selector = "uppercaseString";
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
    uint16_t objects[2] = {0, 0};
    for (unsigned i = 0; i < count; i++) objects[i] = sw_nsstring_object(p, args[i], line);
    uint16_t result = sw_objc_send(p, NULL, selector, receiver, objects, count);
    SwVal text;
    if (absolute || contains) text = (SwVal){.type = SW_TYPE_BOOL, .n = 1, .w = {sw_actor_norm(result, 1, true)}};
    else if (compare) text = (SwVal){.type = sw_named_type(p, "ComparisonResult"), .n = 1, .w = {result}};
    else text = sw_nsstring_copy(p, result, SW_TYPE_STRING, line);
    for (unsigned i = 0; i < count; i++) sw_objc_send(p, NULL, "release", objects[i], NULL, 0);
    sw_objc_send(p, NULL, "release", receiver, NULL, 0);
    sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPop", 'v', "@"), &pool, 1);
    return text;
}

void sw_objc_reference(SwiftParser *p, uint16_t object, int retain) {
    sw_objc_send(p, NULL, retain ? "retain" : "release", object, NULL, 0);
}

static void sw_require_objc(uint16_t value, int line) {
    uint32_t ok = cf_new_label(line);
    sw_node(OP_BRNZ, 0, 0, value, WIRE_NONE, WIRE_NONE, ok);
    sw_node(OP_BREAKPOINT, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, 0);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, ok);
}

/* Copy URL paths or NSArray strings, optionally paired with their dictionary values,
 * into independent storage before draining the autorelease pool. */
static SwVal sw_copy_foundation_entries(SwiftParser *p, uint16_t keys, uint16_t env, int urls, int line) {
    uint16_t count = sw_objc_send(p, NULL, "count", keys, NULL, 0);
    uint16_t stride = sw_const(urls ? 3 : env == WIRE_NONE ? 2 : 4);
    uint16_t words = sw_node(OP_MUL, FLAG_PURE, 0, count, stride, WIRE_NONE, 0);
    uint16_t base = sw_field_arena_alloc_words(p, sw_node(OP_ADD, FLAG_PURE, 0, words, sw_const(1), WIRE_NONE, 0), line);
    unsigned slot = sw_new_slot(p->core);
    sw_write_slot(slot, sw_const(0));
    uint32_t loop = cf_new_label(line), done = cf_new_label(line);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, loop);
    uint16_t i = sw_read_slot(slot);
    uint16_t more = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, i, count, WIRE_NONE, 0);
    sw_node(OP_BRZ, 0, 0, more, WIRE_NONE, WIRE_NONE, done);
    uint16_t offset = sw_node(OP_MUL, FLAG_PURE, 0, i, stride, WIRE_NONE, 0);
    uint16_t entry = sw_array_elem_addr(p, base, offset, line);
    uint16_t key = sw_objc_send(p, NULL, "objectAtIndex:", keys, &i, 1);
    if (urls) {
        uint16_t directory = sw_objc_send(p, NULL, "hasDirectoryPath", key, NULL, 0);
        sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), entry, WIRE_NONE, directory, 16);
        key = sw_objc_send(p, NULL, "path", key, NULL, 0);
    }
    uint16_t value = env == WIRE_NONE ? WIRE_NONE : sw_objc_send(p, NULL, "objectForKey:", env, &key, 1);
    for (int j = 0; j < (env == WIRE_NONE ? 1 : 2); j++) {
        uint16_t str = j ? value : key, encoding = sw_const(4);
        uint16_t len = sw_objc_send(p, NULL, "lengthOfBytesUsingEncoding:", str, &encoding, 1);
        uint16_t bytes = sw_objc_send(p, NULL, "UTF8String", str, NULL, 0);
        sw_require_objc(bytes, line);
        uint16_t capacity = sw_node(OP_ADD, FLAG_PURE, 0, len, sw_const(1), WIRE_NONE, 0);
        uint16_t dst = sw_field_arena_alloc_words(p, capacity, line);
        sw_unpack_bytes(p, dst, bytes, len, line);
        sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), entry, WIRE_NONE, dst, 16*j);
        sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), entry, WIRE_NONE, len, 16*j + 8);
    }
    sw_write_slot(slot, sw_node(OP_ADD, FLAG_PURE, 0, i, sw_const(1), WIRE_NONE, 0));
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, loop);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
    int elem = urls ? sw_type_intern(p, SW_T_URL, 0, 0) : SW_TYPE_STRING;
    int type = env == WIRE_NONE ? sw_array_type(p, elem, line) :
        sw_dict_type(p, SW_TYPE_STRING, SW_TYPE_STRING, line);
    return (SwVal){.type = type, .n = 2, .w = {base, count}};
}

static SwVal sw_process_snapshot(SwiftParser *p, int line, int arguments) {
    uint16_t pool = sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPush", '@', ""), NULL, 0);
    uint16_t cls = sw_objc_lookup(p, "objc_getClass", "NSProcessInfo");
    uint16_t info = sw_objc_send(p, "NSProcessInfo", "processInfo", cls, NULL, 0);
    uint16_t env = arguments ? WIRE_NONE : sw_objc_send(p, NULL, "environment", info, NULL, 0);
    uint16_t keys = arguments ? sw_objc_send(p, NULL, "arguments", info, NULL, 0)
                              : sw_objc_send(p, NULL, "allKeys", env, NULL, 0);
    SwVal result = sw_copy_foundation_entries(p, keys, env, 0, line);
    sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPop", 'v', "@"), &pool, 1);
    return result;
}

SwVal sw_current_directory(SwiftParser *p, int line) {
    SwVal manager = {.type = sw_named_type(p, "FileManager"), .n = 1,
                     .w = {sw_system_singleton(p, SW_T_FILE_MANAGER, line)}};
    return sw_file_manager_member(p, manager, "currentDirectoryPath", line);
}

SwVal sw_environment_string(SwiftParser *p, SwVal key, SwVal fallback, int line) {
    uint16_t pool = sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPush", '@', ""), NULL, 0);
    uint16_t cls = sw_objc_lookup(p, "objc_getClass", "NSProcessInfo");
    uint16_t info = sw_objc_send(p, "NSProcessInfo", "processInfo", cls, NULL, 0);
    uint16_t env = sw_objc_send(p, NULL, "environment", info, NULL, 0);
    uint16_t str = sw_nsstring_object(p, key, line);
    uint16_t obj = sw_objc_send(p, NULL, "objectForKey:", env, &str, 1);
    sw_objc_reference(p, str, 0);
    SwVal value = sw_native_bytes_optional(p, obj, 1, line);
    sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPop", 'v', "@"), &pool, 1);
    for (int i = 0; i < 2; i++)
        fallback.w[i] = sw_node(OP_MUX, FLAG_PURE, 0, value.w[i+1], fallback.w[i], value.w[0], 0);
    return fallback;
}

SwVal sw_process_environment(SwiftParser *p, int line) {
    return sw_process_snapshot(p, line, 0);
}

SwVal sw_command_line_arguments(SwiftParser *p, int line) {
    return sw_process_snapshot(p, line, 1);
}

/* Adapt the one-shot Foundation redirect block to Swift (URLRequest?) -> Void.
 * Its copy survives until the delegate supplies a decision. */
static uint16_t sw_url_cstring(const char *text);

static void sw_register_redirect(SwiftParser *p, SwClass *cd, uint16_t cls, int line) {
    for (int i = 0; i < cd->nmethods; i++) {
        SwFunc *m = &cd->methods[i];
        char (*labels)[48] = cd->method_labels[i];
        if (strcmp(m->name, "urlSession") || m->nparams != 5 ||
            strcmp(labels[0], "_") || strcmp(labels[1], "task") ||
            strcmp(labels[2], "willPerformHTTPRedirection") || strcmp(labels[3], "newRequest") ||
            strcmp(labels[4], "completionHandler")) continue;
        SwType callback = p->types[m->ptypes[4]];
        int request = sw_type_intern(p, SW_T_URL_REQUEST, 0, 0);
        int optional = sw_type_intern(p, SW_T_OPTIONAL, 0, request);
        if (callback.kind != SW_T_CALLBACK || callback.ref != optional + 1 ||
            p->types[callback.inner].kind != SW_T_UNIT || m->has_result || m->inout_mask ||
            p->types[m->ptypes[0]].kind != SW_T_URL_SESSION ||
            p->types[m->ptypes[1]].kind != SW_T_URL_TASK ||
            p->types[m->ptypes[2]].kind != SW_T_HTTP_RESPONSE || m->ptypes[3] != request)
            sw_die(line, "unsupported URLSession redirect delegate signature");
        if (!cd->redirect_core) {
            if (g_cf.core_count + 2 > MAX_CORES) sw_die(line, "too many redirect callbacks");
            cd->redirect_core = g_cf.core_count++;
            cd->redirect_method = i;
            if (!p->redirect_completion) p->redirect_completion = g_cf.core_count++;
        }
        const char *name = "URLSession:task:willPerformHTTPRedirection:newRequest:completionHandler:";
        uint16_t imp = sw_node(OP_CORE_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, cd->redirect_core);
        uint16_t args[] = {cls, sw_objc_lookup(p, "sel_registerName", name), imp, sw_url_cstring("v@:@@@@@?")};
        sw_require_objc(sw_call_import(p, cf_objc_extern("class_addMethod", 'B', "@@**"), args, 4), line);
        return;
    }
}

static IPCore *sw_url_entry(SwiftParser *p, unsigned id, int n, int ret) {
    IPCore *core = &g_cf.cores[id];
    cf_reset_core(core);
    snprintf(core->name, sizeof(core->name), "__swift_url_%u", id);
    core->is_static = core->is_defined = true;
    core->ret_type = (CType){.base = ret};
    core->num_params = n;
    core->param_offset = cf_reserve_param_types(n);
    for (int j = 0; j < n; j++) {
        g_cf.param_types[core->param_offset + j] = (CType){.base = TY_I64};
        (void)sw_new_slot(core);
    }
    core->start_node = g_cf.node_count;
    p->core = core;
    return core;
}

static void sw_emit_redirect(SwiftParser *p, SwClass *cd) {
    IPCore *core;
    if (cd) {
        SwFunc *m = &cd->methods[cd->redirect_method];
        core = sw_url_entry(p, cd->redirect_core, 7, TY_VOID);
        uint16_t block = sw_read_slot(6);
        uint16_t copy = sw_call_import(p, cf_objc_extern("_Block_copy", '@', "@"), &block, 1);
        uint16_t env = sw_alloc_words(p, 2, "redirect handler", m->body_line);
        uint16_t code = sw_node(OP_CORE_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, p->redirect_completion);
        sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), env, WIRE_NONE, code, 0);
        sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), env, WIRE_NONE, copy, 8);
        uint16_t closure = sw_node(OP_SUB, FLAG_PURE, 0, sw_const(0), env, WIRE_NONE, 0);
        uint16_t args[] = {sw_read_slot(0), sw_read_slot(2), sw_read_slot(3), sw_read_slot(4), sw_read_slot(5), closure};
        sw_call_raw(p, m->core, args, 6, m->body_line);
    } else {
        core = sw_url_entry(p, p->redirect_completion, 3, TY_I64);
        uint16_t block = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), sw_read_slot(2), WIRE_NONE, WIRE_NONE, 8);
        uint16_t invoke = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), block, WIRE_NONE, WIRE_NONE, 16);
        uint16_t request = sw_node(OP_MUX, FLAG_PURE, 0, sw_read_slot(1), sw_const(0), sw_read_slot(0), 0);
        uint16_t args[] = {block, request};
        sw_call_target(p, 0, invoke, args, 2, SW_TYPE_INT, NULL, 0, 0);
        sw_call_import(p, cf_objc_extern("_Block_release", 'v', "@"), &block, 1);
    }
    sw_node(OP_RET, 0, 0, cd ? WIRE_NONE : sw_const(0), WIRE_NONE, WIRE_NONE, 0);
    core->end_node = g_cf.node_count;
    sw_batch_boundary();
}

static uint16_t sw_action_selector(SwiftParser *p, SwFunc *m) {
    char selector[64];
    snprintf(selector, sizeof(selector), "%s%s", m->name, m->nparams ? ":" : "");
    return sw_objc_lookup(p, "sel_registerName", selector);
}

static uint16_t sw_parse_selector(SwiftParser *p, SwClass *cd, int line) {
    sw_expect_sym(p, "#");
    sw_expect_word(p, "selector");
    sw_expect_sym(p, "(");
    if (p->type_scope != cd->type_id || (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, cd->name))) {
        sw_expect_word(p, cd->name);
        sw_expect_sym(p, ".");
    }
    if (p->lex.t.kind != SW_ID) sw_die(line, "expected action method name");
    SwToken name = p->lex.t;
    sw_next(&p->lex);
    int arity = -1;
    if (sw_accept_sym(p, "(")) {
        arity = 0;
        if (!sw_accept_sym(p, ")")) {
            sw_expect_word(p, "_");
            sw_expect_sym(p, ":");
            sw_expect_sym(p, ")");
            arity = 1;
        }
    }
    sw_expect_sym(p, ")");
    SwFunc *match = NULL;
    for (int i = 0; i < cd->nmethods; i++) {
        SwFunc *m = &cd->methods[i];
        if (!cd->objc_actions[i] || m->is_getter || strcmp(m->name, name.text) ||
            (arity >= 0 && m->nparams != arity)) continue;
        if (match) sw_die(line, "ambiguous selector '%s'", name.text);
        match = m;
    }
    if (!match) sw_die(line, "unknown @objc action '%s'", name.text);
    return sw_action_selector(p, match);
}

/* An NSView has private ivars before our Swift fields. Use the runtime's
 * offset, and keep the native receiver in the first word of the Swift state. */
static uint16_t sw_view_state(SwiftParser *p, SwClass *cd, uint16_t obj) {
    uint16_t offset = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), sw_glob_addr(cd->objc_class_off),
                              WIRE_NONE, WIRE_NONE, 8);
    return sw_node(OP_ADD, FLAG_PURE, 0, obj, offset, WIRE_NONE, 0);
}

static void sw_emit_actions(SwiftParser *p, SwClass *cd) {
    for (int i = 0; i < cd->nmethods; i++) {
        if (!cd->objc_actions[i]) continue;
        SwFunc *m = &cd->methods[i];
        if (m->is_getter) {
            int fp = m->ret_type == SW_TYPE_DOUBLE;
            for (int set = 0; set <= !!m->setter_core; set++) {
                unsigned id = cd->objc_actions[i] + set;
                IPCore *core = sw_url_entry(p, id, 2 + set, set ? TY_VOID : fp ? TY_F64 : TY_I64);
                snprintf(core->name, sizeof(core->name), "__swift_accessor_%u", id);
                uint16_t args[2] = {sw_read_slot(0)};
                if (cd->view_dealloc) args[0] = sw_view_state(p, cd, args[0]);
                if (set && fp) {
                    core->slots[2].is_fp = 1;
                    g_cf.param_types[core->param_offset + 2] = (CType){.base = TY_F64};
                    args[1] = sw_double_bits(p, sw_node(OP_FFLOP_RD, FLAG_PURE | FLAG_FLOAT, 0,
                                                       WIRE_NONE, WIRE_NONE, WIRE_NONE, 2), 0);
                } else if (set) args[1] = sw_actor_norm(sw_read_slot(2), 1, true);
                uint16_t result = sw_call_raw(p, set ? m->setter_core : m->core, args, 1 + set, m->body_line);
                if (!set && fp) result = sw_double_bits(p, result, 1);
                sw_node(OP_RET, !set && fp ? FLAG_FLOAT : 0, 0, set ? WIRE_NONE : result, WIRE_NONE, WIRE_NONE, 0);
                core->end_node = g_cf.node_count;
                sw_batch_boundary();
            }
            continue;
        }
        IPCore *core = sw_url_entry(p, cd->objc_actions[i], 2 + m->nparams, TY_VOID);
        snprintf(core->name, sizeof(core->name), "__swift_action_%u", cd->objc_actions[i]);
        /* The Objective-C caller supplies self, _cmd and an optional borrowed
         * sender. Swift receives self and the sender's three-word Any value. */
        uint16_t args[4] = {sw_read_slot(0)};
        if (cd->view_dealloc) args[0] = sw_view_state(p, cd, args[0]);
        if (m->nparams) {
            args[1] = sw_const(sw_type_intern(p, SW_T_NATIVE_DELEGATE, 0, 0));
            args[2] = sw_read_slot(2);
            args[3] = sw_const(0);
        }
        sw_call_raw(p, m->core, args, m->nparams ? 4 : 1, m->body_line);
        sw_node(OP_RET, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, 0);
        core->end_node = g_cf.node_count;
        sw_batch_boundary();
    }
}

static void sw_register_actions(SwiftParser *p, SwClass *cd, uint16_t cls, uint16_t parent, int line) {
    for (int i = 0; i < cd->nmethods; i++) {
        if (!cd->objc_actions[i]) continue;
        SwFunc *m = &cd->methods[i];
        for (int set = 0; set <= (m->is_getter && m->setter_core); set++) {
            uint16_t imp = sw_node(OP_CORE_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, cd->objc_actions[i] + set);
            uint16_t sel;
            const char *encoding = m->nparams ? "v@:@" : "v@:";
            if (set) {
                char name[64];
                snprintf(name, sizeof(name), "set%c%s:", toupper((unsigned char)m->name[0]), m->name + 1);
                sel = sw_objc_lookup(p, "sel_registerName", name);
            } else sel = sw_action_selector(p, m);
            if (m->is_getter)
                encoding = m->ret_type == SW_TYPE_DOUBLE ? (set ? "v@:d" : "d@:") : (set ? "v@:B" : "B@:");
            uint16_t method[] = {cls, sel, imp, sw_url_cstring(encoding)};
            /* Never replace an inherited IMP. */
            uint16_t inherited[] = {parent, sel};
            uint16_t prior = sw_call_import(p, cf_objc_extern("class_getInstanceMethod", '@', "@@"), inherited, 2);
            sw_require_objc(sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, prior, sw_const(0), WIRE_NONE, 0), line);
            sw_require_objc(sw_call_import(p, cf_objc_extern("class_addMethod", 'B', "@@**"), method, 4), line);
        }
    }
}

/* class_createInstance zeroes the extra storage after NSObject. */
uint16_t sw_objc_instance(SwiftParser *p, SwClass *cd, int line) {
    char name[96];
    snprintf(name, sizeof(name), "CFabricSwift_%d_%s", cd->type_id, cd->name);
    uint16_t slot = sw_glob_addr(cd->objc_class_off);
    uint16_t cls = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), slot, WIRE_NONE, WIRE_NONE, 0);
    uint32_t ready = cf_new_label(line);
    sw_node(OP_BRNZ, 0, 0, cls, WIRE_NONE, WIRE_NONE, ready);
    uint32_t off = cf_store_literal(name, strlen(name) + 1);
    uint16_t args[] = {sw_objc_lookup(p, "objc_getClass", "NSObject"),
                       sw_node(OP_STR_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, off),
                       sw_const(0)};
    cls = sw_call_import(p, cf_objc_extern("objc_allocateClassPair", '@', "@*Q"), args, 3);
    sw_require_objc(cls, line);
    for (int i = 0; i < cd->nproto; i++) {
        const char *proto = sw_delegate_protocol(p->protocols[cd->protos[i]].name);
        if (!proto) continue;
        uint16_t params[] = {cls, sw_objc_lookup(p, "objc_getProtocol", proto)};
        sw_require_objc(params[1], line);
        sw_call_import(p, cf_objc_extern("class_addProtocol", 'B', "@@"), params, 2);
    }
    sw_register_actions(p, cd, cls, args[0], line);
    sw_register_redirect(p, cd, cls, line);
    sw_call_import(p, cf_objc_extern("objc_registerClassPair", 'v', "@"), &cls, 1);
    uint16_t size = sw_call_import(p, cf_objc_extern("class_getInstanceSize", 'Q', "@"), &cls, 1);
    sw_require_objc(sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, size, sw_const(8), WIRE_NONE, 0), line);
    sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), slot, WIRE_NONE, cls, 0);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, ready);
    cls = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), slot, WIRE_NONE, WIRE_NONE, 0);
    uint16_t alloc[] = {cls, sw_const(cd->total_nvals * 8)};
    uint16_t obj = sw_call_import(p, cf_objc_extern("class_createInstance", '@', "@Q"), alloc, 2);
    sw_require_objc(obj, line);
    return sw_objc_send(p, NULL, "init", obj, NULL, 0);
}

static uint16_t sw_objc_new(SwiftParser *p, const char *name) {
    uint16_t cls = sw_objc_lookup(p, "objc_getClass", name);
    return sw_objc_send(p, "NSObject", "new", cls, NULL, 0);
}

static SwVal sw_dispatch_item(SwiftParser *p, int type, int line) {
    int labeled = sw_accept_sym(p, "(");
    if (labeled) sw_foundation_label(p, "block");
    int callback = sw_type_intern(p, SW_T_CALLBACK, 0, sw_type_intern(p, SW_T_UNIT, 0, 0));
    SwVal body = p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "{")
        ? sw_closure_value(p, callback, line) : sw_convert(p, sw_expr(p, 1), callback, line);
    if (labeled) sw_expect_sym(p, ")");
    uint16_t args[] = {sw_const(0), sw_native_block(p, &p->dispatch_handler, body.w[0], line)};
    uint16_t block = sw_call_import(p, cf_objc_extern("dispatch_block_create", '@', "Q@"), args, 2);
    sw_require_objc(block, line);
    SwVal item = {.type = type, .n = 1, .w = {block}};
    sw_owned_result(p, item, line);
    return item;
}

static SwVal sw_dispatch_item_member(SwiftParser *p, SwVal item, const char *field, int line) {
    if (!strcmp(field, "isCancelled")) {
        uint16_t raw = sw_call_import(p, cf_objc_extern("dispatch_block_testcancel", 'q', "@"), item.w, 1);
        return (SwVal){.type = SW_TYPE_BOOL, .n = 1, .w = {sw_compare(CC_NE, raw, sw_const(0))}};
    }
    sw_expect_sym(p, "(");
    sw_expect_sym(p, ")");
    if (!strcmp(field, "cancel")) {
        sw_call_import(p, cf_objc_extern("dispatch_block_cancel", 'v', "@"), item.w, 1);
    } else if (!strcmp(field, "perform")) {
        /* Invoke the dispatch block itself so libdispatch observes cancellation. */
        uint16_t invoke = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), item.w[0], WIRE_NONE, WIRE_NONE, 16);
        uint16_t arg = sw_node(OP_ARG, 0, 0, item.w[0], WIRE_NONE, WIRE_NONE, 8);
        g_cf.nodes[arg].next = UINT16_MAX;
        uint16_t call = sw_node(OP_CALL_IND, 0, 1, invoke, WIRE_NONE, WIRE_NONE, 1);
        g_cf.nodes[call].next = 0;
        p->core->has_calls = true;
    } else sw_die(line, "unsupported DispatchWorkItem member '%s'", field);
    return sw_void_value();
}

static SwVal sw_queue_new(SwiftParser *p, int line) {
    if (!cf_target_darwin() || (g_cf.cli_flags & CLI_VERILOG))
        sw_die(line, "DispatchQueue requires native macOS");
    if (sw_accept_sym(p, ".")) {
        sw_expect_word(p, "global");
        sw_expect_sym(p, "(");
        int qos = 0x15;
        if (!sw_accept_sym(p, ")")) {
            sw_expect_word(p, "qos");
            sw_expect_sym(p, ":");
            sw_expect_sym(p, ".");
            static const struct { const char *name; int value; } classes[] = {
                {"userInteractive", 0x21}, {"userInitiated", 0x19}, {"default", 0x15},
                {"utility", 0x11}, {"background", 9}, {"unspecified", 0}
            };
            qos = -1;
            for (unsigned i = 0; i < sizeof(classes) / sizeof(classes[0]); i++)
                if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, classes[i].name)) qos = classes[i].value;
            if (qos < 0) sw_die(line, "unknown dispatch quality of service");
            sw_next(&p->lex);
            sw_expect_sym(p, ")");
        }
        uint16_t args[] = {sw_const(qos), sw_const(0)};
        uint16_t queue = sw_call_import(p, cf_objc_extern("dispatch_get_global_queue", '@', "qQ"), args, 2);
        return (SwVal){.type = sw_type_intern(p, SW_T_QUEUE, 0, 0), .n = 1, .w = {queue}};
    }
    sw_expect_sym(p, "(");
    if (p->lex.t.kind != SW_ID || strcmp(p->lex.t.text, "label")) sw_die(line, "expected DispatchQueue(label:)");
    sw_next(&p->lex);
    sw_expect_sym(p, ":");
    SwVal label = sw_expr(p, 1);
    sw_expect_sym(p, ")");
    if (label.type != SW_TYPE_STRING) sw_die(line, "DispatchQueue label requires String");
    uint16_t args[] = {sw_packed_bytes(p, label, 1, line), sw_const(0)};
    uint16_t queue = sw_call_import(p, cf_objc_extern("dispatch_queue_create", '@', "*@"), args, 2);
    SwVal result = {.type = sw_type_intern(p, SW_T_QUEUE, 0, 0), .n = 1, .w = {queue}};
    sw_owned_result(p, result, line);
    return result;
}

static SwVal sw_queue_label(SwiftParser *p, SwVal queue, int line) {
    uint16_t pool = sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPush", '@', ""), NULL, 0);
    uint16_t label = sw_call_import(p, cf_objc_extern("dispatch_queue_get_label", '*', "@"), queue.w, 1);
    uint16_t cls = sw_objc_lookup(p, "objc_getClass", "NSString");
    uint16_t str = sw_objc_send(p, "NSString", "stringWithUTF8String:", cls, &label, 1);
    SwVal text = sw_nsstring_copy(p, str, SW_TYPE_STRING, line);
    sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPop", 'v', "@"), &pool, 1);
    return text;
}

static SwVal sw_timer_new(SwiftParser *p, int line) {
    if (!cf_target_darwin() || (g_cf.cli_flags & CLI_VERILOG))
        sw_die(line, "DispatchSource requires native macOS");
    sw_expect_sym(p, ".");
    int reader = p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "makeReadSource");
    if (!reader && (p->lex.t.kind != SW_ID || strcmp(p->lex.t.text, "makeTimerSource")))
        sw_die(line, "expected DispatchSource.makeTimerSource or makeReadSource");
    sw_next(&p->lex);
    sw_expect_sym(p, "(");
    uint16_t queue = sw_const(0), handle = sw_const(0);
    if (reader) {
        sw_foundation_label(p, "fileDescriptor");
        int fd = sw_type_intern(p, SW_T_INT32, 0, 0);
        handle = sw_convert(p, sw_typed_expr(p, fd), fd, line).w[0];
    }
    if (!sw_accept_sym(p, ")")) {
        if (reader) sw_expect_sym(p, ",");
        if (p->lex.t.kind != SW_ID || strcmp(p->lex.t.text, "queue")) sw_die(line, "expected queue:");
        sw_next(&p->lex);
        sw_expect_sym(p, ":");
        SwVal value = sw_expr(p, 1);
        if (value.type < 0 || p->types[value.type].kind != SW_T_QUEUE) sw_die(line, "expected DispatchQueue");
        queue = value.w[0];
        sw_expect_sym(p, ")");
    }
    /* DISPATCH_SOURCE_TYPE_TIMER is the address of an exported data
     * symbol. Resolve it in the target process (Darwin RTLD_DEFAULT). */
    const char *name = reader ? "_dispatch_source_type_read" : "_dispatch_source_type_timer";
    uint32_t off = cf_store_literal(name, strlen(name) + 1);
    uint16_t symbol = sw_node(OP_STR_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, off);
    uint16_t lookup[] = {sw_const(-2), symbol};
    uint16_t type = sw_call_import(p, cf_objc_extern("dlsym", '@', "@*"), lookup, 2);
    uint16_t args[] = {type, handle, sw_const(0), queue};
    uint16_t source = sw_call_import(p, cf_objc_extern("dispatch_source_create", '@', "@QQ@"), args, 4);
    SwVal result = {.type = sw_type_intern(p, SW_T_TIMER, reader, 0), .n = 1, .w = {source}};
    sw_owned_result(p, result, line);
    return result;
}

static SwVal sw_int_initializer(SwiftParser *p, SwVal text, int exact, int radix, int line);

static SwVal sw_timer_member(SwiftParser *p, SwVal value, const char *field, int line) {
    if (!p->types[value.type].ref && !strcmp(field, "schedule")) {
        sw_expect_sym(p, "(");
        sw_foundation_label(p, "deadline");
        sw_expect_sym(p, ".");
        sw_expect_word(p, "now");
        sw_expect_sym(p, "(");
        sw_expect_sym(p, ")");
        uint16_t delta = sw_const(0);
        if (sw_accept_sym(p, "+")) {
            SwVal seconds = sw_typed_expr(p, SW_TYPE_DOUBLE);
            SwVal scale = {.type = SW_TYPE_INT, .n = 1, .w = {sw_const(1000000000)}};
            if (seconds.type == SW_TYPE_DOUBLE) {
                scale = sw_float_convert(p, scale, SW_TYPE_DOUBLE, line);
                delta = sw_int_initializer(p, sw_binary(p, seconds, "*", scale, line), 0, 10, line).w[0];
            } else delta = sw_binary(p, sw_convert(p, seconds, SW_TYPE_INT, line), "*", scale, line).w[0];
        }
        sw_expect_sym(p, ")");
        uint16_t time[] = {sw_const(0), delta};
        uint16_t deadline = sw_call_import(p, cf_objc_extern("dispatch_time", 'Q', "Qq"), time, 2);
        uint16_t args[] = {value.w[0], deadline, sw_const(-1), sw_const(0)};
        sw_call_import(p, cf_objc_extern("dispatch_source_set_timer", 'v', "@QQQ"), args, 4);
        return sw_void_value();
    }
    if (!strcmp(field, "setEventHandler") || !strcmp(field, "setCancelHandler")) {
        int type = sw_type_intern(p, SW_T_CALLBACK, 0, sw_type_intern(p, SW_T_UNIT, 0, 0));
        SwVal handler = sw_closure_value(p, type, line);
        /* Dispatch copies each block independently. Sharing the source
         * context would overwrite the first callback with the second. */
        uint16_t block = sw_native_block(p, &p->dispatch_handler, handler.w[0], line);
        uint16_t args[] = {value.w[0], block};
        const char *setter = !strcmp(field, "setEventHandler") ?
            "dispatch_source_set_event_handler" : "dispatch_source_set_cancel_handler";
        sw_call_import(p, cf_objc_extern(setter, 'v', "@*"), args, 2);
        return sw_void_value();
    }
    if (!strcmp(field, "isCancelled")) {
        uint16_t raw = sw_call_import(p, cf_objc_extern("dispatch_source_testcancel", 'Q', "@"), value.w, 1);
        uint16_t flag = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE, raw, sw_const(0), WIRE_NONE, 0);
        return (SwVal){.type = SW_TYPE_BOOL, .n = 1, .w = {flag}};
    }
    const char *symbol = !strcmp(field, "resume") ? "dispatch_resume" :
                         !strcmp(field, "activate") ? "dispatch_activate" :
                         !strcmp(field, "cancel") ? "dispatch_source_cancel" : NULL;
    if (!symbol) sw_die(line, "unsupported DispatchSourceTimer member '%s'", field);
    sw_expect_sym(p, "(");
    sw_expect_sym(p, ")");
    sw_call_import(p, cf_objc_extern(symbol, 'v', "@"), value.w, 1);
    return sw_void_value();
}

static SwVal sw_formatted_integer(SwiftParser *p, SwVal value, int line) {
    sw_expect_sym(p, "(");
    int grouping = 1;
    if (!sw_accept_sym(p, ")")) {
        sw_expect_sym(p, ".");
        sw_expect_word(p, "number");
        if (sw_accept_sym(p, ".")) {
            sw_expect_word(p, "grouping");
            sw_expect_sym(p, "(");
            sw_expect_sym(p, ".");
            grouping = strcmp(p->lex.t.text, "never") != 0;
            sw_expect_word(p, grouping ? "automatic" : "never");
            sw_expect_sym(p, ")");
        }
        sw_expect_sym(p, ")");
    }
    uint16_t pool = sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPush", '@', ""), NULL, 0);
    uint16_t fmt = sw_objc_new(p, "NSNumberFormatter");
    uint16_t style = sw_const(1), grouped = sw_const(grouping);
    sw_objc_send(p, NULL, "setNumberStyle:", fmt, &style, 1);
    sw_objc_send(p, NULL, "setUsesGroupingSeparator:", fmt, &grouped, 1);
    uint16_t cls = sw_objc_lookup(p, "objc_getClass", "NSNumber");
    uint16_t number = sw_objc_send(p, "NSNumber", "numberWithLong:", cls, value.w, 1);
    uint16_t text = sw_objc_send(p, NULL, "stringFromNumber:", fmt, &number, 1);
    SwVal result = sw_nsstring_copy(p, text, SW_TYPE_STRING, line);
    sw_objc_reference(p, fmt, 0);
    sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPop", 'v', "@"), &pool, 1);
    return result;
}

static SwVal sw_iso_style(SwiftParser *p, int line) {
    if (!cf_target_darwin() || (g_cf.cli_flags & CLI_VERILOG))
        sw_die(line, "ISO8601FormatStyle requires native macOS");
    sw_expect_sym(p, "(");
    uint16_t fraction = sw_const(0);
    if (!sw_accept_sym(p, ")")) {
        sw_foundation_label(p, "includingFractionalSeconds");
        fraction = sw_bool_wire(p, sw_expr(p, 1), "includingFractionalSeconds", line);
        sw_expect_sym(p, ")");
    }
    /* NSISO8601DateFormatWithInternetDateTime plus optional milliseconds. */
    uint16_t options = sw_node(OP_MUX, FLAG_PURE, 0, sw_const(0xf73), sw_const(0x773), fraction, 0);
    return (SwVal){.type = sw_type_intern(p, SW_T_ISO_STYLE, 0, 0), .n = 1, .w = {options}};
}

static SwVal sw_iso_style_member(SwiftParser *p, SwVal style, const char *name, int line) {
    int parse = !strcmp(name, "parse");
    if (!parse && strcmp(name, "format")) sw_die(line, "unsupported ISO8601FormatStyle member");
    sw_expect_sym(p, "(");
    SwVal input = sw_expr(p, 1);
    sw_expect_sym(p, ")");
    uint16_t pool = sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPush", '@', ""), NULL, 0);
    uint16_t fmt = sw_objc_new(p, "NSISO8601DateFormatter");
    sw_objc_send(p, NULL, "setFormatOptions:", fmt, style.w, 1);
    SwVal result = sw_formatter_apply(p, fmt, input, parse, 1, line);
    sw_objc_reference(p, fmt, 0);
    sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPop", 'v', "@"), &pool, 1);
    return parse ? sw_effect_result(p, result, p->try_mode, line) : result;
}

static SwVal sw_foundation_new(SwiftParser *p, SwTKind kind, int line) {
    if (!cf_target_darwin() || (g_cf.cli_flags & CLI_VERILOG))
        sw_die(line, "Foundation constructor requires native macOS");
    sw_expect_sym(p, "(");
    sw_expect_sym(p, ")");
    if (kind == SW_T_NOTIFICATION_CONTENT) sw_load_framework(p, "/System/Library/Frameworks/UserNotifications.framework", line);
    SwVal result = {.type = sw_type_intern(p, kind, 0, 0), .n = 1,
                    .w = {sw_objc_new(p, kind == SW_T_DATE_FORMATTER ? "NSDateFormatter" :
                                             kind == SW_T_NOTIFICATION_CONTENT ? "UNMutableNotificationContent" :
                                             kind == SW_T_PROCESS ? "NSTask" : "NSPipe")}};
    sw_owned_result(p, result, line);
    return result;
}

/* Preserve argument boundaries. Each NSString is copied from Swift storage
 * and retained by the array before releasing our temporary reference. */
static uint16_t sw_string_array_object(SwiftParser *p, SwVal value, int line) {
    uint16_t array = sw_objc_new(p, "NSMutableArray");
    if (value.type == SW_TYPE_EMPTY_ARRAY) return array;
    if (value.type < 0 || p->types[value.type].kind != SW_T_VALUE_ARRAY ||
        p->types[value.type].inner != SW_TYPE_STRING) sw_die(line, "expected [String] for Foundation array");
    unsigned slot = sw_new_slot(p->core);
    sw_write_slot(slot, sw_const(0));
    uint32_t loop = cf_new_label(line), done = cf_new_label(line);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, loop);
    uint16_t i = sw_read_slot(slot);
    uint16_t more = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, i, value.w[1], WIRE_NONE, 0);
    sw_node(OP_BRZ, 0, 0, more, WIRE_NONE, WIRE_NONE, done);
    uint16_t off = sw_node(OP_ADD, FLAG_PURE, 0, i, i, WIRE_NONE, 0);
    uint16_t addr = sw_array_elem_addr(p, value.w[0], off, line);
    SwVal text = {.type = SW_TYPE_STRING, .n = 2};
    for (int j = 0; j < 2; j++)
        text.w[j] = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), addr, WIRE_NONE, WIRE_NONE, 8*j);
    uint16_t str = sw_nsstring_object(p, text, line);
    sw_objc_send(p, NULL, "addObject:", array, &str, 1);
    sw_objc_reference(p, str, 0);
    sw_write_slot(slot, sw_node(OP_ADD, FLAG_PURE, 0, i, sw_const(1), WIRE_NONE, 0));
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, loop);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
    return array;
}

/* Keep file paths directly usable by POSIX. Bit 0 records a trailing
 * directory separator, bit 1 selects serialized URL text instead of a path. */
static uint16_t sw_foundation_url(SwiftParser *p, SwVal value, int line) {
    uint16_t path = sw_nsstring_object(p, value, line);
    uint16_t cls = sw_objc_lookup(p, "objc_getClass", "NSURL");
    unsigned slot = sw_new_slot(p->core);
    uint32_t file = cf_new_label(line), done = cf_new_label(line);
    uint16_t serialized = sw_node(OP_AND, FLAG_PURE, 0, value.w[2], sw_const(2), WIRE_NONE, 0);
    sw_node(OP_BRZ, 0, 0, serialized, WIRE_NONE, WIRE_NONE, file);
    sw_write_slot(slot, sw_objc_send(p, "NSURL", "URLWithString:", cls, &path, 1));
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, file);
    uint16_t args[] = {path, value.w[2]};
    sw_write_slot(slot, sw_objc_send(p, "NSURL", "fileURLWithPath:isDirectory:", cls, args, 2));
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
    sw_objc_reference(p, path, 0);
    return sw_read_slot(slot);
}

static SwVal sw_url_snapshot(SwiftParser *p, uint16_t url, int line) {
    uint16_t file = sw_objc_send(p, NULL, "isFileURL", url, NULL, 0);
    uint16_t dir = sw_objc_send(p, NULL, "hasDirectoryPath", url, NULL, 0);
    uint16_t path = sw_objc_send(p, NULL, "path", url, NULL, 0);
    uint16_t absolute = sw_objc_send(p, NULL, "absoluteString", url, NULL, 0);
    SwVal text = sw_foundation_text(p, sw_node(OP_MUX, FLAG_PURE, 0, path, absolute, file, 0), line);
    uint16_t tag = sw_node(OP_MUX, FLAG_PURE, 0, sw_const(0), sw_const(2), file, 0);
    uint16_t flags = sw_node(OP_OR, FLAG_PURE, 0, tag, dir, WIRE_NONE, 0);
    return (SwVal){.type = sw_type_intern(p, SW_T_URL, 0, 0), .n = 3, .w = {text.w[0], text.w[1], flags}};
}

static uint16_t sw_nullable_url(SwiftParser *p, SwVal base, int line) {
    uint16_t parent = sw_const(0);
    if (base.type != SW_TYPE_NIL) {
        int type = sw_type_intern(p, SW_T_URL, 0, 0);
        if (sw_is_optional(p, base.type)) {
            unsigned slot = sw_new_slot(p->core);
            sw_write_slot(slot, parent);
            uint32_t done = cf_new_label(line);
            sw_node(OP_BRZ, 0, 0, base.w[0], WIRE_NONE, WIRE_NONE, done);
            sw_write_slot(slot, sw_foundation_url(p, sw_convert(p, sw_optional_payload(p, base, line), type, line), line));
            sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
            parent = sw_read_slot(slot);
        } else parent = sw_foundation_url(p, sw_convert(p, base, type, line), line);
    }
    return parent;
}

SwVal sw_relative_file_url(SwiftParser *p, SwVal path, uint16_t directory, SwVal base, int line) {
    uint16_t pool = sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPush", '@', ""), NULL, 0);
    uint16_t parent = sw_nullable_url(p, base, line);
    uint16_t cls = sw_objc_lookup(p, "objc_getClass", "NSURL");
    int explicit_dir = directory != WIRE_NONE;
    uint16_t args[] = {sw_nsstring_object(p, path, line), explicit_dir ? directory : parent, parent};
    const char *sel = explicit_dir ? "fileURLWithPath:isDirectory:relativeToURL:" : "fileURLWithPath:relativeToURL:";
    uint16_t url = sw_objc_send(p, "NSURL", sel, cls, args, explicit_dir ? 3 : 2);
    sw_objc_reference(p, args[0], 0);
    SwVal value = sw_url_snapshot(p, url, line);
    sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPop", 'v', "@"), &pool, 1);
    return value;
}

static SwVal sw_optional_url_snapshot(SwiftParser *p, uint16_t obj, int line) {
    SwVal url = sw_url_snapshot(p, obj, line);
    uint16_t ok = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE, obj, sw_const(0), WIRE_NONE, 0);
    return (SwVal){.type = sw_type_intern(p, SW_T_OPTIONAL, 0, url.type), .n = 4,
                   .w = {ok, url.w[0], url.w[1], url.w[2]}};
}

SwVal sw_directory_next(SwiftParser *p, SwVal entries, int line) {
    uint16_t pool = sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPush", '@', ""), NULL, 0);
    uint16_t obj = sw_objc_send(p, NULL, "nextObject", entries.w[0], NULL, 0);
    int handler = p->types[entries.type].ref;
    if (handler) {
        if (p->directory_handlers[handler-1].core != p->core)
            sw_die(line, "directory error handler captures must remain local");
        sw_capture_writeback(&p->directory_handlers[handler-1].updates);
    }
    SwVal result = sw_optional_url_snapshot(p, obj, line);
    sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPop", 'v', "@"), &pool, 1);
    return result;
}

static SwVal sw_parse_url_object(SwiftParser *p, uint16_t str, int line) {
    uint16_t cls = sw_objc_lookup(p, "objc_getClass", "NSURL");
    uint16_t url = sw_objc_send(p, "NSURL", "URLWithString:", cls, &str, 1);
    return sw_optional_url_snapshot(p, url, line);
}

SwVal sw_url_operation(SwiftParser *p, SwVal value, const char *selector, SwVal *suffix,
                       uint16_t directory, int line) {
    uint16_t pool = sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPush", '@', ""), NULL, 0);
    uint16_t url = sw_foundation_url(p, value, line);
    uint16_t args[] = {suffix ? sw_nsstring_object(p, *suffix, line) : WIRE_NONE, directory};
    int count = suffix ? (directory == WIRE_NONE ? 1 : 2) : 0;
    uint16_t result = sw_objc_send(p, NULL, selector, url, args, count);
    if (suffix) sw_objc_reference(p, args[0], 0);
    SwVal out;
    if (!strcmp(selector, "port")) {
        uint16_t ok = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE, result, sw_const(0), WIRE_NONE, 0);
        out = (SwVal){.type = sw_type_intern(p, SW_T_OPTIONAL, 0, SW_TYPE_INT), .n = 2,
                      .w = {ok, sw_objc_send(p, NULL, "longValue", result, NULL, 0)}};
    } else if (CF_CSTR_PREFIX(selector, "URLBy") || !strcmp(selector, "absoluteURL")) {
        out = sw_url_snapshot(p, sw_node(OP_MUX, FLAG_PURE, 0, result, url, result, 0), line);
    } else {
        out = sw_foundation_text(p, result, line);
        if (!strcmp(selector, "scheme") || !strcmp(selector, "host")) {
            uint16_t ok = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE, result, sw_const(0), WIRE_NONE, 0);
            out = (SwVal){.type = sw_type_intern(p, SW_T_OPTIONAL, 0, SW_TYPE_STRING), .n = 3,
                          .w = {ok, out.w[0], out.w[1]}};
        }
    }
    sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPop", 'v', "@"), &pool, 1);
    return out;
}

static SwVal sw_url_path_operation(SwiftParser *p, SwVal value, const char *selector, int line) {
    if (strcmp(selector, "URLByAppendingPathExtension:"))
        return sw_url_operation(p, value, selector, NULL, WIRE_NONE, line);
    sw_expect_sym(p, "(");
    SwVal suffix = sw_convert(p, sw_expr(p, 1), SW_TYPE_STRING, line);
    sw_expect_sym(p, ")");
    return sw_url_operation(p, value, selector, &suffix, WIRE_NONE, line);
}

static SwVal sw_components_init(SwiftParser *p, int line) {
    int type = sw_type_intern(p, SW_T_URL_COMPONENTS, 0, 0);
    SwVal value;
    if (sw_accept_sym(p, ")")) {
        value = (SwVal){.type = type, .n = 1, .w = {sw_objc_new(p, "NSURLComponents")}};
    } else {
        int url = !strcmp(p->lex.t.text, "url");
        sw_foundation_label(p, url ? "url" : "string");
        SwVal input = sw_convert(p, sw_expr(p, 1), url ? sw_type_intern(p, SW_T_URL, 0, 0) : SW_TYPE_STRING, line);
        uint16_t args[2];
        if (url) {
            sw_expect_sym(p, ",");
            sw_foundation_label(p, "resolvingAgainstBaseURL");
            args[1] = sw_bool_wire(p, sw_expr(p, 1), "resolvingAgainstBaseURL", line);
        }
        sw_expect_sym(p, ")");
        uint16_t pool = sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPush", '@', ""), NULL, 0);
        args[0] = url ? sw_foundation_url(p, input, line) : sw_nsstring_object(p, input, line);
        uint16_t cls = sw_objc_lookup(p, "objc_getClass", "NSURLComponents");
        uint16_t obj = sw_objc_send(p, "NSURLComponents", "alloc", cls, NULL, 0);
        obj = sw_objc_send(p, NULL, url ? "initWithURL:resolvingAgainstBaseURL:" : "initWithString:",
                           obj, args, url ? 2 : 1);
        if (!url) sw_objc_reference(p, args[0], 0);
        sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPop", 'v', "@"), &pool, 1);
        uint16_t ok = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE, obj, sw_const(0), WIRE_NONE, 0);
        value = (SwVal){.type = sw_type_intern(p, SW_T_OPTIONAL, 0, type), .n = 2, .w = {ok, obj}};
    }
    sw_owned_result(p, value, line);
    return value;
}

static const char *sw_components_setter(const char *name, int line) {
    static const char *fields[] = {"scheme", "host", "port", "path", "user", "password", "query", "fragment"};
    static const char *setters[] = {"setScheme:", "setHost:", "setPort:", "setPath:", "setUser:",
                                    "setPassword:", "setQuery:", "setFragment:"};
    for (unsigned i = 0; i < sizeof(fields)/sizeof(fields[0]); i++)
        if (!strcmp(name, fields[i])) return setters[i];
    sw_die(line, "unsupported URLComponents member '%s'", name);
    return NULL;
}

/* NSURLComponents is mutable. Copy before every write so another Swift
 * binding continues to observe its original component values. */
SwVal sw_components_set(SwiftParser *p, SwVal receiver, const char *name, SwVal value, int line) {
    const char *setter = sw_components_setter(name, line);
    int port = !strcmp(name, "port"), path = !strcmp(name, "path");
    int type = port ? SW_TYPE_INT : SW_TYPE_STRING;
    if (!path) type = sw_type_intern(p, SW_T_OPTIONAL, 0, type);
    value = sw_convert(p, value, type, line);
    uint16_t pool = sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPush", '@', ""), NULL, 0);
    uint16_t obj = sw_objc_send(p, NULL, "copy", receiver.w[0], NULL, 0);
    uint16_t arg, str = WIRE_NONE;
    if (port) {
        uint16_t cls = sw_objc_lookup(p, "objc_getClass", "NSNumber");
        arg = sw_objc_send(p, "NSNumber", "numberWithLong:", cls, &value.w[1], 1);
    } else {
        str = sw_nsstring_object(p, path ? value : sw_optional_payload(p, value, line), line);
        arg = str;
    }
    if (!path) arg = sw_node(OP_MUX, FLAG_PURE, 0, arg, sw_const(0), value.w[0], 0);
    sw_objc_send(p, NULL, setter, obj, &arg, 1);
    if (!port) sw_objc_reference(p, str, 0);
    sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPop", 'v', "@"), &pool, 1);
    SwVal result = {.type = receiver.type, .n = 1, .w = {obj}};
    sw_owned_result(p, result, line);
    return result;
}

static SwVal sw_components_get(SwiftParser *p, SwVal receiver, const char *name, int line) {
    int url = !strcmp(name, "url");
    int encoded_path = !strcmp(name, "percentEncodedPath");
    if (!url && !encoded_path && strcmp(name, "percentEncodedQuery") && strcmp(name, "string"))
        (void)sw_components_setter(name, line);
    uint16_t pool = sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPush", '@', ""), NULL, 0);
    uint16_t obj = sw_objc_send(p, NULL, url ? "URL" : name, receiver.w[0], NULL, 0);
    SwVal value;
    if (url) value = sw_url_snapshot(p, obj, line);
    else if (!strcmp(name, "port"))
        value = (SwVal){.type = SW_TYPE_INT, .n = 1, .w = {sw_objc_send(p, NULL, "longValue", obj, NULL, 0)}};
    else value = sw_foundation_text(p, obj, line);
    if (!encoded_path && strcmp(name, "path")) {
        memmove(value.w + 1, value.w, value.n * sizeof(value.w[0]));
        value.n++;
        value.w[0] = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE, obj, sw_const(0), WIRE_NONE, 0);
        value.type = sw_type_intern(p, SW_T_OPTIONAL, 0, value.type);
    }
    sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPop", 'v', "@"), &pool, 1);
    return value;
}

static uint16_t sw_string_dictionary_object(SwiftParser *p, SwVal headers, int line) {
    if (headers.type == SW_TYPE_NIL) return sw_const(0);
    int type = sw_dict_type(p, SW_TYPE_STRING, SW_TYPE_STRING, line);
    headers = sw_convert(p, headers, type, line);
    uint16_t dict = sw_objc_new(p, "NSMutableDictionary");
    unsigned slot = sw_new_slot(p->core);
    sw_write_slot(slot, sw_const(0));
    uint32_t loop = cf_new_label(line), done = cf_new_label(line);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, loop);
    uint16_t i = sw_read_slot(slot);
    uint16_t more = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, i, headers.w[1], WIRE_NONE, 0);
    sw_node(OP_BRZ, 0, 0, more, WIRE_NONE, WIRE_NONE, done);
    /* Each entry contains two pointer/length pairs, key first. */
    uint16_t offset = sw_node(OP_MUL, FLAG_PURE, 0, i, sw_const(4), WIRE_NONE, 0);
    uint16_t addr = sw_array_elem_addr(p, headers.w[0], offset, line);
    uint16_t args[2];
    for (int j = 0; j < 2; j++) {
        SwVal text = {.type = SW_TYPE_STRING, .n = 2};
        for (int k = 0; k < 2; k++)
            text.w[k] = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), addr, WIRE_NONE, WIRE_NONE, 16*j + 8*k);
        args[1-j] = sw_nsstring_object(p, text, line);
    }
    sw_objc_send(p, NULL, "setObject:forKey:", dict, args, 2);
    sw_objc_reference(p, args[0], 0);
    sw_objc_reference(p, args[1], 0);
    sw_write_slot(slot, sw_node(OP_ADD, FLAG_PURE, 0, i, sw_const(1), WIRE_NONE, 0));
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, loop);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
    return dict;
}

static SwVal sw_response_header(SwiftParser *p, SwVal response, int line) {
    sw_expect_sym(p, "(");
    sw_foundation_label(p, "forHTTPHeaderField");
    SwVal key = sw_convert(p, sw_expr(p, 1), SW_TYPE_STRING, line);
    sw_expect_sym(p, ")");
    uint16_t pool = sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPush", '@', ""), NULL, 0);
    uint16_t name = sw_nsstring_object(p, key, line);
    uint16_t text = sw_objc_send(p, NULL, "valueForHTTPHeaderField:", response.w[0], &name, 1);
    sw_objc_reference(p, name, 0);
    uint16_t found = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE, text, sw_const(0), WIRE_NONE, 0);
    unsigned ptr = sw_new_slot(p->core), len = sw_new_slot(p->core);
    sw_write_slot(ptr, sw_const(0));
    sw_write_slot(len, sw_const(0));
    uint32_t done = cf_new_label(line);
    sw_node(OP_BRZ, 0, 0, found, WIRE_NONE, WIRE_NONE, done);
    SwVal value = sw_nsstring_copy(p, text, SW_TYPE_STRING, line);
    sw_write_slot(ptr, value.w[0]);
    sw_write_slot(len, value.w[1]);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
    sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPop", 'v', "@"), &pool, 1);
    return (SwVal){.type = sw_type_intern(p, SW_T_OPTIONAL, 0, SW_TYPE_STRING), .n = 3,
                   .w = {found, sw_read_slot(ptr), sw_read_slot(len)}};
}

static SwVal sw_error_description(SwiftParser *p, SwVal name, uint16_t code, int line) {
    uint16_t pool = sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPush", '@', ""), NULL, 0);
    uint16_t domain = sw_nsstring_object(p, name, line);
    uint16_t cls = sw_objc_lookup(p, "objc_getClass", "NSError");
    uint16_t object = sw_objc_send(p, "NSObject", "alloc", cls, NULL, 0);
    uint16_t args[] = {domain, code, sw_const(0)};
    object = sw_objc_send(p, NULL, "initWithDomain:code:userInfo:", object, args, 3);
    sw_objc_reference(p, domain, 0);
    SwVal text = sw_foundation_text(p, sw_objc_send(p, NULL, "localizedDescription", object, NULL, 0), line);
    sw_objc_reference(p, object, 0);
    sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPop", 'v', "@"), &pool, 1);
    return text;
}

static SwVal sw_foundation_error(SwiftParser *p, int url, int line) {
    if (url && p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, ".")) {
        SwLexer look = p->lex;
        sw_next(&look);
        if (look.t.kind == SW_ID && !strcmp(look.t.text, "Code")) {
            p->lex = look;
            sw_next(&p->lex);
        }
        return sw_url_error_code(p, line);
    }
    sw_expect_sym(p, "(");
    SwVal domain;
    int type = SW_TYPE_INT;
    if (url) {
        domain = sw_string_value(p, "NSURLErrorDomain", 16, line);
        type = sw_type_intern(p, SW_T_URL_ERROR_CODE, 0, 0);
    } else {
        sw_foundation_label(p, "domain");
        domain = sw_convert(p, sw_expr(p, 1), SW_TYPE_STRING, line);
        sw_expect_sym(p, ",");
        sw_foundation_label(p, "code");
    }
    SwVal code = sw_convert(p, sw_typed_expr(p, type), type, line);
    SwVal text = {.type = SW_TYPE_INVALID};
    if (sw_accept_sym(p, ",")) {
        sw_foundation_label(p, "userInfo");
        if (!url && !strcmp(p->lex.t.text, "nil")) sw_next(&p->lex);
        else {
            sw_expect_sym(p, "[");
            if (!sw_accept_sym(p, ":")) {
                sw_expect_word(p, "NSLocalizedDescriptionKey");
                sw_expect_sym(p, ":");
                text = sw_convert(p, sw_expr(p, 1), SW_TYPE_STRING, line);
                (void)sw_accept_sym(p, ",");
            }
            sw_expect_sym(p, "]");
        }
    }
    sw_expect_sym(p, ")");
    if (text.type == SW_TYPE_INVALID) text = sw_error_description(p, domain, code.w[0], line);
    else text = sw_copy_aggregate_field(p, text, SW_TYPE_STRING, line);
    if (!url) domain = sw_copy_aggregate_field(p, domain, SW_TYPE_STRING, line);
    return (SwVal){.type = sw_type_intern(p, url ? SW_T_URL_ERROR : SW_T_NS_ERROR, 0, 0),
                   .n = url ? 3 : 5, .w = {code.w[0], text.w[0], text.w[1], domain.w[0], domain.w[1]}};
}

static SwVal sw_native_response(SwiftParser *p, int line) {
    sw_foundation_label(p, "url");
    SwVal url = sw_convert(p, sw_expr(p, 1), sw_type_intern(p, SW_T_URL, 0, 0), line);
    sw_expect_sym(p, ",");
    sw_foundation_label(p, "mimeType");
    int opt = sw_type_intern(p, SW_T_OPTIONAL, 0, SW_TYPE_STRING);
    SwVal mime = sw_convert(p, sw_expr(p, 1), opt, line);
    sw_expect_sym(p, ",");
    sw_foundation_label(p, "expectedContentLength");
    SwVal length = sw_convert(p, sw_expr(p, 1), SW_TYPE_INT, line);
    sw_expect_sym(p, ",");
    sw_foundation_label(p, "textEncodingName");
    SwVal encoding = sw_convert(p, sw_expr(p, 1), opt, line);
    sw_expect_sym(p, ")");
    uint16_t pool = sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPush", '@', ""), NULL, 0);
    uint16_t cls = sw_objc_lookup(p, "objc_getClass", "NSURLResponse");
    uint16_t obj = sw_objc_send(p, "NSObject", "alloc", cls, NULL, 0);
    uint16_t a = sw_nsstring_object(p, sw_optional_payload(p, mime, line), line);
    uint16_t b = sw_nsstring_object(p, sw_optional_payload(p, encoding, line), line);
    uint16_t args[] = {sw_foundation_url(p, url, line),
        sw_node(OP_MUX, FLAG_PURE, 0, a, sw_const(0), mime.w[0], 0), length.w[0],
        sw_node(OP_MUX, FLAG_PURE, 0, b, sw_const(0), encoding.w[0], 0)};
    obj = sw_objc_send(p, NULL, "initWithURL:MIMEType:expectedContentLength:textEncodingName:", obj, args, 4);
    sw_objc_reference(p, a, 0);
    sw_objc_reference(p, b, 0);
    sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPop", 'v', "@"), &pool, 1);
    SwVal result = {.type = sw_type_intern(p, SW_T_URL_RESPONSE, 0, 0), .n = 1, .w = {obj}};
    sw_owned_result(p, result, line);
    return result;
}

static SwVal sw_native_response_member(SwiftParser *p, SwVal value, const char *name, int line) {
    if (!strcmp(name, "url")) return sw_components_get(p, value, name, line);
    if (!strcmp(name, "expectedContentLength"))
        return (SwVal){.type = SW_TYPE_INT, .n = 1, .w = {sw_objc_send(p, NULL, name, value.w[0], NULL, 0)}};
    if (strcmp(name, "mimeType") && strcmp(name, "textEncodingName"))
        sw_die(line, "unsupported URLResponse property '%s'", name);
    uint16_t obj = sw_objc_send(p, NULL, name[0] == 'm' ? "MIMEType" : name, value.w[0], NULL, 0);
    SwVal text = sw_foundation_text(p, obj, line);
    uint16_t ok = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE, obj, sw_const(0), WIRE_NONE, 0);
    return (SwVal){.type = sw_type_intern(p, SW_T_OPTIONAL, 0, SW_TYPE_STRING), .n = 3,
                   .w = {ok, text.w[0], text.w[1]}};
}

static SwVal sw_http_response(SwiftParser *p, int line) {
    sw_foundation_label(p, "url");
    SwVal input = sw_convert(p, sw_expr(p, 1), sw_type_intern(p, SW_T_URL, 0, 0), line);
    sw_expect_sym(p, ",");
    sw_foundation_label(p, "statusCode");
    SwVal code = sw_convert(p, sw_expr(p, 1), SW_TYPE_INT, line);
    sw_expect_sym(p, ",");
    sw_foundation_label(p, "httpVersion");
    SwVal version = sw_expr(p, 1);
    if (version.type != SW_TYPE_NIL && version.type != SW_TYPE_STRING)
        sw_die(line, "expected HTTP version string or nil");
    sw_expect_sym(p, ",");
    sw_foundation_label(p, "headerFields");
    SwVal headers = sw_expr(p, 1);
    sw_expect_sym(p, ")");
    uint16_t pool = sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPush", '@', ""), NULL, 0);
    uint16_t url = sw_foundation_url(p, input, line);
    uint16_t protocol = version.type == SW_TYPE_NIL ? sw_const(0) : sw_nsstring_object(p, version, line);
    uint16_t cls = sw_objc_lookup(p, "objc_getClass", "NSHTTPURLResponse");
    uint16_t obj = sw_objc_send(p, "NSObject", "alloc", cls, NULL, 0);
    uint16_t fields = sw_string_dictionary_object(p, headers, line);
    uint16_t args[] = {url, code.w[0], protocol, fields};
    obj = sw_objc_send(p, NULL, "initWithURL:statusCode:HTTPVersion:headerFields:", obj, args, 4);
    if (headers.type != SW_TYPE_NIL) sw_objc_reference(p, fields, 0);
    if (version.type != SW_TYPE_NIL) sw_objc_reference(p, protocol, 0);
    sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPop", 'v', "@"), &pool, 1);
    int type = sw_type_intern(p, SW_T_HTTP_RESPONSE, 0, 0);
    uint16_t valid = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE, obj, sw_const(0), WIRE_NONE, 0);
    sw_owned_result(p, (SwVal){.type = type, .n = 1, .w = {obj}}, line);
    return (SwVal){.type = sw_type_intern(p, SW_T_OPTIONAL, 0, type), .n = 2, .w = {valid, obj}};
}

static void sw_init_class_fields(SwiftParser *p, SwClass *cd, uint16_t obj, int line);

/* NSURLProtocol owns the object. Its extra ivar stores the native receiver
 * followed by the fields accessed by Swift methods. */
static const char *const sw_url_selectors[] = {
    "canInitWithRequest:", "canonicalRequestForRequest:", "startLoading", "stopLoading", "dealloc"
};

static uint16_t sw_url_cstring(const char *text) {
    uint32_t off = cf_store_literal(text, strlen(text) + 1);
    return sw_node(OP_STR_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, off);
}

static uint16_t sw_url_class(SwiftParser *p, SwClass *cd, int line) {
    if (cd->has_init) sw_die(line, "custom URLProtocol initializers are unsupported");
    if (!cd->url_callbacks) {
        if (g_cf.core_count + 5 > MAX_CORES) sw_die(line, "too many URLProtocol overrides");
        cd->url_callbacks = g_cf.core_count;
        g_cf.core_count += 5;
    }
    uint16_t parent = sw_objc_lookup(p, "objc_getClass", "NSURLProtocol");
    uint16_t slot = sw_glob_addr(cd->objc_class_off);
    sw_call_import(p, cf_objc_extern("objc_sync_enter", 'i', "@"), &parent, 1);
    uint16_t cls = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), slot, WIRE_NONE, WIRE_NONE, 0);
    uint32_t ready = cf_new_label(line);
    sw_node(OP_BRNZ, 0, 0, cls, WIRE_NONE, WIRE_NONE, ready);
    char name[96];
    snprintf(name, sizeof(name), "CFabricURL_%d_%s", cd->type_id, cd->name);
    uint16_t args[] = {parent, sw_url_cstring(name), sw_const(0)};
    cls = sw_call_import(p, cf_objc_extern("objc_allocateClassPair", '@', "@*Q"), args, 3);
    sw_require_objc(cls, line);
    char encoding[32];
    snprintf(encoding, sizeof(encoding), "[%dQ]", cd->total_nvals);
    uint16_t ivar[] = {cls, sw_url_cstring("_cfSwiftState"), sw_const(cd->total_nvals * 8),
                       sw_const(3), sw_url_cstring(encoding)};
    sw_require_objc(sw_call_import(p, cf_objc_extern("class_addIvar", 'B', "@*QB*"), ivar, 5), line);
    uint16_t meta = sw_call_import(p, cf_objc_extern("object_getClass", '@', "@"), &cls, 1);
    for (int i = 0; i < 5; i++) {
        uint16_t imp = sw_node(OP_CORE_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, cd->url_callbacks + i);
        uint16_t method[] = {i < 2 ? meta : cls, sw_objc_lookup(p, "sel_registerName", sw_url_selectors[i]),
                             imp, sw_url_cstring(!i ? "B@:@" : i == 1 ? "@@:@" : "v@:")};
        sw_require_objc(sw_call_import(p, cf_objc_extern("class_addMethod", 'B', "@@**"), method, 4), line);
    }
    sw_call_import(p, cf_objc_extern("objc_registerClassPair", 'v', "@"), &cls, 1);
    uint16_t field = sw_call_import(p, cf_objc_extern("class_getInstanceVariable", '@', "@*"), ivar, 2);
    sw_require_objc(field, line);
    uint16_t offset = sw_call_import(p, cf_objc_extern("ivar_getOffset", 'q', "@"), &field, 1);
    sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), slot, WIRE_NONE, offset, 8);
    sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), slot, WIRE_NONE, cls, 0);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, ready);
    sw_call_import(p, cf_objc_extern("objc_sync_exit", 'i', "@"), &parent, 1);
    return sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), slot, WIRE_NONE, WIRE_NONE, 0);
}

static SwVal sw_url_protocol_property(SwiftParser *p, uint16_t state, const char *name, int line) {
    uint16_t obj = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), state, WIRE_NONE, WIRE_NONE, 0);
    if (!strcmp(name, "client")) {
        SwProtocol *pr = sw_protocol_requirement(p, "URLProtocolClient", line);
        if (!pr) sw_die(line, "URLProtocol client requires Foundation");
        uint16_t client = sw_objc_send(p, NULL, "client", obj, NULL, 0);
        return (SwVal){.type = sw_type_intern(p, SW_T_OPTIONAL, 0, pr->type_id), .n = 3,
                       .w = {sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE, client, sw_const(0), WIRE_NONE, 0), sw_const(0), client}};
    }
    uint16_t request = sw_objc_send(p, NULL, "request", obj, NULL, 0);
    return (SwVal){.type = sw_type_intern(p, SW_T_URL_REQUEST, 0, 0), .n = 1, .w = {request}};
}

static SwVal sw_url_client_call(SwiftParser *p, SwVal client, const char *name, int line) {
    sw_expect_sym(p, "(");
    SwVal owner = sw_expr(p, 1);
    if (!sw_is_class(p, owner.type) || !p->classes[p->types[owner.type].ref].url_protocol)
        sw_die(line, "expected URLProtocol instance");
    uint16_t args[3] = {sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), owner.w[0], WIRE_NONE, WIRE_NONE, 0)};
    const char *selector = "URLProtocolDidFinishLoading:";
    int count = 1, release = 0;
    if (!strcmp(name, "urlProtocol")) {
        sw_expect_sym(p, ",");
        SwToken label = p->lex.t;
        sw_next(&p->lex);
        sw_expect_sym(p, ":");
        SwVal value = sw_expr(p, 1);
        count = 2;
        if (!strcmp(label.text, "didLoad") && value.type >= 0 && p->types[value.type].kind == SW_T_DATA) {
            selector = "URLProtocol:didLoadData:";
            args[1] = sw_nsdata_object(p, value, line);
        } else if (!strcmp(label.text, "didReceive") && value.type >= 0 &&
                   (p->types[value.type].kind == SW_T_HTTP_RESPONSE || p->types[value.type].kind == SW_T_URL_RESPONSE)) {
            selector = "URLProtocol:didReceiveResponse:cacheStoragePolicy:";
            args[1] = value.w[0];
            sw_expect_sym(p, ",");
            sw_foundation_label(p, "cacheStoragePolicy");
            sw_expect_sym(p, ".");
            int policy = !strcmp(p->lex.t.text, "allowed") ? 0 : !strcmp(p->lex.t.text, "allowedInMemoryOnly") ? 1 :
                         !strcmp(p->lex.t.text, "notAllowed") ? 2 : -1;
            if (policy < 0) sw_die(line, "expected cache storage policy");
            sw_next(&p->lex);
            args[2] = sw_const(policy);
            count = 3;
        } else if (!strcmp(label.text, "didFailWithError")) {
            selector = "URLProtocol:didFailWithError:";
            uint16_t status = sw_error_status(p, value, line);
            unsigned code = sw_new_slot(p->core);
            sw_write_slot(code, sw_const(-1));
            SwVal domain = sw_string_value(p, "NSURLErrorDomain", 16, line);
            unsigned fields[] = {sw_new_slot(p->core), sw_new_slot(p->core)};
            for (int j = 0; j < 2; j++) sw_write_slot(fields[j], domain.w[j]);
            for (int ns = 0; ns <= 1; ns++) {
                uint32_t next = cf_new_label(line);
                sw_error_match(p, status, sw_type_intern(p, ns ? SW_T_NS_ERROR : SW_T_URL_ERROR, 0, 0), next);
                sw_write_slot(code, sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), status, WIRE_NONE, WIRE_NONE, 24));
                if (ns) for (int j = 0; j < 2; j++)
                    sw_write_slot(fields[j], sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), status, WIRE_NONE, WIRE_NONE, 48 + j*8));
                sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, next);
            }
            for (int j = 0; j < 2; j++) domain.w[j] = sw_read_slot(fields[j]);
            uint16_t cls = sw_objc_lookup(p, "objc_getClass", "NSError");
            uint16_t object = sw_objc_send(p, "NSObject", "alloc", cls, NULL, 0);
            uint16_t init[] = {sw_nsstring_object(p, domain, line), sw_read_slot(code), sw_const(0)};
            args[1] = sw_objc_send(p, NULL, "initWithDomain:code:userInfo:", object, init, 3);
            sw_objc_reference(p, init[0], 0);
            release = 1;
        } else sw_die(line, "unsupported URLProtocolClient argument");
    }
    sw_expect_sym(p, ")");
    sw_objc_send(p, NULL, selector, client.w[1], args, count);
    if (release) sw_objc_reference(p, args[1], 0);
    return sw_void_value();
}

static void sw_url_callback(SwiftParser *p, SwClass *cd, int which) {
    IPCore *core = sw_url_entry(p, cd->url_callbacks + which, which < 2 ? 3 : 2,
                                 !which ? TY_U8 : which == 1 ? TY_I64 : TY_VOID);
    int line = cd->url_line;
    uint16_t result = WIRE_NONE;
    if (which < 2) {
        SwToken member = {.line = line};
        cf_str_copy(member.text, sizeof(member.text), which ? "canonicalRequest" : "canInit");
        char name[SW_FUNCTION_NAME_SIZE];
        sw_static_name(name, sizeof(name), cd->name, &member);
        SwFunc *fn = sw_func(p, name);
        if (!fn) sw_die(line, "missing URLProtocol override '%s'", member.text);
        uint16_t request = sw_read_slot(2);
        result = sw_call_raw(p, fn->core, &request, 1, line);
        if (which) result = sw_call_import(p, cf_objc_extern("objc_autorelease", '@', "@"), &result, 1);
    } else {
        uint16_t obj = sw_read_slot(0);
        uint16_t offset = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), sw_glob_addr(cd->objc_class_off), WIRE_NONE, WIRE_NONE, 8);
        uint16_t state = sw_node(OP_ADD, FLAG_PURE, 0, obj, offset, WIRE_NONE, 0);
        uint32_t ready = cf_new_label(line);
        if (which < 4) {
            int mi = sw_class_method_index(cd, sw_url_selectors[which]);
            if (mi < 0) sw_die(line, "missing URLProtocol override '%s'", sw_url_selectors[which]);
            sw_call_import(p, cf_objc_extern("objc_sync_enter", 'i', "@"), &obj, 1);
            uint16_t live = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), state, WIRE_NONE, WIRE_NONE, 0);
            sw_node(OP_BRNZ, 0, 0, live, WIRE_NONE, WIRE_NONE, ready);
            SwCleanup scope;
            sw_cleanup_begin(p, &scope);
            sw_init_class_fields(p, cd, state, line);
            sw_cleanup_end(p, &scope, line);
            sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), state, WIRE_NONE, obj, 0);
            sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, ready);
            sw_call_import(p, cf_objc_extern("objc_sync_exit", 'i', "@"), &obj, 1);
            sw_call_raw(p, cd->methods[mi].core, &state, 1, line);
        } else {
            uint16_t live = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), state, WIRE_NONE, WIRE_NONE, 0);
            sw_node(OP_BRZ, 0, 0, live, WIRE_NONE, WIRE_NONE, ready);
            sw_call_raw(p, cd->deinit.core, &state, 1, line);
            sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, ready);
            uint16_t parent = sw_objc_lookup(p, "objc_getClass", "NSURLProtocol");
            uint16_t pair = sw_stack_buffer(p, 16);
            sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), pair, WIRE_NONE, obj, 0);
            sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), pair, WIRE_NONE, parent, 8);
            uint16_t args[] = {pair, sw_read_slot(1)};
            sw_call_import(p, cf_objc_extern("objc_msgSendSuper", 'v', "*@"), args, 2);
        }
    }
    sw_node(OP_RET, 0, 0, result, WIRE_NONE, WIRE_NONE, 0);
    core->end_node = g_cf.node_count;
    sw_batch_boundary();
}

const char *const sw_view_names[SW_VIEW_OVERRIDE_COUNT] = {
    "makeBackingLayer", "isOpaque", "isFlipped", "acceptsFirstResponder", "canBecomeKey", "canBecomeMain", "dividerThickness", "dividerColor", "constrainFrameRect", "hitTest", "viewDidChangeBackingProperties",
    "setFrameSize", "resizeSubviews", "layout", "draw", "drawDivider", "resetCursorRects", "viewDidMoveToWindow", "viewDidUnhide",
    "viewDidChangeEffectiveAppearance", "viewWillDraw", "becomeFirstResponder", "resignFirstResponder", "doCommand", "performTextFinderAction", "selectAll", "loadView", "viewDidAppear",
        "keyDown", "keyUp", "flagsChanged", "cursorUpdate", "mouseDown", "mouseUp", "mouseEntered", "mouseExited",
        "mouseDragged", "mouseMoved", "rightMouseDown", "rightMouseUp", "rightMouseDragged", "otherMouseDown",
        "otherMouseUp", "otherMouseDragged", "scrollWheel", "pressureChange", "quickLook", "performKeyEquivalent", "acceptsFirstMouse", "magnify",
        "sendEvent", "makeFirstResponder", "zoom", "toggleFullScreen",
        "draggingEntered", "draggingUpdated", "prepareForDragOperation", "performDragOperation"
};

static const char *sw_view_selector(int i) {
    static const char *const events[] = {
        "keyDown:", "keyUp:", "flagsChanged:", "cursorUpdate:", "mouseDown:", "mouseUp:", "mouseEntered:",
        "mouseExited:", "mouseDragged:", "mouseMoved:", "rightMouseDown:", "rightMouseUp:", "rightMouseDragged:",
        "otherMouseDown:", "otherMouseUp:", "otherMouseDragged:", "scrollWheel:", "pressureChangeWithEvent:",
        "quickLookWithEvent:", "performKeyEquivalent:", "acceptsFirstMouse:", "magnifyWithEvent:",
        "sendEvent:", "makeFirstResponder:", "zoom:", "toggleFullScreen:",
        "draggingEntered:", "draggingUpdated:", "prepareForDragOperation:", "performDragOperation:"
    };
    if (i >= SW_VIEW_KEY_DOWN) return events[i - SW_VIEW_KEY_DOWN];
    if (i == SW_WINDOW_CONSTRAIN) return "constrainFrameRect:toScreen:";
    if (i == SW_WINDOW_KEY) return "canBecomeKeyWindow";
    if (i == SW_WINDOW_MAIN) return "canBecomeMainWindow";
    if (i == SW_VIEW_SELECT_ALL) return "selectAll:";
    if (i == SW_VIEW_FINDER) return "performTextFinderAction:";
    if (i == SW_VIEW_COMMAND) return "doCommandBySelector:";
    if (i == SW_VIEW_RESIZE_SUBVIEWS) return "resizeSubviewsWithOldSize:";
    if (i == SW_VIEW_SIZE) return "setFrameSize:";
    if (i == SW_VIEW_HIT) return "hitTest:";
    if (i == SW_VIEW_DRAW_DIVIDER) return "drawDividerInRect:";
    if (i == SW_VIEW_DRAW) return "drawRect:";
    return sw_view_names[i];
}

static int sw_view_update_name(const char *field) {
    for (int i = SW_VIEW_BACKING; i < SW_VIEW_OVERRIDE_COUNT; i++)
        if (i != SW_VIEW_LOAD && i != SW_VIEW_APPEAR && !strcmp(field, sw_view_names[i])) return i;
    return 0;
}

static SwVal sw_drawing_init(SwiftParser *p, int type, int line) {
    int image = p->types[type].kind == SW_T_NS_IMAGE;
    sw_expect_sym(p, "(");
    sw_load_framework(p, "/System/Library/Frameworks/AppKit.framework", line);
    uint16_t obj;
    if (image) {
        sw_foundation_label(p, "size");
        int size = sw_named_type(p, "CGSize");
        SwVal value = sw_convert(p, sw_typed_expr(p, size), size, line);
        sw_expect_sym(p, ")");
        uint16_t cls = sw_objc_lookup(p, "objc_getClass", "NSImage");
        obj = sw_objc_send(p, "NSObject", "alloc", cls, NULL, 0);
        uint16_t args[] = {sw_double_bits(p, value.w[0], 1), sw_double_bits(p, value.w[1], 1)};
        obj = sw_objc_send(p, "NSImage", "initWithSize:", obj, args, 2);
    } else {
        obj = sw_objc_new(p, "NSBezierPath");
        if (!sw_accept_sym(p, ")")) {
            sw_foundation_label(p, "rect");
            int rect = sw_named_type(p, "CGRect");
            SwVal value = sw_convert(p, sw_typed_expr(p, rect), rect, line);
            sw_expect_sym(p, ")");
            uint16_t args[4];
            for (int i = 0; i < 4; i++) args[i] = sw_double_bits(p, value.w[i], 1);
            sw_objc_send(p, "NSBezierPath", "appendBezierPathWithRect:", obj, args, 4);
        }
    }
    sw_require_objc(obj, line);
    SwVal value = {.type = type, .n = 1, .w = {obj}};
    sw_owned_result(p, value, line);
    return value;
}

void sw_path_width(SwiftParser *p, SwVal path, int line) {
    SwVal width = sw_convert(p, sw_expr(p, 1), SW_TYPE_DOUBLE, line);
    uint16_t arg = sw_double_bits(p, width.w[0], 1);
    sw_objc_send(p, "NSBezierPath", "setLineWidth:", path.w[0], &arg, 1);
}

static SwVal sw_path_member(SwiftParser *p, uint16_t obj, const char *field, int line) {
    if (!strcmp(field, "lineWidth") || !strcmp(field, "elementCount")) {
        uint16_t raw = sw_objc_send(p, "NSBezierPath", field, obj, NULL, 0);
        if (!strcmp(field, "elementCount")) return (SwVal){.type = SW_TYPE_INT, .n = 1, .w = {raw}};
        return (SwVal){.type = SW_TYPE_DOUBLE, .n = 1, .w = {sw_double_bits(p, raw, 0)}};
    }
    sw_expect_sym(p, "(");
    if (!strcmp(field, "move") || !strcmp(field, "line")) {
        sw_foundation_label(p, "to");
        int point = sw_named_type(p, "CGPoint");
        SwVal value = sw_convert(p, sw_typed_expr(p, point), point, line);
        uint16_t args[] = {sw_double_bits(p, value.w[0], 1), sw_double_bits(p, value.w[1], 1)};
        sw_objc_send(p, "NSBezierPath", !strcmp(field, "move") ? "moveToPoint:" : "lineToPoint:", obj, args, 2);
    } else if (!strcmp(field, "setLineDash")) {
        int type = sw_array_type(p, SW_TYPE_DOUBLE, line);
        SwVal pattern = sw_convert(p, sw_typed_expr(p, type), type, line);
        sw_expect_sym(p, ",");
        sw_foundation_label(p, "count");
        SwVal count = sw_convert(p, sw_expr(p, 1), SW_TYPE_INT, line);
        sw_index_check(sw_compare(CC_LS, count.w[0], pattern.w[1]), line);
        sw_expect_sym(p, ",");
        sw_foundation_label(p, "phase");
        SwVal phase = sw_convert(p, sw_expr(p, 1), SW_TYPE_DOUBLE, line);
        uint16_t args[] = {pattern.w[0], count.w[0], sw_double_bits(p, phase.w[0], 1)};
        sw_objc_send(p, "NSBezierPath", "setLineDash:count:phase:", obj, args, 3);
    } else if (!strcmp(field, "stroke") || !strcmp(field, "fill") || !strcmp(field, "close")) {
        sw_objc_send(p, "NSBezierPath", !strcmp(field, "close") ? "closePath" : field, obj, NULL, 0);
    } else sw_die(line, "unsupported NSBezierPath member '%s'", field);
    sw_expect_sym(p, ")");
    return sw_void_value();
}

static SwVal sw_pasteboard(SwiftParser *p, int line) {
    int unique = !strcmp(p->lex.t.text, "withUniqueName");
    int named = sw_accept_sym(p, "(");
    uint16_t name = WIRE_NONE;
    if (named) {
        sw_foundation_label(p, "name");
        sw_expect_sym(p, ".");
        sw_expect_word(p, "find");
        sw_expect_sym(p, ")");
        const char *raw = "Apple CFPasteboard find";
        name = sw_nsstring_object(p, sw_string_value(p, raw, strlen(raw), line), line);
    } else sw_expect_word(p, unique ? "withUniqueName" : "general");
    if (unique) {
        sw_expect_sym(p, "(");
        sw_expect_sym(p, ")");
    }
    sw_load_framework(p, "/System/Library/Frameworks/AppKit.framework", line);
    uint16_t cls = sw_objc_lookup(p, "objc_getClass", "NSPasteboard");
    const char *selector = named ? "pasteboardWithName:" : unique ? "pasteboardWithUniqueName" : "generalPasteboard";
    uint16_t obj = sw_objc_send(p, "NSPasteboard", selector, cls, &name, named);
    if (named) sw_objc_reference(p, name, 0);
    sw_require_objc(obj, line);
    sw_objc_reference(p, obj, 1);
    SwVal board = {.type = sw_named_type(p, "NSPasteboard"), .n = 1, .w = {obj}};
    sw_owned_result(p, board, line);
    return board;
}

static SwVal sw_pasteboard_member(SwiftParser *p, uint16_t obj, const char *field, int line) {
    int type = sw_type_intern(p, SW_T_PASTEBOARD_TYPE, 0, 0);
    sw_expect_sym(p, "(");
    if (!strcmp(field, "clearContents")) {
        sw_expect_sym(p, ")");
        uint16_t count = sw_objc_send(p, "NSPasteboard", field, obj, NULL, 0);
        return (SwVal){.type = SW_TYPE_INT, .n = 1, .w = {count}};
    }
    if (!strcmp(field, "string")) {
        sw_foundation_label(p, "forType");
        SwVal key = sw_convert(p, sw_typed_expr(p, type), type, line);
        sw_expect_sym(p, ")");
        key.type = SW_TYPE_STRING;
        uint16_t name = sw_nsstring_object(p, key, line);
        uint16_t result = sw_objc_send(p, "NSPasteboard", "stringForType:", obj, &name, 1);
        SwVal value = sw_nsstring_copy(p, result, sw_type_intern(p, SW_T_OPTIONAL, 0, SW_TYPE_STRING), line);
        sw_objc_reference(p, name, 0);
        return value;
    }
    if (!strcmp(field, "availableType")) {
        sw_foundation_label(p, "from");
        int types = sw_array_type(p, type, line);
        SwVal list = sw_convert(p, sw_typed_expr(p, types), types, line);
        sw_expect_sym(p, ")");
        /* PasteboardType has the same two-word payload as its raw string. */
        list.type = sw_array_type(p, SW_TYPE_STRING, line);
        uint16_t array = sw_string_array_object(p, list, line);
        uint16_t result = sw_objc_send(p, "NSPasteboard", "availableTypeFromArray:", obj, &array, 1);
        SwVal value = sw_nsstring_copy(p, result, sw_type_intern(p, SW_T_OPTIONAL, 0, type), line);
        sw_objc_reference(p, array, 0);
        return value;
    }
    if (!strcmp(field, "setString")) {
        SwVal text = sw_convert(p, sw_expr(p, 1), SW_TYPE_STRING, line);
        sw_expect_sym(p, ",");
        sw_foundation_label(p, "forType");
        SwVal key = sw_convert(p, sw_typed_expr(p, type), type, line);
        sw_expect_sym(p, ")");
        key.type = SW_TYPE_STRING;
        uint16_t args[] = {sw_nsstring_object(p, text, line), sw_nsstring_object(p, key, line)};
        uint16_t ok = sw_objc_send(p, "NSPasteboard", "setString:forType:", obj, args, 2);
        for (int i = 0; i < 2; i++) sw_objc_reference(p, args[i], 0);
        return (SwVal){.type = SW_TYPE_BOOL, .n = 1, .w = {sw_actor_norm(ok, 1, true)}};
    }
    if (strcmp(field, "releaseGlobally")) sw_die(line, "unsupported NSPasteboard method '%s'", field);
    sw_expect_sym(p, ")");
    sw_objc_send(p, "NSPasteboard", field, obj, NULL, 0);
    return sw_void_value();
}

static void sw_emit_view_override(SwiftParser *p, SwClass *cd, int kind) {
    unsigned id = cd->view_overrides[kind];
    SwFunc *method = &cd->methods[sw_class_method_index(cd, sw_view_names[kind])];
    int dimensions = (kind == SW_WINDOW_CONSTRAIN || kind == SW_VIEW_DRAW || kind == SW_VIEW_DRAW_DIVIDER) ? 4 : (kind == SW_VIEW_SIZE || kind == SW_VIEW_RESIZE_SUBVIEWS || kind == SW_VIEW_HIT) ? 2 : 0;
    int event = kind == SW_WINDOW_CONSTRAIN || kind == SW_VIEW_COMMAND || sw_view_sender_method(kind) || kind >= SW_VIEW_KEY_DOWN;
    int unit = kind >= SW_VIEW_BACKING && !sw_view_bool_method(kind) && !sw_view_drag_result(kind);
    IPCore *core = sw_url_entry(p, id, dimensions + event + 2, unit ? TY_VOID : kind == SW_VIEW_THICKNESS ? TY_F64 : TY_I64);
    snprintf(core->name, sizeof(core->name), "__swift_view_%u", id);
    uint16_t args[7] = {sw_view_state(p, cd, sw_read_slot(0))};
    if (dimensions) {
        for (int i = 0; i < dimensions; i++) {
            core->slots[2 + i].is_fp = 1;
            g_cf.param_types[core->param_offset + 2 + i] = (CType){.base = TY_F64};
            uint16_t value = sw_node(OP_FFLOP_RD, FLAG_PURE | FLAG_FLOAT, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, 2 + i);
            args[1 + i] = sw_double_bits(p, value, 0);
        }
    }
    int width = dimensions + event;
    if (kind == SW_WINDOW_CONSTRAIN) {
        args[6] = sw_read_slot(6);
        args[5] = sw_compare(CC_NE, args[6], sw_const(0));
        width = 6;
    } else if (sw_view_sender_method(kind)) {
        uint16_t sender = sw_read_slot(2);
        uint16_t cls = sw_objc_lookup(p, "objc_getClass", "NSMenuItem");
        uint16_t menu = sw_objc_send(p, NULL, "isKindOfClass:", sender, &cls, 1);
        uint16_t tag = sw_node(OP_MUX, FLAG_PURE, 0, sw_const(sw_named_type(p, "NSMenuItem")),
                               sw_const(sw_named_type(p, "NSObjectProtocol")), sw_actor_norm(menu, 1, true), 0);
        SwVal value = {.type = method->ptypes[0], .n = 4,
                       .w = {sw_compare(CC_NE, sender, sw_const(0)), tag, sender, sw_const(0)}};
        width = sw_value_args(p, &value, args + 1, method->body_line);
    } else if (kind == SW_VIEW_FIRST_MOUSE || kind == SW_WINDOW_RESPONDER) {
        args[2] = sw_read_slot(2);
        args[1] = sw_compare(CC_NE, args[2], sw_const(0));
        width = 2;
    } else if (event) args[1] = sw_read_slot(2);
    uint16_t result = sw_call_raw(p, method->core, args, width + 1, method->body_line);
    if (kind == SW_VIEW_HIT) {
        SwVal hit = sw_take_call_result(p, result, method->ret_type, NULL, 0);
        result = sw_node(OP_MUX, FLAG_PURE, 0, hit.w[1], sw_const(0), hit.w[0], 0);
    }
    if (kind == SW_VIEW_LAYER || kind == SW_VIEW_HIT || kind == SW_VIEW_DIVIDER_COLOR)
        result = sw_objc_send(p, NULL, "autorelease", result, NULL, 0);
    if (kind == SW_VIEW_THICKNESS) result = sw_double_bits(p, result, 1);
    sw_node(OP_RET, kind == SW_VIEW_THICKNESS ? FLAG_FLOAT : 0, kind == SW_WINDOW_CONSTRAIN ? ARM64_HFA4D : 0, unit ? WIRE_NONE : result, WIRE_NONE, WIRE_NONE, 0);
    core->end_node = g_cf.node_count;
    sw_batch_boundary();
}

static uint16_t sw_view_parent(SwiftParser *p, SwClass *cd) {
    if (cd->view_parent) {
        SwClass *base = &p->classes[p->types[cd->view_parent].ref];
        return sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), sw_glob_addr(base->objc_class_off), WIRE_NONE, WIRE_NONE, 0);
    }
    if (cd->appkit_controller == SW_NATIVE_WINDOW) return sw_objc_lookup(p, "objc_getClass", "NSWindow");
    if (cd->appkit_controller == SW_VIEW_CONTROLLER) return sw_objc_lookup(p, "objc_getClass", "NSViewController");
    if (cd->appkit_controller) return sw_objc_lookup(p, "objc_getClass", "NSWindowController");
    return sw_objc_lookup(p, "objc_getClass", sw_view_type_name(p->types[cd->view_base].ref));
}

static SwVal sw_view_rect(SwiftParser *p, uint16_t obj, const char *field, int line) {
    /* KVC boxes the four-double return without assuming a scalar
     * objc_msgSend return convention for an arm64 CGRect. */
    uint16_t pool = sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPush", '@', ""), NULL, 0);
    uint16_t key = sw_nsstring_object(p, sw_string_value(p, field, strlen(field), line), line);
    uint16_t rect = sw_objc_send(p, "NSObject", "valueForKey:", obj, &key, 1);
    sw_require_objc(rect, line);
    uint16_t args[] = {sw_stack_buffer(p, 32), sw_const(32)};
    sw_objc_send(p, "NSValue", "getValue:size:", rect, args, 2);
    SwVal value = {.type = sw_named_type(p, "CGRect"), .n = 4};
    for (int i = 0; i < 4; i++)
        value.w[i] = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), args[0], WIRE_NONE, WIRE_NONE, i * 8);
    sw_objc_reference(p, key, 0);
    sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPop", 'v', "@"), &pool, 1);
    return value;
}

static const char *const sw_view_setters[] = {"setEnabled:", "setHidden:", "setFrame:"};

static void sw_emit_view_setter(SwiftParser *p, SwClass *cd, int property) {
    int frame = property == SW_FRAME;
    IPCore *core = sw_url_entry(p, cd->property_imp[property], frame ? 6 : 3, TY_VOID);
    snprintf(core->name, sizeof(core->name), "__swift_view_set_%u", cd->property_imp[property]);
    uint16_t obj = sw_read_slot(0);
    uint16_t args[6] = {sw_stack_buffer(p, 16), sw_read_slot(1)};
    uint16_t observe[5] = {sw_view_state(p, cd, obj)};
    if (frame) {
        SwVal old = sw_view_rect(p, obj, "frame", 1);
        for (int i = 0; i < 4; i++) {
            core->slots[2 + i].is_fp = 1;
            g_cf.param_types[core->param_offset + 2 + i] = (CType){.base = TY_F64};
            args[2 + i] = sw_node(OP_FFLOP_RD, FLAG_PURE | FLAG_FLOAT, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, 2 + i);
            observe[1 + i] = old.w[i];
        }
    } else {
        int hidden = property == SW_HIDDEN;
        uint16_t prior = sw_objc_send(p, hidden ? "NSView" : "NSButton", hidden ? "isHidden" : "isEnabled", obj, NULL, 0);
        observe[1] = sw_actor_norm(prior, 1, true);
        args[2] = sw_actor_norm(sw_read_slot(2), 1, true);
    }
    uint16_t parent = sw_view_parent(p, cd);
    sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), args[0], WIRE_NONE, obj, 0);
    sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), args[0], WIRE_NONE, parent, 8);
    sw_call_import(p, cf_objc_extern("objc_msgSendSuper", 'v', frame ? "*@dddd" : "*@B"), args, frame ? 6 : 3);
    sw_call_raw(p, cd->property_observer[property], observe, frame ? 5 : 2, 1);
    sw_node(OP_RET, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, 0);
    core->end_node = g_cf.node_count;
    sw_batch_boundary();
}

static void sw_emit_view_dealloc(SwiftParser *p, SwClass *cd) {
    IPCore *core = sw_url_entry(p, cd->view_dealloc, 2, TY_VOID);
    snprintf(core->name, sizeof(core->name), "__swift_view_dealloc_%u", cd->view_dealloc);
    uint16_t obj = sw_read_slot(0);
    uint16_t state = sw_view_state(p, cd, obj);
    sw_call_raw(p, cd->deinit.core, &state, 1, cd->init.body_line);
    uint16_t parent = sw_view_parent(p, cd);
    uint16_t super = sw_stack_buffer(p, 16);
    sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), super, WIRE_NONE, obj, 0);
    sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), super, WIRE_NONE, parent, 8);
    uint16_t args[] = {super, sw_read_slot(1)};
    sw_call_import(p, cf_objc_extern("objc_msgSendSuper", 'v', "*@"), args, 2);
    sw_node(OP_RET, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, 0);
    core->end_node = g_cf.node_count;
    sw_batch_boundary();
}

void sw_emit_url_callbacks(SwiftParser *p) {
    IPCore *saved = p->core;
    if (p->redirect_completion) sw_emit_redirect(p, NULL);
    for (int i = 0; i < p->class_count; i++) {
        SwClass *cd = &p->classes[i];
        sw_emit_actions(p, cd);
        for (int property = 0; property < SW_VIEW_PROPERTY_COUNT; property++)
            if (cd->property_imp[property]) sw_emit_view_setter(p, cd, property);
        if (cd->view_dealloc) sw_emit_view_dealloc(p, cd);
        for (int j = 0; j < SW_VIEW_OVERRIDE_COUNT; j++)
            if (cd->view_overrides[j]) sw_emit_view_override(p, cd, j);
        if (cd->redirect_core) sw_emit_redirect(p, cd);
        if (!cd->url_callbacks) continue;
        for (int j = 0; j < 5; j++) sw_url_callback(p, cd, j);
    }
    p->core = saved;
}

void sw_session_config_set(SwiftParser *p, SwVal config, const char *field, int line) {
    const char *selector = NULL;
    uint16_t arg;
    if (!strcmp(field, "protocolClasses")) {
        selector = "setProtocolClasses:";
        SwVal list = sw_expr(p, 1);
        if (list.type == SW_TYPE_NIL) arg = sw_const(0);
        else {
            int type = sw_array_type(p, sw_type_intern(p, SW_T_URL_PROTOCOL_CLASS, 0, 0), line);
            list = sw_convert(p, list, type, line);
            uint16_t cls = sw_objc_lookup(p, "objc_getClass", "NSArray");
            arg = sw_objc_send(p, "NSArray", "arrayWithObjects:count:", cls, list.w, 2);
        }
    } else if (!strcmp(field, "timeoutIntervalForRequest") || !strcmp(field, "timeoutIntervalForResource")) {
        selector = !strcmp(field, "timeoutIntervalForRequest") ? "setTimeoutIntervalForRequest:" : "setTimeoutIntervalForResource:";
        SwVal value = sw_convert(p, sw_expr(p, 1), SW_TYPE_DOUBLE, line);
        arg = sw_double_bits(p, value.w[0], 1);
    } else if (!strcmp(field, "httpShouldSetCookies")) {
        selector = "setHTTPShouldSetCookies:";
        arg = sw_bool_wire(p, sw_expr(p, 1), field, line);
    } else if (!strcmp(field, "requestCachePolicy")) {
        selector = "setRequestCachePolicy:";
        sw_expect_sym(p, ".");
        sw_expect_word(p, "reloadIgnoringLocalCacheData");
        arg = sw_const(1);
    } else if (!strcmp(field, "connectionProxyDictionary")) {
        selector = "setConnectionProxyDictionary:";
        SwVal dict = sw_expr(p, 1);
        if (dict.type == SW_TYPE_NIL) arg = sw_const(0);
        else {
            if (dict.type < 0 || p->types[dict.type].kind != SW_T_DICT || p->types[dict.type].ref != SW_TYPE_STRING)
                sw_die(line, "expected a String-keyed configuration dictionary");
            int elem = p->types[dict.type].inner;
            if (elem != SW_TYPE_INT && elem != SW_TYPE_BOOL && elem != SW_TYPE_STRING && elem != SW_TYPE_DOUBLE)
                sw_die(line, "unsupported configuration dictionary element");
            arg = sw_property_dictionary(p, dict, line);
        }
    } else {
        if (!strcmp(field, "urlCredentialStorage")) selector = "setURLCredentialStorage:";
        else if (!strcmp(field, "urlCache")) selector = "setURLCache:";
        else if (!strcmp(field, "httpCookieStorage")) selector = "setHTTPCookieStorage:";
        else sw_die(line, "unsupported URLSessionConfiguration property '%s'", field);
        sw_expect_word(p, "nil");
        arg = sw_const(0);
    }
    sw_objc_send(p, NULL, selector, config.w[0], &arg, 1);
}

static SwVal sw_session_init(SwiftParser *p, int line) {
    sw_foundation_label(p, "configuration");
    SwVal config = sw_expr(p, 1);
    if (config.type < 0 || p->types[config.type].kind != SW_T_SESSION_CONFIGURATION)
        sw_die(line, "expected URLSessionConfiguration");
    uint16_t args[] = {config.w[0], sw_const(0), sw_const(0)};
    if (sw_accept_sym(p, ",")) {
        sw_foundation_label(p, "delegate");
        int proto = sw_protocol_requirement(p, "URLSessionDelegate", line)->type_id;
        SwVal delegate = sw_convert(p, sw_expr(p, 1), sw_type_intern(p, SW_T_OPTIONAL, 0, proto), line);
        args[1] = delegate.w[2];
        sw_expect_sym(p, ",");
        sw_foundation_label(p, "delegateQueue");
        sw_expect_word(p, "nil");
    }
    sw_expect_sym(p, ")");
    uint16_t cls = sw_objc_lookup(p, "objc_getClass", "NSURLSession");
    uint16_t obj = sw_objc_send(p, "NSURLSession", "sessionWithConfiguration:delegate:delegateQueue:", cls, args, 3);
    return (SwVal){.type = sw_type_intern(p, SW_T_URL_SESSION, 0, 0), .n = 1, .w = {obj}};
}

static SwVal sw_request_init(SwiftParser *p, SwVal input, int line) {
    if (input.type < 0 || p->types[input.type].kind != SW_T_URL) sw_die(line, "URLRequest requires a URL");
    uint16_t timeout = WIRE_NONE;
    if (sw_accept_sym(p, ",")) {
        sw_foundation_label(p, "timeoutInterval");
        SwVal value = sw_convert(p, sw_expr(p, 1), SW_TYPE_DOUBLE, line);
        timeout = sw_double_bits(p, value.w[0], 1);
    }
    sw_expect_sym(p, ")");
    uint16_t pool = sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPush", '@', ""), NULL, 0);
    uint16_t url = sw_foundation_url(p, input, line);
    uint16_t cls = sw_objc_lookup(p, "objc_getClass", "NSMutableURLRequest");
    uint16_t obj = sw_objc_send(p, "NSObject", "alloc", cls, NULL, 0);
    obj = sw_objc_send(p, NULL, "initWithURL:", obj, &url, 1);
    if (timeout != WIRE_NONE) sw_objc_send(p, NULL, "setTimeoutInterval:", obj, &timeout, 1);
    sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPop", 'v', "@"), &pool, 1);
    SwVal result = {.type = sw_type_intern(p, SW_T_URL_REQUEST, 0, 0), .n = 1, .w = {obj}};
    sw_owned_result(p, result, line);
    return result;
}

void sw_request_set(SwiftParser *p, SwVal request, const char *field, int line) {
    int body = !strcmp(field, "httpBody"), timeout = !strcmp(field, "timeoutInterval");
    int stream = !strcmp(field, "httpBodyStream");
    int url = !strcmp(field, "url");
    if (!body && !timeout && !stream && !url && strcmp(field, "httpMethod"))
        sw_die(line, "unsupported URLRequest property '%s'", field);
    int payload = body ? sw_type_intern(p, SW_T_DATA, 0, 0) : SW_TYPE_STRING;
    if (url) payload = sw_type_intern(p, SW_T_URL, 0, 0);
    if (stream) payload = sw_type_intern(p, SW_T_INPUT_STREAM, 0, 0);
    int type = timeout ? SW_TYPE_DOUBLE : sw_type_intern(p, SW_T_OPTIONAL, 0, payload);
    SwVal value = sw_convert(p, sw_expr(p, 1), type, line);
    uint16_t pool = sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPush", '@', ""), NULL, 0);
    uint16_t obj = sw_objc_send(p, NULL, "mutableCopy", request.w[0], NULL, 0);
    if (timeout) {
        uint16_t arg = sw_double_bits(p, value.w[0], 1);
        sw_objc_send(p, NULL, "setTimeoutInterval:", obj, &arg, 1);
    } else if (url) {
        uint16_t arg = sw_nullable_url(p, value, line);
        sw_objc_send(p, NULL, "setURL:", obj, &arg, 1);
    } else if (stream) {
        uint16_t arg = sw_node(OP_MUX, FLAG_PURE, 0, value.w[1], sw_const(0), value.w[0], 0);
        sw_objc_send(p, NULL, "setHTTPBodyStream:", obj, &arg, 1);
    } else {
        SwVal data = sw_optional_payload(p, value, line);
        uint16_t raw;
        if (body) {
            raw = sw_nsdata_object(p, data, line);
        } else raw = sw_nsstring_object(p, data, line);
        uint16_t arg = sw_node(OP_MUX, FLAG_PURE, 0, raw, sw_const(0), value.w[0], 0);
        sw_objc_send(p, NULL, body ? "setHTTPBody:" : "setHTTPMethod:", obj, &arg, 1);
        if (!body) sw_objc_reference(p, raw, 0);
    }
    SwVal copy = {.type = request.type, .n = 1, .w = {obj}};
    sw_owned_result(p, copy, line);
    sw_store_binding(p, request, copy, line);
    sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPop", 'v', "@"), &pool, 1);
}

static SwVal sw_request_member(SwiftParser *p, SwVal request, const char *name, int line) {
    if (!strcmp(name, "httpBodyStream")) {
        int type = sw_type_intern(p, SW_T_INPUT_STREAM, 0, 0);
        uint16_t obj = sw_objc_send(p, NULL, "HTTPBodyStream", request.w[0], NULL, 0);
        uint16_t present = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE, obj, sw_const(0), WIRE_NONE, 0);
        return (SwVal){.type = sw_type_intern(p, SW_T_OPTIONAL, 0, type), .n = 2, .w = {present, obj}};
    }
    if (!strcmp(name, "allHTTPHeaderFields")) {
        uint16_t pool = sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPush", '@', ""), NULL, 0);
        uint16_t fields = sw_objc_send(p, NULL, name, request.w[0], NULL, 0);
        uint16_t keys = sw_objc_send(p, NULL, "allKeys", fields, NULL, 0);
        SwVal dict = sw_copy_foundation_entries(p, keys, fields, 0, line);
        uint16_t present = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE, fields, sw_const(0), WIRE_NONE, 0);
        sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPop", 'v', "@"), &pool, 1);
        return (SwVal){.type = sw_type_intern(p, SW_T_OPTIONAL, 0, dict.type), .n = 3,
                       .w = {present, dict.w[0], dict.w[1]}};
    }
    if (!strcmp(name, "httpMethod") || !strcmp(name, "httpBody")) {
        int text = !strcmp(name, "httpMethod");
        uint16_t raw = sw_objc_send(p, NULL, text ? "HTTPMethod" : "HTTPBody", request.w[0], NULL, 0);
        return sw_native_bytes_optional(p, raw, text, line);
    }
    if (!strcmp(name, "url")) return sw_components_get(p, request, name, line);
    if (!strcmp(name, "timeoutInterval")) {
        uint16_t raw = sw_objc_send(p, NULL, name, request.w[0], NULL, 0);
        return (SwVal){.type = SW_TYPE_DOUBLE, .n = 1, .w = {sw_double_bits(p, raw, 0)}};
    }
    int get = !strcmp(name, "value"), add = !strcmp(name, "addValue");
    if (!get && !add && strcmp(name, "setValue")) sw_die(line, "unsupported URLRequest member '%s'", name);
    sw_expect_sym(p, "(");
    SwVal value = {0};
    if (!get) {
        if (!request.lv_mem && (!request.lv_var || !request.lv_var->is_var))
            sw_die(line, "URLRequest header mutation requires a variable");
        int type = add ? SW_TYPE_STRING : sw_type_intern(p, SW_T_OPTIONAL, 0, SW_TYPE_STRING);
        value = sw_convert(p, sw_expr(p, 1), type, line);
        sw_expect_sym(p, ",");
    }
    sw_foundation_label(p, "forHTTPHeaderField");
    SwVal key = sw_convert(p, sw_expr(p, 1), SW_TYPE_STRING, line);
    sw_expect_sym(p, ")");
    uint16_t pool = sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPush", '@', ""), NULL, 0);
    uint16_t header = sw_nsstring_object(p, key, line);
    SwVal result = sw_void_value();
    if (get) {
        uint16_t obj = sw_objc_send(p, NULL, "valueForHTTPHeaderField:", request.w[0], &header, 1);
        SwVal text = sw_foundation_text(p, obj, line);
        result = (SwVal){.type = sw_type_intern(p, SW_T_OPTIONAL, 0, SW_TYPE_STRING), .n = 3,
                         .w = {sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE, obj, sw_const(0), WIRE_NONE, 0), text.w[0], text.w[1]}};
    } else {
        /* Swift requests have value semantics, even when backed by Foundation. */
        uint16_t obj = sw_objc_send(p, NULL, "mutableCopy", request.w[0], NULL, 0);
        uint16_t text = sw_nsstring_object(p, add ? value : sw_optional_payload(p, value, line), line);
        uint16_t args[] = {add ? text : sw_node(OP_MUX, FLAG_PURE, 0, text, sw_const(0), value.w[0], 0), header};
        sw_objc_send(p, NULL, add ? "addValue:forHTTPHeaderField:" : "setValue:forHTTPHeaderField:", obj, args, 2);
        sw_objc_reference(p, text, 0);
        SwVal copy = {.type = request.type, .n = 1, .w = {obj}};
        sw_owned_result(p, copy, line);
        sw_store_binding(p, request, copy, line);
    }
    sw_objc_reference(p, header, 0);
    sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPop", 'v', "@"), &pool, 1);
    return result;
}

/* Foundation owns the transfer. Its completion block hands retained
 * data, response and error objects to the waiting caller. Byte sequences
 * borrow the packed NSData buffer instead of expanding it into words. */
static SwVal sw_session_load(SwiftParser *p, SwVal session, int bytes, int line) {
    sw_expect_sym(p, "(");
    sw_foundation_label(p, "for");
    SwVal input = sw_convert(p, sw_expr(p, 1), sw_type_intern(p, SW_T_URL_REQUEST, 0, 0), line);
    int has_delegate = sw_accept_sym(p, ",");
    SwVal delegate = {0};
    if (has_delegate) {
        sw_foundation_label(p, "delegate");
        delegate = sw_expr(p, 1);
    }
    sw_expect_sym(p, ")");
    uint16_t pool = sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPush", '@', ""), NULL, 0);
    uint16_t context;
    uint16_t block = sw_completion_block(p, &p->data_completion_core, &context, line);
    uint16_t args[] = {input.w[0], block};
    uint16_t task = sw_objc_send(p, NULL, "dataTaskWithRequest:completionHandler:", session.w[0], args, 2);
    sw_require_objc(task, line);
    if (has_delegate) sw_task_delegate_set(p, (SwVal){.n = 1, .w = {task}}, delegate, line);
    sw_objc_send(p, NULL, "resume", task, NULL, 0);
    uint16_t timeout = sw_wait_data_task(p, context, task, line);
    uint16_t objects[3];
    for (int i = 0; i < 3; i++)
        objects[i] = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64() | MEM_AUX_VOLATILE, context, WIRE_NONE, WIRE_NONE, 8 * (i+1));
    uint16_t data = objects[0], response = objects[1], error = objects[2];
    int types[] = {sw_type_intern(p, bytes ? SW_T_SESSION_BYTES : SW_T_DATA, 0, 0),
                   sw_type_intern(p, SW_T_URL_RESPONSE, 0, 0)};
    char labels[][48] = {"0", "1"};
    int tuple = sw_tuple_type(p, types, labels, 2, line);
    SwVal out = {.type = sw_type_intern(p, SW_T_EFFECT_RESULT, SW_THROWS | SW_ASYNC, tuple), .n = 4};
    unsigned status = sw_new_slot(p->core);
    sw_write_slot(status, sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE, response, sw_const(0), WIRE_NONE, 0));
    uint32_t ok = cf_new_label(line);
    sw_node(OP_BRZ, 0, 0, error, WIRE_NONE, WIRE_NONE, ok);
    SwVal message = sw_foundation_text(p, sw_objc_send(p, NULL, "localizedDescription", error, NULL, 0), line);
    SwVal failure = {.type = sw_type_intern(p, SW_T_URL_ERROR, 0, 0), .n = 3,
                     .w = {sw_objc_send(p, NULL, "code", error, NULL, 0), message.w[0], message.w[1]}};
    sw_write_slot(status, sw_error_status(p, failure, line));
    sw_objc_reference(p, error, 0);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, ok);
    out.w[0] = sw_node(OP_MUX, FLAG_PURE, 0, sw_const(SW_CANCELLED), sw_read_slot(status), timeout, 0);
    if (bytes) {
        sw_objc_reference(p, task, 1);
        out.w[1] = task;
        out.w[2] = data;
    } else {
        uint16_t len = sw_objc_send(p, NULL, "length", data, NULL, 0);
        uint16_t ptr = sw_objc_send(p, NULL, "bytes", data, NULL, 0);
        out.w[1] = sw_field_arena_alloc_words(p, sw_node(OP_MUX, FLAG_PURE, 0, len, sw_const(1), len, 0), line);
        out.w[2] = len;
        sw_unpack_bytes(p, out.w[1], ptr, len, line);
        sw_objc_reference(p, data, 0);
    }
    out.w[3] = response;
    sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPop", 'v', "@"), &pool, 1);
    sw_owned_result(p, out, line);
    return sw_effect_result(p, out, p->try_mode, line);
}

SwVal sw_session_byte_buffer(SwiftParser *p, SwVal bytes) {
    uint16_t data = bytes.w[1];
    return (SwVal){.type = bytes.type, .n = 2,
                   .w = {sw_objc_send(p, NULL, "bytes", data, NULL, 0),
                         sw_objc_send(p, NULL, "length", data, NULL, 0)}};
}

static SwVal sw_session_task(SwiftParser *p, SwVal session, int line) {
    sw_expect_sym(p, "(");
    if (p->lex.t.kind != SW_ID || strcmp(p->lex.t.text, "with"))
        sw_die(line, "dataTask requires with:");
    sw_next(&p->lex);
    sw_expect_sym(p, ":");
    SwVal input = sw_expr(p, 1);
    sw_expect_sym(p, ")");
    if (input.type < 0 || (p->types[input.type].kind != SW_T_URL &&
                           p->types[input.type].kind != SW_T_URL_REQUEST))
        sw_die(line, "dataTask requires URL or URLRequest");
    /* The task starts suspended. */
    uint16_t pool = sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPush", '@', ""), NULL, 0);
    int request = p->types[input.type].kind == SW_T_URL_REQUEST;
    uint16_t arg = request ? input.w[0] : sw_foundation_url(p, input, line);
    uint16_t task = sw_objc_send(p, NULL, request ? "dataTaskWithRequest:" : "dataTaskWithURL:", session.w[0], &arg, 1);
    sw_objc_reference(p, task, 1);
    sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPop", 'v', "@"), &pool, 1);
    SwVal result = {.type = sw_type_intern(p, SW_T_URL_DATA_TASK, 0, 0), .n = 1, .w = {task}};
    sw_owned_result(p, result, line);
    return result;
}

void sw_cancel_url_task(SwiftParser *p, uint16_t task) {
    sw_objc_send(p, NULL, "cancel", task, NULL, 0);
}

void sw_task_delegate_set(SwiftParser *p, SwVal task, SwVal value, int line) {
    int proto = sw_protocol_requirement(p, "URLSessionTaskDelegate", line)->type_id;
    SwVal box = sw_convert(p, value, sw_type_intern(p, SW_T_OPTIONAL, 0, proto), line);
    sw_objc_send(p, NULL, "setDelegate:", task.w[0], &box.w[2], 1);
}

static SwVal sw_session_task_member(SwiftParser *p, SwVal task, const char *field, int line) {
    if (!strcmp(field, "state")) {
        sw_expect_sym(p, ".");
        sw_expect_word(p, "rawValue");
        return (SwVal){.type = SW_TYPE_INT, .n = 1, .w = {sw_objc_send(p, NULL, field, task.w[0], NULL, 0)}};
    }
    if (!strcmp(field, "taskIdentifier"))
        return (SwVal){.type = SW_TYPE_INT, .n = 1,
                       .w = {sw_objc_send(p, NULL, field, task.w[0], NULL, 0)}};
    if (strcmp(field, "cancel") && strcmp(field, "resume") && strcmp(field, "suspend"))
        sw_die(line, "unsupported URLSessionTask member '%s'", field);
    sw_expect_sym(p, "(");
    sw_expect_sym(p, ")");
    sw_objc_send(p, NULL, field, task.w[0], NULL, 0);
    return sw_void_value();
}

void sw_process_set(SwiftParser *p, SwVal process, const char *name, SwVal value, int line) {
    uint16_t pool = sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPush", '@', ""), NULL, 0);
    if (!strcmp(name, "executableURL") || !strcmp(name, "currentDirectoryURL") || !strcmp(name, "environment")) {
        int env = !strcmp(name, "environment");
        const char *setter = env ? "setEnvironment:" :
            !strcmp(name, "executableURL") ? "setExecutableURL:" : "setCurrentDirectoryURL:";
        int type = env ? sw_dict_type(p, SW_TYPE_STRING, SW_TYPE_STRING, line) : sw_type_intern(p, SW_T_URL, 0, 0);
        SwVal optional = sw_convert(p, value, sw_type_intern(p, SW_T_OPTIONAL, 0, type), line);
        unsigned slot = sw_new_slot(p->core);
        sw_write_slot(slot, sw_const(0));
        uint32_t done = cf_new_label(line);
        sw_node(OP_BRZ, 0, 0, optional.w[0], WIRE_NONE, WIRE_NONE, done);
        SwVal payload = sw_optional_payload(p, optional, line);
        sw_write_slot(slot, env ? sw_string_dictionary_object(p, payload, line) : sw_foundation_url(p, payload, line));
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
        uint16_t object = sw_read_slot(slot);
        sw_objc_send(p, NULL, setter, process.w[0], &object, 1);
        if (env) sw_objc_reference(p, object, 0);
    } else if (!strcmp(name, "arguments")) {
        uint16_t array = sw_string_array_object(p, value, line);
        sw_objc_send(p, NULL, "setArguments:", process.w[0], &array, 1);
        sw_objc_reference(p, array, 0);
    } else if (!strcmp(name, "standardInput") || !strcmp(name, "standardOutput") || !strcmp(name, "standardError")) {
        const char *setter = !strcmp(name, "standardInput") ? "setStandardInput:" :
                             !strcmp(name, "standardOutput") ? "setStandardOutput:" : "setStandardError:";
        if (value.type < 0) sw_die(line, "expected Pipe or FileHandle");
        SwTKind kind = p->types[value.type].kind;
        uint16_t object = value.w[0];
        if (kind != SW_T_PIPE && kind != SW_T_FILE_HANDLE) sw_die(line, "expected Pipe or FileHandle");
        sw_objc_send(p, NULL, setter, process.w[0], &object, 1);
    } else sw_die(line, "unsupported Process setter '%s'", name);
    sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPop", 'v', "@"), &pool, 1);
}

static SwVal sw_objc_throwing_unit(SwiftParser *p, uint16_t raw, int line) {
    int unit = sw_type_intern(p, SW_T_UNIT, 0, 0);
    int result = sw_type_intern(p, SW_T_EFFECT_RESULT, SW_THROWS, unit);
    SwVal out = {.type = result, .n = 2, .w = {sw_actor_norm(raw, 1, true), sw_const(0)}};
    return sw_effect_result(p, out, p->try_mode, line);
}

/* Keep one retained NSFileHandle across aliases, pipe endpoints, and Process. */
static SwVal sw_file_handle(SwiftParser *p, int line) {
    if (!cf_target_darwin() || (g_cf.cli_flags & CLI_VERILOG)) sw_die(line, "FileHandle requires native macOS");
    int type = sw_type_intern(p, SW_T_FILE_HANDLE, 0, 0);
    uint16_t cls = sw_objc_lookup(p, "objc_getClass", "NSFileHandle");
    if (sw_accept_sym(p, ".")) {
        static const char *names[] = {"standardInput", "standardOutput", "standardError", "nullDevice"};
        static const char *selectors[] = {"fileHandleWithStandardInput", "fileHandleWithStandardOutput",
                                          "fileHandleWithStandardError", "fileHandleWithNullDevice"};
        int i = 0;
        while (i < 4 && strcmp(p->lex.t.text, names[i])) i++;
        if (i == 4) sw_die(line, "expected a standard file handle");
        sw_next(&p->lex);
        uint16_t obj = sw_objc_send(p, "NSFileHandle", selectors[i], cls, NULL, 0);
        sw_objc_reference(p, obj, 1);
        SwVal value = {.type = type, .n = 1, .w = {obj}};
        sw_owned_result(p, value, line);
        return value;
    }
    sw_expect_sym(p, "(");
    int read = !strcmp(p->lex.t.text, "forReadingFrom");
    SwVal url = sw_file_argument(p, read ? "forReadingFrom" : "forWritingTo", line);
    sw_expect_sym(p, ")");
    uint16_t pool = sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPush", '@', ""), NULL, 0);
    uint16_t args[] = {sw_foundation_url(p, url, line), sw_file_error_out(p)};
    const char *selector = read ? "fileHandleForReadingFromURL:error:" : "fileHandleForWritingToURL:error:";
    uint16_t obj = sw_objc_send(p, "NSFileHandle", selector, cls, args, 2);
    sw_objc_reference(p, obj, 1);
    uint16_t ok = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE, obj, sw_const(0), WIRE_NONE, 0);
    uint16_t status = sw_file_status(p, ok, args[1], line);
    sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPop", 'v', "@"), &pool, 1);
    SwVal result = {.type = sw_type_intern(p, SW_T_EFFECT_RESULT, SW_THROWS, type), .n = 2, .w = {status, obj}};
    sw_owned_result(p, result, line);
    return sw_effect_result(p, result, p->try_mode, line);
}

void sw_readability_set(SwiftParser *p, SwVal handle, int line) {
    uint16_t block = sw_const(0);
    if (!strcmp(p->lex.t.text, "nil")) sw_next(&p->lex);
    else {
        int unit = sw_type_intern(p, SW_T_UNIT, 0, 0);
        int type = sw_type_intern(p, SW_T_CALLBACK, handle.type + 1, unit);
        SwVal callback = sw_closure_value(p, type, line);
        block = sw_native_block(p, &p->readability_core, callback.w[0], line);
    }
    sw_objc_send(p, NULL, "setReadabilityHandler:", handle.w[0], &block, 1);
}

static SwVal sw_pipe_member(SwiftParser *p, SwVal v, const char *field, int line) {
    if (p->types[v.type].kind == SW_T_PIPE) {
        if (strcmp(field, "fileHandleForReading") && strcmp(field, "fileHandleForWriting"))
            sw_die(line, "unsupported Pipe member '%s'", field);
        uint16_t handle = sw_objc_send(p, NULL, field, v.w[0], NULL, 0);
        sw_objc_reference(p, handle, 1);
        SwVal result = {.type = sw_type_intern(p, SW_T_FILE_HANDLE, 0, 0), .n = 1, .w = {handle}};
        sw_owned_result(p, result, line);
        return result;
    }
    int available = !strcmp(field, "availableData"), write = !strcmp(field, "write");
    int read = !strcmp(field, "read"), seek = !strcmp(field, "seekToEnd"), throwing = 1;
    SwVal data = {0};
    uint16_t limit = WIRE_NONE;
    if (!available) {
        if (!read && !seek && !write && strcmp(field, "close")) sw_die(line, "unsupported FileHandle member '%s'", field);
        sw_expect_sym(p, "(");
        if (write) {
            throwing = !strcmp(p->lex.t.text, "contentsOf");
            if (throwing) sw_foundation_label(p, "contentsOf");
            data = sw_expr(p, 1);
            if (data.type < 0 || p->types[data.type].kind != SW_T_DATA) sw_die(line, "write requires Data");
        } else if (read) {
            sw_foundation_label(p, "upToCount");
            limit = sw_int_wire(p, sw_expr(p, 1), "read size", line);
            sw_index_check(sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_GE, limit, sw_const(0), WIRE_NONE, 0), line);
        }
        sw_expect_sym(p, ")");
    }
    uint16_t pool = sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPush", '@', ""), NULL, 0);
    if (available) {
        uint16_t block = sw_objc_send(p, NULL, "availableData", v.w[0], NULL, 0);
        SwVal bytes = sw_native_bytes_optional(p, block, 0, line);
        sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPop", 'v', "@"), &pool, 1);
        return sw_optional_payload(p, bytes, line);
    }
    uint16_t error = sw_file_error_out(p);
    if (read || seek) {
        uint16_t position = seek ? sw_stack_buffer(p, 8) : limit;
        if (seek) sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), position, WIRE_NONE, sw_const(0), 0);
        uint16_t args[] = {position, error};
        uint16_t raw = sw_objc_send(p, NULL, seek ? "seekToEndReturningOffset:error:" : "readDataUpToLength:error:", v.w[0], args, 2);
        uint16_t ok = seek ? sw_actor_norm(raw, 1, true) :
            sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE, raw, sw_const(0), WIRE_NONE, 0);
        uint16_t status = sw_file_status(p, ok, error, line);
        SwVal result;
        if (seek) {
            int type = sw_type_intern(p, SW_T_UINT64, 0, 0);
            uint16_t offset = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), position, WIRE_NONE, WIRE_NONE, 0);
            result = (SwVal){.type = sw_type_intern(p, SW_T_EFFECT_RESULT, SW_THROWS, type), .n = 2, .w = {status, offset}};
        } else {
            SwVal bytes = sw_native_bytes_optional(p, raw, 0, line);
            uint16_t present = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE, bytes.w[2], sw_const(0), WIRE_NONE, 0);
            result = (SwVal){.type = sw_type_intern(p, SW_T_EFFECT_RESULT, SW_THROWS, bytes.type),
                             .n = 4, .w = {status, present, bytes.w[1], bytes.w[2]}};
        }
        sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPop", 'v', "@"), &pool, 1);
        return sw_effect_result(p, result, p->try_mode, line);
    }
    uint16_t args[] = {error, error};
    if (write) {
        uint16_t cls = sw_objc_lookup(p, "objc_getClass", "NSData");
        uint16_t buffer[] = {sw_packed_bytes(p, data, 0, line), data.w[1]};
        args[0] = sw_objc_send(p, "NSData", "dataWithBytes:length:", cls, buffer, 2);
        if (!throwing) {
            sw_objc_send(p, NULL, "writeData:", v.w[0], args, 1);
            sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPop", 'v', "@"), &pool, 1);
            return sw_void_value();
        }
    }
    uint16_t raw = sw_objc_send(p, NULL, write ? "writeData:error:" : "closeAndReturnError:", v.w[0], args, write ? 2 : 1);
    return sw_file_unit(p, raw, error, pool, line);
}

static SwVal sw_process_member(SwiftParser *p, SwVal task, const char *field, int line) {
    if (!strcmp(field, "currentDirectoryURL") || !strcmp(field, "executableURL")) {
        uint16_t pool = sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPush", '@', ""), NULL, 0);
        uint16_t obj = sw_objc_send(p, NULL, field, task.w[0], NULL, 0);
        SwVal value = sw_optional_url_snapshot(p, obj, line);
        sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPop", 'v', "@"), &pool, 1);
        return value;
    }
    int run = !strcmp(field, "run");
    int method = run || !strcmp(field, "waitUntilExit") || !strcmp(field, "terminate");
    int running = !strcmp(field, "isRunning");
    if (method) {
        sw_expect_sym(p, "(");
        sw_expect_sym(p, ")");
    } else if (!running && strcmp(field, "terminationStatus") && strcmp(field, "processIdentifier"))
        sw_die(line, "unsupported Process member '%s'", field);
    uint16_t pool = sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPush", '@', ""), NULL, 0);
    uint16_t nil = sw_const(0);
    uint16_t raw = sw_objc_send(p, NULL, run ? "launchAndReturnError:" : field, task.w[0], &nil, run);
    sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPop", 'v', "@"), &pool, 1);
    if (run) return sw_objc_throwing_unit(p, raw, line);
    if (method) return sw_void_value();
    return (SwVal){.type = running ? SW_TYPE_BOOL : SW_TYPE_INT, .n = 1,
                   .w = {sw_actor_norm(raw, running ? 1 : 32, running)}};
}


/* Only for framework functions using integer and pointer registers. */
static SwVal sw_framework_call(SwiftParser *p, const char *path, const char *name,
                               uint16_t *args, int count, int line) {
    uint16_t open[] = {sw_url_cstring(path), sw_const(1)};
    uint16_t lib = sw_call_import(p, cf_objc_extern("dlopen", '@', "*i"), open, 2);
    sw_require_objc(lib, line);
    uint16_t lookup[] = {lib, sw_url_cstring(name)};
    uint16_t fn = sw_call_import(p, cf_objc_extern("dlsym", '@', "@*"), lookup, 2);
    sw_require_objc(fn, line);
    SwVal result = sw_call_target(p, 0, fn, args, count, SW_TYPE_INT, NULL, 0, line);
    sw_call_import(p, cf_objc_extern("dlclose", 'i', "@"), &lib, 1);
    return result;
}

static SwVal sw_register_fonts(SwiftParser *p, int line) {
    sw_next(&p->lex);
    sw_expect_sym(p, "(");
    SwVal url = sw_convert(p, sw_expr(p, 1), sw_named_type(p, "URL"), line);
    sw_expect_sym(p, ",");
    sw_expect_sym(p, ".");
    sw_expect_word(p, "process");
    sw_expect_sym(p, ",");
    sw_expect_word(p, "nil");
    sw_expect_sym(p, ")");
    uint16_t pool = sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPush", '@', ""), NULL, 0);
    uint16_t args[] = {sw_foundation_url(p, url, line), sw_const(1), sw_const(0)};
    SwVal result = sw_framework_call(p, "/System/Library/Frameworks/CoreText.framework/CoreText",
                                     "CTFontManagerRegisterFontsForURL", args, 3, line);
    sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPop", 'v', "@"), &pool, 1);
    return (SwVal){.type = SW_TYPE_BOOL, .n = 1, .w = {sw_actor_norm(result.w[0], 1, true)}};
}

static SwVal sw_main_bundle(SwiftParser *p, int line) {
    sw_next(&p->lex);
    sw_expect_sym(p, ".");
    sw_expect_word(p, "main");
    sw_expect_sym(p, ".");
    uint16_t pool = sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPush", '@', ""), NULL, 0);
    uint16_t cls = sw_objc_lookup(p, "objc_getClass", "NSBundle");
    uint16_t bundle = sw_objc_send(p, "NSBundle", "mainBundle", cls, NULL, 0);
    SwVal result;
    if (!strcmp(p->lex.t.text, "resourceURL")) {
        sw_next(&p->lex);
        result = sw_optional_url_snapshot(p, sw_objc_send(p, NULL, "resourceURL", bundle, NULL, 0), line);
    } else {
        sw_expect_word(p, "object");
        sw_expect_sym(p, "(");
        sw_foundation_label(p, "forInfoDictionaryKey");
        SwVal key = sw_convert(p, sw_expr(p, 1), SW_TYPE_STRING, line);
        sw_expect_sym(p, ")");
        sw_expect_word(p, "as");
        sw_expect_sym(p, "?");
        sw_expect_word(p, "String");
        uint16_t str = sw_nsstring_object(p, key, line);
        uint16_t obj = sw_objc_send(p, NULL, "objectForInfoDictionaryKey:", bundle, &str, 1);
        sw_objc_reference(p, str, 0);
        uint16_t string_class = sw_objc_lookup(p, "objc_getClass", "NSString");
        uint16_t ok = sw_objc_send(p, NULL, "isKindOfClass:", obj, &string_class, 1);
        result = sw_native_bytes_optional(p, sw_node(OP_MUX, FLAG_PURE, 0, obj, sw_const(0),
                                          sw_actor_norm(ok, 1, true), 0), 1, line);
    }
    sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPop", 'v', "@"), &pool, 1);
    return result;
}

static SwVal sw_font_table_query(SwiftParser *p, const char *name, int line) {
    int traits = !strcmp(name, "CTFontGetSymbolicTraits");
    int has = !strcmp(name, "CTFontHasTable");
    sw_next(&p->lex);
    sw_expect_sym(p, "(");
    uint16_t args[2] = {sw_convert(p, sw_expr(p, 1), sw_named_type(p, "CTFont"), line).w[0]};
    if (!traits) {
        sw_expect_sym(p, ",");
        if (has) args[1] = sw_convert(p, sw_expr(p, 1), sw_named_type(p, "CTFontTableTag"), line).w[0];
        else {
            sw_expect_sym(p, "[");
            sw_expect_sym(p, "]");
            args[1] = sw_const(0);
        }
    }
    sw_expect_sym(p, ")");
    uint16_t raw = sw_framework_call(p, "/System/Library/Frameworks/CoreText.framework/CoreText",
                                     name, args, traits ? 1 : 2, line).w[0];
    if (traits) {
        sw_expect_sym(p, ".");
        sw_expect_word(p, "contains");
        sw_expect_sym(p, "(");
        sw_expect_sym(p, ".");
        sw_expect_word(p, "traitColorGlyphs");
        sw_expect_sym(p, ")");
        raw = sw_node(OP_AND, FLAG_PURE, 0, raw, sw_const(1 << 13), WIRE_NONE, 0);
    }
    if (has) raw = sw_actor_norm(raw, 8, true);
    uint16_t valid = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE, raw, sw_const(0), WIRE_NONE, 0);
    if (traits || has) return (SwVal){.type = SW_TYPE_BOOL, .n = 1, .w = {valid}};
    int array = sw_named_type(p, "CFArray");
    SwVal result = {.type = sw_type_intern(p, SW_T_OPTIONAL, 0, array), .n = 2, .w = {valid, raw}};
    sw_owned_result(p, result, line);
    return result;
}

static SwVal sw_cf_array_query(SwiftParser *p, int index, int line) {
    sw_next(&p->lex);
    sw_expect_sym(p, "(");
    SwVal array = sw_convert(p, sw_expr(p, 1), sw_named_type(p, "CFArray"), line);
    uint16_t count = sw_call_import(p, cf_objc_extern("CFArrayGetCount", 'q', "@"), array.w, 1);
    if (!index) {
        sw_expect_sym(p, ")");
        return (SwVal){.type = SW_TYPE_INT, .n = 1, .w = {count}};
    }
    sw_expect_sym(p, ",");
    SwVal offset = sw_convert(p, sw_expr(p, 1), SW_TYPE_INT, line);
    sw_expect_sym(p, ")");
    sw_index_check(sw_compare(CC_GE, offset.w[0], sw_const(0)), line);
    sw_index_check(sw_compare(CC_LT, offset.w[0], count), line);
    uint16_t args[] = {array.w[0], offset.w[0]};
    uint16_t raw = sw_call_import(p, cf_objc_extern("CFArrayGetValueAtIndex", '*', "@q"), args, 2);
    int ptr = sw_type_intern(p, SW_T_RAW_POINTER, 0, 0);
    return (SwVal){.type = sw_type_intern(p, SW_T_OPTIONAL, 0, ptr), .n = 2,
                   .w = {sw_compare(CC_NE, raw, sw_const(0)), raw}};
}

/* CVDisplayLink is a bridged, reference-counted Core Foundation object.
 * The create calls transfer their +1 result to the caller's optional slot. */
static SwVal sw_display_link(SwiftParser *p, const char *name, int line) {
    int link = sw_named_type(p, "CVDisplayLink");
    int status = sw_named_type(p, "CVReturn");
    int display = sw_named_type(p, "CGDirectDisplayID");
    sw_next(&p->lex);
    if (!strcmp(name, "kCVReturnSuccess") || !strcmp(name, "kCVReturnError"))
        return (SwVal){.type = status, .n = 1, .w = {sw_const(!strcmp(name, "kCVReturnSuccess") ? 0 : -6660)}};
    int active = !strcmp(name, "CVDisplayLinkCreateWithActiveCGDisplays");
    int create = active || !strcmp(name, "CVDisplayLinkCreateWithCGDisplay");
    int set = !strcmp(name, "CVDisplayLinkSetCurrentCGDisplay");
    int get = !strcmp(name, "CVDisplayLinkGetCurrentCGDisplay");
    int running = !strcmp(name, "CVDisplayLinkIsRunning");
    if (!create && !set && !get && !running && strcmp(name, "CVDisplayLinkStart") &&
        strcmp(name, "CVDisplayLinkStop")) sw_die(line, "unsupported CoreVideo function '%s'", name);
    sw_expect_sym(p, "(");
    uint16_t args[2], buffer = 0;
    int count = 0;
    SwVar *out = NULL;
    if (!create) args[count++] = sw_convert(p, sw_expr(p, 1), link, line).w[0];
    if (set) sw_expect_sym(p, ",");
    if (set || (create && !active))
        args[count++] = sw_convert(p, sw_typed_expr(p, display), display, line).w[0];
    if (create) {
        if (!active) sw_expect_sym(p, ",");
        sw_expect_sym(p, "&");
        out = sw_var(p, p->lex.t.text, line);
        if (!out->is_var || out->type != sw_type_intern(p, SW_T_OPTIONAL, 0, link))
            sw_die(line, "expected mutable CVDisplayLink? output");
        sw_next(&p->lex);
        args[count++] = buffer = sw_stack_buffer(p, 8);
        sw_node(OP_MEM_ST, 0, MEM_I64, buffer, WIRE_NONE, sw_const(0), 0);
    }
    sw_expect_sym(p, ")");
    SwVal result = sw_framework_call(p, "/System/Library/Frameworks/CoreVideo.framework/CoreVideo",
                                     name, args, count, line);
    if (out) {
        uint16_t object = sw_node(OP_MEM_LD, 0, MEM_I64, buffer, WIRE_NONE, WIRE_NONE, 0);
        uint16_t valid = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE, object, sw_const(0), WIRE_NONE, 0);
        sw_release_value(p, sw_read_var(p, out), line);
        sw_write_var(p, out, (SwVal){.type = out->type, .n = 2, .w = {valid, object}});
    }
    result.type = running ? SW_TYPE_BOOL : get ? display : status;
    result.w[0] = sw_actor_norm(result.w[0], running ? 8 : 32, running || get);
    return result;
}

static SwVal sw_logger_init(SwiftParser *p, int line) {
    sw_next(&p->lex);
    sw_expect_sym(p, "(");
    sw_foundation_label(p, "subsystem");
    SwVal subsystem = sw_convert(p, sw_expr(p, 1), SW_TYPE_STRING, line);
    sw_expect_sym(p, ",");
    sw_foundation_label(p, "category");
    SwVal category = sw_convert(p, sw_expr(p, 1), SW_TYPE_STRING, line);
    sw_expect_sym(p, ")");
    uint16_t args[] = {sw_packed_bytes(p, subsystem, 1, line), sw_packed_bytes(p, category, 1, line)};
    uint16_t log = sw_call_import(p, cf_objc_extern("os_log_create", '@', "**"), args, 2);
    SwVal result = {.type = sw_named_type(p, "Logger"), .n = 1, .w = {log}};
    sw_owned_result(p, result, line);
    return result;
}

static SwVal sw_logger_message(SwiftParser *p, int line) {
    SwToken tok = p->lex.t;
    if (tok.kind != SW_STR) sw_die(line, "Logger requires a string literal");
    if (!tok.interp) return sw_string_literal_expr(p, tok);
    p->lex.pos = tok.raw_pos;
    p->lex.line = tok.line + !!tok.closing;
    char buf[SW_MAX_LONG_STRING + 1];
    int len;
    int more = sw_lex_string_chunk(&p->lex, tok.closing, tok.hashes, buf, &len);
    SwVal text = sw_string_value(p, buf, len, line);
    while (more) {
        sw_next(&p->lex);
        SwVal value = sw_expr(p, 1);
        int visible = value.type == SW_TYPE_INT || value.type == SW_TYPE_DOUBLE || sw_fixed_integer(p, value.type);
        if (sw_accept_sym(p, ",")) {
            sw_foundation_label(p, "privacy");
            sw_expect_sym(p, ".");
            visible = !strcmp(p->lex.t.text, "public");
            sw_expect_word(p, visible ? "public" : "private");
        }
        if (p->lex.t.kind != SW_SYM || strcmp(p->lex.t.text, ")"))
            sw_die(line, "expected ')' after Logger interpolation");
        SwVal fragment = visible ? sw_stringify(p, value, line) : sw_string_value(p, "<private>", 9, line);
        text = sw_string_concat(p, text, fragment, line);
        more = sw_lex_string_chunk(&p->lex, tok.closing, tok.hashes, buf, &len);
        text = sw_string_concat(p, text, sw_string_value(p, buf, len, line), line);
    }
    sw_next(&p->lex);
    return text;
}

static SwVal sw_logger_method(SwiftParser *p, SwVal log, const char *field, int line) {
    int level = !strcmp(field, "debug") || !strcmp(field, "trace") ? 2 :
                !strcmp(field, "info") ? 1 : !strcmp(field, "error") || !strcmp(field, "warning") ? 16 :
                !strcmp(field, "fault") || !strcmp(field, "critical") ? 17 :
                !strcmp(field, "notice") || !strcmp(field, "log") ? 0 : -1;
    if (level < 0) sw_die(line, "unsupported Logger method '%s'", field);
    sw_expect_sym(p, "(");
    uint16_t check[] = {log.w[0], sw_const(level)};
    uint16_t enabled = sw_call_import(p, cf_objc_extern("os_log_type_enabled", 'B', "@B"), check, 2);
    uint32_t done = cf_new_label(line);
    sw_node(OP_BRZ, 0, 0, enabled, WIRE_NONE, WIRE_NONE, done);
    SwVal text = sw_logger_message(p, line);
    sw_expect_sym(p, ")");
    /* Match the SDK os_log_with_type buffer for one public C string.
     * Format bytes are constant, and private values are redacted above. */
    uint16_t bytes = sw_packed_bytes(p, text, 1, line);
    uint16_t buffer = sw_stack_buffer(p, 16);
    sw_node(OP_MEM_ST, 0, MEM_I64, buffer, WIRE_NONE, sw_const(0x08220102), 0);
    sw_node(OP_MEM_ST, 0, MEM_I64, buffer, WIRE_NONE, bytes, 4);
    uint16_t index = sw_const(0);
    uint16_t header = sw_call_import(p, cf_objc_extern("_dyld_get_image_header", '@', "I"), &index, 1);
    uint16_t args[] = {header, log.w[0], check[1], sw_url_cstring("%{public}s"), buffer, sw_const(12)};
    sw_call_import(p, cf_objc_extern("_os_log_impl", 'v', "@@B**I"), args, 6);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
    return sw_void_value();
}

static SwVal sw_metal_result(SwiftParser *p, uint16_t obj, const char *name, int line) {
    int type = sw_type_intern(p, SW_T_OPTIONAL, 0, sw_named_type(p, name));
    SwVal value = {.type = type, .n = 2, .w = {sw_compare(CC_NE, obj, sw_const(0)), obj}};
    sw_owned_result(p, value, line);
    return value;
}

static SwVal sw_metal_factory(SwiftParser *p, int device, int line) {
    sw_next(&p->lex);
    if (device) {
        sw_expect_sym(p, "(");
        sw_expect_sym(p, ")");
        SwVal raw = sw_framework_call(p, "/System/Library/Frameworks/Metal.framework/Metal",
                                      "MTLCreateSystemDefaultDevice", NULL, 0, line);
        return sw_metal_result(p, raw.w[0], "MTLDevice", line);
    }
    sw_expect_sym(p, ".");
    sw_expect_word(p, "texture2DDescriptor");
    sw_expect_sym(p, "(");
    const char *labels[] = {"pixelFormat", "width", "height", "mipmapped"};
    int types[] = {sw_named_type(p, "MTLPixelFormat"), SW_TYPE_INT, SW_TYPE_INT, SW_TYPE_BOOL};
    uint16_t args[4];
    for (int i = 0; i < 4; i++) {
        if (i) sw_expect_sym(p, ",");
        sw_foundation_label(p, labels[i]);
        args[i] = sw_convert(p, sw_typed_expr(p, types[i]), types[i], line).w[0];
    }
    sw_expect_sym(p, ")");
    uint16_t pool = sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPush", '@', ""), NULL, 0);
    sw_load_framework(p, "/System/Library/Frameworks/Metal.framework", line);
    uint16_t cls = sw_objc_lookup(p, "objc_getClass", "MTLTextureDescriptor");
    uint16_t obj = sw_objc_send(p, "MTLTextureDescriptor",
        "texture2DDescriptorWithPixelFormat:width:height:mipmapped:", cls, args, 4);
    sw_require_objc(obj, line);
    sw_objc_reference(p, obj, 1);
    sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPop", 'v', "@"), &pool, 1);
    SwVal result = {.type = sw_named_type(p, "MTLTextureDescriptor"), .n = 1, .w = {obj}};
    sw_owned_result(p, result, line);
    return result;
}

void sw_texture_descriptor_set(SwiftParser *p, SwVal target, const char *field, int line) {
    int usage = !strcmp(field, "usage");
    if (!usage && strcmp(field, "storageMode")) sw_die(line, "unsupported MTLTextureDescriptor setter '%s'", field);
    if (usage) sw_expect_sym(p, "[");
    sw_expect_sym(p, ".");
    sw_expect_word(p, usage ? "shaderRead" : "shared");
    if (usage) sw_expect_sym(p, "]");
    uint16_t arg = sw_const(usage ? 1 : 0);
    sw_objc_send(p, "MTLTextureDescriptor", usage ? "setUsage:" : "setStorageMode:", target.w[0], &arg, 1);
}

static SwVal sw_attributed_string(SwiftParser *p, int line) {
    sw_expect_sym(p, "(");
    sw_foundation_label(p, "string");
    SwVal text = sw_convert(p, sw_expr(p, 1), SW_TYPE_STRING, line);
    uint16_t pool = sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPush", '@', ""), NULL, 0);
    uint16_t dict = sw_const(0);
    if (sw_accept_sym(p, ",")) {
        sw_foundation_label(p, "attributes");
        if (sw_accept_sym(p, "[")) {
            uint16_t cls = sw_objc_lookup(p, "objc_getClass", "NSMutableDictionary");
            dict = sw_objc_send(p, "NSMutableDictionary", "dictionary", cls, NULL, 0);
            int key_type = sw_type_intern(p, SW_T_ATTRIBUTE_KEY, 0, 0);
            if (!sw_accept_sym(p, ":")) {
                do {
                    SwVal key = sw_convert(p, sw_typed_expr(p, key_type), key_type, line);
                    sw_expect_sym(p, ":");
                    SwVal value = sw_expr(p, 1);
                    if (value.type < 0 || !sw_objc_kind(p->types[value.type].kind))
                        sw_die(line, "expected Objective-C attribute value");
                    key.type = SW_TYPE_STRING;
                    uint16_t pair[] = {value.w[0], sw_nsstring_object(p, key, line)};
                    sw_objc_send(p, NULL, "setObject:forKey:", dict, pair, 2);
                    sw_objc_reference(p, pair[1], 0);
                } while (sw_accept_sym(p, ",") && strcmp(p->lex.t.text, "]"));
            }
            sw_expect_sym(p, "]");
        } else sw_expect_word(p, "nil");
    }
    sw_expect_sym(p, ")");
    uint16_t cls = sw_objc_lookup(p, "objc_getClass", "NSAttributedString");
    uint16_t obj = sw_objc_send(p, "NSObject", "alloc", cls, NULL, 0);
    uint16_t args[] = {sw_nsstring_object(p, text, line), dict};
    obj = sw_objc_send(p, "NSAttributedString", "initWithString:attributes:", obj, args, 2);
    sw_objc_reference(p, args[0], 0);
    sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPop", 'v', "@"), &pool, 1);
    SwVal result = {.type = sw_named_type(p, "NSAttributedString"), .n = 1, .w = {obj}};
    sw_owned_result(p, result, line);
    return result;
}

static SwVal sw_map_table_init(SwiftParser *p, int line) {
    int type = sw_parse_type(p);
    sw_expect_sym(p, "(");
    uint16_t args[3];
    for (int i = 0; i < 2; i++) {
        if (i) sw_expect_sym(p, ",");
        sw_foundation_label(p, i ? "valueOptions" : "keyOptions");
        sw_expect_sym(p, ".");
        int weak = !strcmp(p->lex.t.text, "weakMemory");
        sw_expect_word(p, weak ? "weakMemory" : "strongMemory");
        args[i] = sw_const(weak ? 5 : 0);
    }
    sw_expect_sym(p, ")");
    args[2] = sw_const(0);
    uint16_t cls = sw_objc_lookup(p, "objc_getClass", "NSMapTable");
    uint16_t obj = sw_objc_send(p, "NSObject", "alloc", cls, NULL, 0);
    obj = sw_objc_send(p, "NSMapTable", "initWithKeyOptions:valueOptions:capacity:", obj, args, 3);
    SwVal result = {.type = type, .n = 1, .w = {obj}};
    sw_owned_result(p, result, line);
    return result;
}

static SwVal sw_hash_table(SwiftParser *p, int line) {
    int type = sw_parse_type(p);
    sw_expect_sym(p, ".");
    sw_expect_word(p, "weakObjects");
    sw_expect_sym(p, "(");
    sw_expect_sym(p, ")");
    uint16_t pool = sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPush", '@', ""), NULL, 0);
    uint16_t cls = sw_objc_lookup(p, "objc_getClass", "NSHashTable");
    uint16_t obj = sw_objc_send(p, "NSHashTable", "weakObjectsHashTable", cls, NULL, 0);
    sw_require_objc(obj, line);
    sw_objc_reference(p, obj, 1);
    sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPop", 'v', "@"), &pool, 1);
    SwVal result = {.type = type, .n = 1, .w = {obj}};
    sw_owned_result(p, result, line);
    return result;
}

static SwVal sw_hash_table_member(SwiftParser *p, SwVal table, const char *field, int line) {
    int elem = p->types[table.type].inner;
    SwClass *cd = sw_is_class(p, elem) ? &p->classes[p->types[elem].ref] : NULL;
    if (!strcmp(field, "add") || !strcmp(field, "remove")) {
        sw_expect_sym(p, "(");
        SwVal value = sw_convert(p, sw_expr(p, 1), elem, line);
        sw_expect_sym(p, ")");
        uint16_t obj = value.w[0];
        if (cd) obj = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), obj, WIRE_NONE, WIRE_NONE, 0);
        sw_objc_send(p, "NSHashTable", !strcmp(field, "add") ? "addObject:" : "removeObject:", table.w[0], &obj, 1);
        return sw_void_value();
    }
    if (strcmp(field, "allObjects")) sw_die(line, "unsupported NSHashTable member '%s'", field);
    /* The weak table owns no elements. Retain the snapshot before the
     * temporary NSArray is drained and project native views to Swift state. */
    uint16_t pool = sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPush", '@', ""), NULL, 0);
    uint16_t array = sw_objc_send(p, "NSHashTable", "allObjects", table.w[0], NULL, 0);
    uint16_t count = sw_objc_send(p, NULL, "count", array, NULL, 0);
    uint16_t base = sw_field_arena_alloc_words(p, sw_node(OP_ADD, FLAG_PURE, 0, count, sw_const(1), WIRE_NONE, 0), line);
    unsigned slot = sw_new_slot(p->core);
    sw_write_slot(slot, sw_const(0));
    uint32_t loop = cf_new_label(line), done = cf_new_label(line);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, loop);
    uint16_t i = sw_read_slot(slot);
    sw_node(OP_BRZ, 0, 0, sw_compare(CC_LT, i, count), WIRE_NONE, WIRE_NONE, done);
    uint16_t obj = sw_objc_send(p, NULL, "objectAtIndex:", array, &i, 1);
    sw_objc_reference(p, obj, 1);
    uint16_t item = cd ? sw_view_state(p, cd, obj) : obj;
    sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), sw_array_elem_addr(p, base, i, line), WIRE_NONE, item, 0);
    sw_write_slot(slot, sw_node(OP_ADD, FLAG_PURE, 0, i, sw_const(1), WIRE_NONE, 0));
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, loop);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
    sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPop", 'v', "@"), &pool, 1);
    SwVal result = {.type = sw_array_type(p, elem, line), .n = 2, .w = {base, count}};
    sw_owned_result(p, result, line);
    return result;
}

static SwVal sw_map_table_member(SwiftParser *p, SwVal table, const char *field, int line) {
    int set = !strcmp(field, "setObject"), remove = !strcmp(field, "removeObject");
    if (!set && !remove && strcmp(field, "object")) sw_die(line, "unsupported NSMapTable member '%s'", field);
    int type = p->types[table.type].inner;
    sw_expect_sym(p, "(");
    uint16_t args[2];
    if (set) {
        args[0] = sw_convert(p, sw_expr(p, 1), type, line).w[0];
        sw_expect_sym(p, ",");
    }
    sw_foundation_label(p, "forKey");
    SwVal key = sw_expr(p, 1);
    if (key.type < 0 || !sw_objc_kind(p->types[key.type].kind)) sw_die(line, "expected Objective-C key");
    args[set] = key.w[0];
    sw_expect_sym(p, ")");
    const char *selector = set ? "setObject:forKey:" : remove ? "removeObjectForKey:" : "objectForKey:";
    uint16_t obj = sw_objc_send(p, NULL, selector, table.w[0], args, set + 1);
    if (set || remove) return sw_void_value();
    sw_objc_reference(p, obj, 1);
    SwVal result = {.type = sw_type_intern(p, SW_T_OPTIONAL, 0, type), .n = 2,
                    .w = {sw_compare(CC_NE, obj, sw_const(0)), obj}};
    sw_owned_result(p, result, line);
    return result;
}

static SwVal sw_mtk_loader(SwiftParser *p, int line) {
    sw_next(&p->lex);
    sw_expect_sym(p, "(");
    sw_foundation_label(p, "device");
    SwVal device = sw_convert(p, sw_expr(p, 1), sw_named_type(p, "MTLDevice"), line);
    sw_expect_sym(p, ")");
    sw_load_framework(p, "/System/Library/Frameworks/MetalKit.framework", line);
    uint16_t cls = sw_objc_lookup(p, "objc_getClass", "MTKTextureLoader");
    uint16_t obj = sw_objc_send(p, "NSObject", "alloc", cls, NULL, 0);
    obj = sw_objc_send(p, "MTKTextureLoader", "initWithDevice:", obj, device.w, 1);
    SwVal result = {.type = sw_named_type(p, "MTKTextureLoader"), .n = 1, .w = {obj}};
    sw_owned_result(p, result, line);
    return result;
}

static SwVal sw_metal_member(SwiftParser *p, SwVal v, const char *field, int line) {
    if (p->types[v.type].kind == SW_T_MTL_BUFFER) {
        if (!strcmp(field, "length"))
            return (SwVal){.type = SW_TYPE_INT, .n = 1, .w = {sw_objc_send(p, NULL, "length", v.w[0], NULL, 0)}};
        if (strcmp(field, "contents")) sw_die(line, "unsupported MTLBuffer member '%s'", field);
        sw_expect_sym(p, "(");
        sw_expect_sym(p, ")");
        int type = sw_type_intern(p, SW_T_RAW_POINTER, 1, 0);
        return (SwVal){.type = type, .n = 1, .w = {sw_objc_send(p, "MTLBuffer", "contents", v.w[0], NULL, 0)}};
    }
    if (p->types[v.type].kind == SW_T_MTK_LOADER) {
        if (strcmp(field, "newTexture")) sw_die(line, "unsupported MTKTextureLoader member '%s'", field);
        sw_expect_sym(p, "(");
        sw_foundation_label(p, "data");
        SwVal data = sw_convert(p, sw_expr(p, 1), sw_type_intern(p, SW_T_DATA, 0, 0), line);
        sw_expect_sym(p, ",");
        sw_foundation_label(p, "options");
        sw_expect_word(p, "nil");
        sw_expect_sym(p, ")");
        uint16_t pool = sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPush", '@', ""), NULL, 0);
        uint16_t args[] = {sw_nsdata_object(p, data, line), sw_const(0), sw_file_error_out(p)};
        uint16_t obj = sw_objc_send(p, "MTKTextureLoader", "newTextureWithData:options:error:", v.w[0], args, 3);
        uint16_t status = sw_file_status(p, sw_compare(CC_NE, obj, sw_const(0)), args[2], line);
        sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPop", 'v', "@"), &pool, 1);
        int type = sw_type_intern(p, SW_T_EFFECT_RESULT, SW_THROWS, sw_named_type(p, "MTLTexture"));
        SwVal result = {.type = type, .n = 2, .w = {status, obj}};
        sw_owned_result(p, result, line);
        return sw_effect_result(p, result, p->try_mode, line);
    }
    if (p->types[v.type].kind == SW_T_MTL_DEVICE) {
        sw_expect_sym(p, "(");
        if (!strcmp(field, "supportsFamily")) {
            sw_expect_sym(p, ".");
            int family = !strcmp(p->lex.t.text, "apple3") ? 1003 : !strcmp(p->lex.t.text, "mac2") ? 2002 : 0;
            if (!family || p->lex.t.kind != SW_ID) sw_die(line, "unsupported Metal GPU family");
            sw_next(&p->lex);
            sw_expect_sym(p, ")");
            uint16_t arg = sw_const(family);
            uint16_t ok = sw_objc_send(p, "MTLDevice", "supportsFamily:", v.w[0], &arg, 1);
            return (SwVal){.type = SW_TYPE_BOOL, .n = 1, .w = {sw_actor_norm(ok, 1, true)}};
        }
        if (!strcmp(field, "makeBuffer")) {
            sw_foundation_label(p, "length");
            SwVal length = sw_convert(p, sw_expr(p, 1), SW_TYPE_INT, line);
            if (sw_accept_sym(p, ",")) {
                sw_foundation_label(p, "options");
                if (sw_accept_sym(p, "[")) sw_expect_sym(p, "]");
                else {
                    sw_expect_sym(p, ".");
                    sw_expect_word(p, "storageModeShared");
                }
            }
            sw_expect_sym(p, ")");
            uint16_t args[] = {length.w[0], sw_const(0)};
            uint16_t obj = sw_objc_send(p, "MTLDevice", "newBufferWithLength:options:", v.w[0], args, 2);
            return sw_metal_result(p, obj, "MTLBuffer", line);
        }
        if (strcmp(field, "makeTexture")) sw_die(line, "unsupported MTLDevice member '%s'", field);
        sw_foundation_label(p, "descriptor");
        SwVal desc = sw_convert(p, sw_expr(p, 1), sw_named_type(p, "MTLTextureDescriptor"), line);
        sw_expect_sym(p, ")");
        uint16_t obj = sw_objc_send(p, "MTLDevice", "newTextureWithDescriptor:", v.w[0], desc.w, 1);
        return sw_metal_result(p, obj, "MTLTexture", line);
    }
    int format = !strcmp(field, "pixelFormat");
    if (!format && strcmp(field, "width") && strcmp(field, "height"))
        sw_die(line, "unsupported MTLTexture member '%s'", field);
    int type = format ? sw_named_type(p, "MTLPixelFormat") : SW_TYPE_INT;
    return (SwVal){.type = type, .n = 1, .w = {sw_objc_send(p, "MTLTexture", field, v.w[0], NULL, 0)}};
}

SwVal sw_layer_property(SwiftParser *p, SwVal target, const char *field, int write, int line) {
    static const struct { const char *name, *setter; int metal, type; } props[] = {
        {"needsDisplayOnBoundsChange", "setNeedsDisplayOnBoundsChange:", 0, SW_TYPE_BOOL},
        {"isOpaque", "setOpaque:", 0, SW_TYPE_BOOL},
        {"contentsScale", "setContentsScale:", 0, SW_TYPE_DOUBLE},
        {"presentsWithTransaction", "setPresentsWithTransaction:", 1, SW_TYPE_BOOL},
        {"framebufferOnly", "setFramebufferOnly:", 1, SW_TYPE_BOOL}
    };
    for (size_t i = 0; i < sizeof(props) / sizeof(props[0]); i++) {
        if (strcmp(field, props[i].name) || (props[i].metal && !p->types[target.type].ref)) continue;
        const char *cls = props[i].metal ? "CAMetalLayer" : "CALayer";
        int type = props[i].type;
        if (write) {
            SwVal value = sw_convert(p, sw_typed_expr(p, type), type, line);
            uint16_t arg = type == SW_TYPE_DOUBLE ? sw_double_bits(p, value.w[0], 1) : value.w[0];
            sw_objc_send(p, cls, props[i].setter, target.w[0], &arg, 1);
            return sw_void_value();
        }
        uint16_t raw = sw_objc_send(p, cls, field, target.w[0], NULL, 0);
        uint16_t result = type == SW_TYPE_DOUBLE ? sw_double_bits(p, raw, 0) : sw_actor_norm(raw, 1, true);
        return (SwVal){.type = type, .n = 1, .w = {result}};
    }
    sw_die(line, "unsupported layer property '%s'", field);
    return sw_void_value();
}

static SwVal sw_ca_transaction(SwiftParser *p, int line) {
    sw_next(&p->lex);
    sw_expect_sym(p, ".");
    SwToken method = p->lex.t;
    int read = !strcmp(method.text, "animationDuration");
    int write = !strcmp(method.text, "setAnimationDuration");
    if (method.kind != SW_ID || (!read && !write && strcmp(method.text, "begin") &&
        strcmp(method.text, "commit") && strcmp(method.text, "flush")))
        sw_die(line, "unsupported CATransaction method '%s'", method.text);
    sw_next(&p->lex);
    sw_expect_sym(p, "(");
    uint16_t arg = 0;
    if (write) {
        SwVal value = sw_convert(p, sw_typed_expr(p, SW_TYPE_DOUBLE), SW_TYPE_DOUBLE, line);
        arg = sw_double_bits(p, value.w[0], 1);
    }
    sw_expect_sym(p, ")");
    sw_load_framework(p, "/System/Library/Frameworks/QuartzCore.framework", line);
    uint16_t cls = sw_objc_lookup(p, "objc_getClass", "CATransaction");
    sw_require_objc(cls, line);
    uint16_t raw = sw_objc_send(p, "CATransaction", write ? "setAnimationDuration:" : method.text,
                                cls, &arg, write);
    if (!read) return sw_void_value();
    return (SwVal){.type = SW_TYPE_DOUBLE, .n = 1, .w = {sw_double_bits(p, raw, 0)}};
}

static SwVal sw_coder_init(SwiftParser *p, const char *name, int line) {
    int type = sw_named_type(p, name);
    int reading = p->types[type].ref == 2;
    sw_next(&p->lex);
    sw_expect_sym(p, "(");
    sw_foundation_label(p, reading ? "forReadingFrom" : "requiringSecureCoding");
    int input = reading ? sw_type_intern(p, SW_T_DATA, 0, 0) : SW_TYPE_BOOL;
    SwVal value = sw_convert(p, sw_expr(p, 1), input, line);
    sw_expect_sym(p, ")");
    uint16_t cls = sw_objc_lookup(p, "objc_getClass", name);
    uint16_t obj = sw_objc_send(p, "NSObject", "alloc", cls, NULL, 0);
    if (!reading) {
        obj = sw_objc_send(p, name, "initRequiringSecureCoding:", obj, value.w, 1);
        SwVal result = {.type = type, .n = 1, .w = {obj}};
        sw_owned_result(p, result, line);
        return result;
    }
    uint16_t pool = sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPush", '@', ""), NULL, 0);
    uint16_t args[] = {sw_nsdata_object(p, value, line), sw_file_error_out(p)};
    obj = sw_objc_send(p, name, "initForReadingFromData:error:", obj, args, 2);
    uint16_t status = sw_file_status(p, sw_compare(CC_NE, obj, sw_const(0)), args[1], line);
    sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPop", 'v', "@"), &pool, 1);
    SwVal result = {.type = sw_type_intern(p, SW_T_EFFECT_RESULT, SW_THROWS, type), .n = 2, .w = {status, obj}};
    sw_owned_result(p, result, line);
    return sw_effect_result(p, result, p->try_mode, line);
}

static SwVal sw_coder_member(SwiftParser *p, SwVal value, const char *field, int line) {
    int kind = p->types[value.type].ref;
    if (kind == 1 && !strcmp(field, "encodedData")) {
        uint16_t obj = sw_objc_send(p, "NSKeyedArchiver", field, value.w[0], NULL, 0);
        SwVal bytes = sw_native_bytes_optional(p, obj, 0, line);
        return (SwVal){.type = p->types[bytes.type].inner, .n = 2, .w = {bytes.w[1], bytes.w[2]}};
    }
    if (!kind || strcmp(field, kind == 1 ? "finishEncoding" : "finishDecoding"))
        sw_die(line, "unsupported coder member '%s'", field);
    sw_expect_sym(p, "(");
    sw_expect_sym(p, ")");
    sw_objc_send(p, kind == 1 ? "NSKeyedArchiver" : "NSKeyedUnarchiver", field, value.w[0], NULL, 0);
    return sw_void_value();
}

static void sw_view_isolation(SwiftParser *p, int line) {
    if (g_cf.target_arch != ARCH_ARM64) sw_die(line, "NSView geometry requires Apple Silicon");
    if (!p->in_top_level && !p->in_main_actor) sw_die(line, "NSView requires main actor isolation");
}

static SwVal sw_window_constrain(SwiftParser *p, uint16_t obj, int parent, int line) {
    sw_view_isolation(p, line);
    sw_expect_sym(p, "(");
    int rect = sw_named_type(p, "CGRect");
    SwVal input = sw_convert(p, sw_typed_expr(p, rect), rect, line);
    sw_expect_sym(p, ",");
    sw_foundation_label(p, "to");
    int type = sw_type_intern(p, SW_T_OPTIONAL, 0, sw_named_type(p, "NSScreen"));
    SwVal screen = sw_convert(p, sw_expr(p, 1), type, line);
    sw_expect_sym(p, ")");
    uint16_t receiver = obj;
    if (parent) {
        uint16_t base = sw_view_parent(p, &p->classes[p->types[p->type_scope].ref]);
        receiver = sw_stack_buffer(p, 16);
        sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), receiver, WIRE_NONE, obj, 0);
        sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), receiver, WIRE_NONE, base, 8);
    }
    uint16_t args[7] = {receiver, sw_objc_lookup(p, "sel_registerName", "constrainFrameRect:toScreen:")};
    for (int i = 0; i < 4; i++) args[2 + i] = sw_double_bits(p, input.w[i], 1);
    args[6] = sw_node(OP_MUX, FLAG_PURE, 0, screen.w[1], sw_const(0), screen.w[0], 0);
    uint16_t slot = sw_stack_buffer(p, 32);
    g_cf.nodes[slot].aux = ARM64_HFA4D;
    int eid = cf_objc_extern(parent ? "objc_msgSendSuper" : "objc_msgSend", 'v', parent ? "*@dddd@" : "@@dddd@");
    uint16_t call = sw_call_import(p, eid, args, 7);
    g_cf.nodes[call].in2 = slot;
    SwVal result = {.type = rect, .n = 4};
    for (int i = 0; i < 4; i++)
        result.w[i] = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), slot, WIRE_NONE, WIRE_NONE, i * 8);
    return result;
}

void sw_window_set(SwiftParser *p, SwVal window, const char *field, int line) {
    sw_view_isolation(p, line);
    int level = !strcmp(field, "level");
    int type = sw_named_type(p, level ? "NSWindowLevel" : "NSWindowStyleMask");
    SwVal value = sw_convert(p, sw_typed_expr(p, type), type, line);
    sw_objc_send(p, "NSWindow", level ? "setLevel:" : "setStyleMask:", window.w[0], value.w, 1);
}

static SwVal sw_window_flag(SwiftParser *p, uint16_t obj, const char *field, int line) {
    sw_view_isolation(p, line);
    const char *selector = !strcmp(field, "canBecomeKey") ? "canBecomeKeyWindow" :
                           !strcmp(field, "canBecomeMain") ? "canBecomeMainWindow" : "isKeyWindow";
    uint16_t flag = sw_objc_send(p, "NSWindow", selector, obj, NULL, 0);
    return (SwVal){.type = SW_TYPE_BOOL, .n = 1, .w = {sw_actor_norm(flag, 1, true)}};
}

static unsigned sw_window_arguments(SwiftParser *p, SwVal *args, int line) {
    sw_foundation_label(p, "contentRect");
    int type = sw_named_type(p, "CGRect");
    args[0] = sw_convert(p, sw_typed_expr(p, type), type, line);
    sw_expect_sym(p, ",");
    sw_foundation_label(p, "styleMask");
    args[1] = sw_typed_expr(p, sw_named_type(p, "NSWindowStyleMask"));
    sw_expect_sym(p, ",");
    sw_foundation_label(p, "backing");
    sw_expect_sym(p, ".");
    sw_expect_word(p, "buffered");
    sw_expect_sym(p, ",");
    sw_foundation_label(p, "defer");
    args[2] = sw_convert(p, sw_expr(p, 1), SW_TYPE_BOOL, line);
    sw_expect_sym(p, ")");
    return 3;
}

static uint16_t sw_window_init(SwiftParser *p, uint16_t obj, SwVal *values) {
    uint16_t args[7];
    for (int i = 0; i < 4; i++) args[i] = sw_double_bits(p, values[0].w[i], 1);
    args[4] = values[1].w[0];
    args[5] = sw_const(2); /* NSBackingStoreBuffered */
    args[6] = values[2].w[0];
    return sw_objc_send(p, "NSWindow", "initWithContentRect:styleMask:backing:defer:", obj, args, 7);
}

static uint16_t sw_view_frame(SwiftParser *p, uint16_t obj, SwVal frame, int line) {
    frame = sw_convert(p, frame, sw_named_type(p, "CGRect"), line);
    uint16_t args[4];
    for (int i = 0; i < 4; i++) args[i] = sw_double_bits(p, frame.w[i], 1);
    return sw_objc_send(p, "NSView", "initWithFrame:", obj, args, 4);
}

static uint16_t sw_view_class(SwiftParser *p, SwClass *cd, int line) {
    sw_view_isolation(p, line);
    uint16_t slot = sw_glob_addr(cd->objc_class_off);
    uint16_t cls = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), slot, WIRE_NONE, WIRE_NONE, 0);
    uint32_t ready = cf_new_label(line);
    sw_node(OP_BRNZ, 0, 0, cls, WIRE_NONE, WIRE_NONE, ready);
    sw_load_framework(p, "/System/Library/Frameworks/AppKit.framework", line);
    char name[96], encoding[32];
    snprintf(name, sizeof(name), "CFabricView_%d_%s", cd->type_id, cd->name);
    SwClass *base = cd->view_parent ? &p->classes[p->types[cd->view_parent].ref] : NULL;
    int prefix = base ? base->total_nvals : 0;
    int words = cd->total_nvals - prefix;
    snprintf(encoding, sizeof(encoding), "[%dQ]", words);
    uint16_t parent = base ? sw_view_class(p, base, line) : sw_view_parent(p, cd);
    uint16_t args[] = {parent, sw_url_cstring(name), sw_const(0)};
    cls = sw_call_import(p, cf_objc_extern("objc_allocateClassPair", '@', "@*Q"), args, 3);
    sw_require_objc(cls, line);
    char field_name[48] = "_cfSwiftState";
    if (base) snprintf(field_name, sizeof(field_name), "_cfSwiftFields_%d", cd->type_id);
    uint16_t ivar[] = {cls, sw_url_cstring(field_name), sw_const(words * 8), sw_const(3), sw_url_cstring(encoding)};
    if (words)
        sw_require_objc(sw_call_import(p, cf_objc_extern("class_addIvar", 'B', "@*QB*"), ivar, 5), line);
    uint16_t imp = sw_node(OP_CORE_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, cd->view_dealloc);
    sw_register_actions(p, cd, cls, parent, line);
    for (int property = 0; property < SW_VIEW_PROPERTY_COUNT; property++) if (cd->property_imp[property]) {
        uint16_t setter = sw_node(OP_CORE_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, cd->property_imp[property]);
        uint16_t method[] = {cls, sw_objc_lookup(p, "sel_registerName", sw_view_setters[property]), setter,
                             sw_url_cstring(property == SW_FRAME ? "v@:{CGRect={CGPoint=dd}{CGSize=dd}}" : "v@:B")};
        sw_require_objc(sw_call_import(p, cf_objc_extern("class_addMethod", 'B', "@@**"), method, 4), line);
    }
    static const char *const encodings[SW_VIEW_OVERRIDE_COUNT] = {
        [SW_VIEW_LAYER] = "@@:", [SW_VIEW_OPAQUE] = "B@:", [SW_VIEW_FLIPPED] = "B@:", [SW_VIEW_ACCEPTS] = "B@:",
        [SW_VIEW_HIT] = "@@:{CGPoint=dd}", [SW_VIEW_SIZE] = "v@:{CGSize=dd}",
        [SW_VIEW_FINDER] = "v@:@", [SW_VIEW_SELECT_ALL] = "v@:@", [SW_VIEW_COMMAND] = "v@::", [SW_VIEW_BECOME] = "B@:", [SW_VIEW_RESIGN] = "B@:",
        [SW_VIEW_RESIZE_SUBVIEWS] = "v@:{CGSize=dd}",
        [SW_WINDOW_CONSTRAIN] = "{CGRect={CGPoint=dd}{CGSize=dd}}@:{CGRect={CGPoint=dd}{CGSize=dd}}@",
        [SW_WINDOW_KEY] = "B@:", [SW_WINDOW_MAIN] = "B@:",
        [SW_VIEW_THICKNESS] = "d@:", [SW_VIEW_DIVIDER_COLOR] = "@@:",
        [SW_VIEW_DRAW_DIVIDER] = "v@:{CGRect={CGPoint=dd}{CGSize=dd}}",
        [SW_VIEW_DRAW] = "v@:{CGRect={CGPoint=dd}{CGSize=dd}}"
    };
    for (int i = 0; i < SW_VIEW_OVERRIDE_COUNT; i++) {
        unsigned id = cd->view_overrides[i];
        if (!id) continue;
        uint16_t selector = sw_objc_lookup(p, "sel_registerName", sw_view_selector(i));
        uint16_t fn = sw_node(OP_CORE_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, id);
        const char *signature = sw_view_drag_result(i) ? "Q@:@" :
                                i >= SW_VIEW_KEY_DOWN && sw_view_bool_method(i) ? "B@:@" :
                                i >= SW_VIEW_KEY_DOWN ? "v@:@" : encodings[i] ? encodings[i] : "v@:";
        uint16_t override[] = {cls, selector, fn, sw_url_cstring(signature)};
        sw_require_objc(sw_call_import(p, cf_objc_extern("class_addMethod", 'B', "@@**"), override, 4), line);
    }
    uint16_t method[] = {cls, sw_objc_lookup(p, "sel_registerName", "dealloc"), imp, sw_url_cstring("v@:")};
    sw_require_objc(sw_call_import(p, cf_objc_extern("class_addMethod", 'B', "@@**"), method, 4), line);
    sw_call_import(p, cf_objc_extern("objc_registerClassPair", 'v', "@"), &cls, 1);
    uint16_t offset = WIRE_NONE;
    if (base) offset = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), sw_glob_addr(base->objc_class_off), WIRE_NONE, WIRE_NONE, 8);
    if (words) {
        uint16_t field = sw_call_import(p, cf_objc_extern("class_getInstanceVariable", '@', "@*"), ivar, 2);
        sw_require_objc(field, line);
        uint16_t actual = sw_call_import(p, cf_objc_extern("ivar_getOffset", 'q', "@"), &field, 1);
        if (!base) offset = actual;
        else {
            uint16_t expected = sw_node(OP_ADD, FLAG_PURE, 0, offset, sw_const(prefix * 8), WIRE_NONE, 0);
            sw_require_objc(sw_compare(CC_EQ, actual, expected), line);
        }
    }
    sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), slot, WIRE_NONE, offset, 8);
    sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), slot, WIRE_NONE, cls, 0);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, ready);
    return sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), slot, WIRE_NONE, WIRE_NONE, 0);
}

uint16_t sw_view_instance(SwiftParser *p, SwClass *cd, int line) {
    uint16_t cls = sw_view_class(p, cd, line);
    uint16_t obj = sw_objc_send(p, "NSObject", "alloc", cls, NULL, 0);
    sw_require_objc(obj, line);
    uint16_t state = sw_view_state(p, cd, obj);
    sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), state, WIRE_NONE, obj, 0);
    return state;
}

static void sw_native_view_init(SwiftParser *p, int coder, int line) {
    sw_expect_word(p, "super");
    sw_expect_sym(p, ".");
    sw_expect_word(p, "init");
    sw_expect_sym(p, "(");
    int controller = p->classes[p->types[p->type_scope].ref].appkit_controller;
    if (controller == SW_VIEW_CONTROLLER) {
        sw_foundation_label(p, "nibName");
        sw_expect_word(p, "nil");
        sw_expect_sym(p, ",");
        sw_foundation_label(p, "bundle");
        sw_expect_word(p, "nil");
        sw_expect_sym(p, ")");
        (void)sw_accept_sym(p, ";");
        uint16_t obj = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), sw_read_slot(0), WIRE_NONE, WIRE_NONE, 0);
        uint16_t args[] = {sw_const(0), sw_const(0)};
        uint16_t actual = sw_objc_send(p, "NSViewController", "initWithNibName:bundle:", obj, args, 2);
        sw_require_objc(sw_compare(CC_EQ, obj, actual), line);
        return;
    }
    sw_foundation_label(p, controller ? "window" : coder ? "coder" : "frame");
    SwVal arg = sw_expr(p, 1);
    sw_expect_sym(p, ")");
    (void)sw_accept_sym(p, ";");
    uint16_t obj = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), sw_read_slot(0), WIRE_NONE, WIRE_NONE, 0);
    uint16_t result;
    if (controller) {
        int type = sw_type_intern(p, SW_T_OPTIONAL, 0, sw_named_type(p, "NSWindow"));
        arg = sw_convert(p, arg, type, line);
        uint16_t window = sw_node(OP_MUX, FLAG_PURE, 0, arg.w[1], sw_const(0), arg.w[0], 0);
        result = sw_objc_send(p, "NSWindowController", "initWithWindow:", obj, &window, 1);
    } else if (coder) {
        arg = sw_convert(p, arg, sw_named_type(p, "NSCoder"), line);
        result = sw_objc_send(p, "NSView", "initWithCoder:", obj, arg.w, 1);
        /* A nil Objective-C initializer has consumed its receiver. Return
         * failure without loading or releasing the invalidated Swift state. */
        uint32_t ok = cf_new_label(line);
        sw_node(OP_BRNZ, 0, 0, result, WIRE_NONE, WIRE_NONE, ok);
        sw_node(OP_RET, 0, 0, sw_const(0), WIRE_NONE, WIRE_NONE, 0);
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, ok);
    } else result = sw_view_frame(p, obj, arg, line);
    sw_require_objc(sw_compare(CC_EQ, obj, result), line);
}

static SwVal sw_view_init(SwiftParser *p, const char *name, int line) {
    sw_view_isolation(p, line);
    sw_expect_sym(p, "(");
    sw_foundation_label(p, "frame");
    SwVal frame = sw_typed_expr(p, sw_named_type(p, "CGRect"));
    sw_expect_sym(p, ")");
    uint16_t pool = sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPush", '@', ""), NULL, 0);
    sw_load_framework(p, "/System/Library/Frameworks/AppKit.framework", line);
    uint16_t cls = sw_objc_lookup(p, "objc_getClass", name);
    uint16_t obj = sw_objc_send(p, "NSObject", "alloc", cls, NULL, 0);
    obj = sw_view_frame(p, obj, frame, line);
    sw_require_objc(obj, line);
    sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPop", 'v', "@"), &pool, 1);
    SwVal result = {.type = sw_named_type(p, name), .n = 1, .w = {obj}};
    sw_owned_result(p, result, line);
    return result;
}

static SwVal sw_view_update(SwiftParser *p, uint16_t obj, const char *field, int parent, int line) {
    int resize = !strcmp(field, "setFrameSize") || !strcmp(field, "resizeSubviews");
    int draw = !strcmp(field, "draw") || !strcmp(field, "drawDivider");
    int dimensions = draw ? 4 : resize ? 2 : 0;
    int kind = parent && !strcmp(field, "viewDidAppear") ? SW_VIEW_APPEAR : sw_view_update_name(field);
    int event = kind == SW_VIEW_COMMAND || sw_view_sender_method(kind) || kind >= SW_VIEW_KEY_DOWN;
    int boolean = sw_view_bool_method(kind);
    const char *selector = sw_view_selector(kind);
    sw_expect_sym(p, "(");
    uint16_t args[6], result;
    if (sw_view_sender_method(kind)) {
        if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "nil")) {
            sw_next(&p->lex);
            args[2] = sw_const(0);
        } else {
            SwVal sender = sw_expr(p, 1);
            if (sw_is_optional(p, sender.type) && p->types[p->types[sender.type].inner].kind == SW_T_ANY &&
                sender.n == 4 && p->in_main_actor && sw_is_class(p, p->type_scope) &&
                p->classes[p->types[p->type_scope].ref].appkit_controller == SW_NATIVE_WINDOW) {
                /* Only the native sender representations produced by the
                 * callback bridge can be forwarded as Objective-C objects. */
                uint16_t menu = sw_compare(CC_EQ, sender.w[1], sw_const(sw_named_type(p, "NSMenuItem")));
                uint16_t object = sw_compare(CC_EQ, sender.w[1], sw_const(sw_named_type(p, "NSObjectProtocol")));
                uint16_t valid = sw_node(OP_OR, FLAG_PURE, 0, menu, object, WIRE_NONE, 0);
                sw_require_objc(sw_node(OP_MUX, FLAG_PURE, 0, valid, sw_const(1), sender.w[0], 0), line);
                args[2] = sw_node(OP_MUX, FLAG_PURE, 0, sender.w[2], sw_const(0), sender.w[0], 0);
            } else args[2] = sw_convert(p, sender, sw_named_type(p, "NSObjectProtocol"), line).w[0];
        }
    } else if (kind >= SW_VIEW_DRAG_ENTER) {
        args[2] = sw_convert(p, sw_expr(p, 1), sw_named_type(p, "NSDraggingInfo"), line).w[0];
    } else if (kind == SW_VIEW_FIRST_MOUSE || kind == SW_WINDOW_RESPONDER) {
        if (kind == SW_VIEW_FIRST_MOUSE) sw_foundation_label(p, "for");
        int type = sw_type_intern(p, SW_T_OPTIONAL, 0, sw_named_type(p, kind == SW_WINDOW_RESPONDER ? "NSResponder" : "NSEvent"));
        SwVal value = sw_convert(p, sw_expr(p, 1), type, line);
        args[2] = sw_node(OP_MUX, FLAG_PURE, 0, value.w[1], sw_const(0), value.w[0], 0);
    } else if (event) {
        if (kind != SW_WINDOW_SEND) sw_foundation_label(p, kind == SW_VIEW_COMMAND ? "by" : "with");
        int type = sw_named_type(p, kind == SW_VIEW_COMMAND ? "Selector" : "NSEvent");
        args[2] = sw_convert(p, sw_expr(p, 1), type, line).w[0];
    }
    if (dimensions) {
        if (kind == SW_VIEW_DRAW_DIVIDER) sw_foundation_label(p, "in");
        if (kind == SW_VIEW_RESIZE_SUBVIEWS) sw_foundation_label(p, "withOldSize");
        int type = sw_named_type(p, draw ? "CGRect" : "CGSize");
        SwVal geometry = sw_convert(p, sw_typed_expr(p, type), type, line);
        for (int i = 0; i < dimensions; i++) args[2 + i] = sw_double_bits(p, geometry.w[i], 1);
    }
    sw_expect_sym(p, ")");
    if (parent) {
        uint16_t cls = sw_view_parent(p, &p->classes[p->types[p->type_scope].ref]);
        args[0] = sw_stack_buffer(p, 16);
        sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), args[0], WIRE_NONE, obj, 0);
        sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), args[0], WIRE_NONE, cls, 8);
        args[1] = sw_objc_lookup(p, "sel_registerName", selector);
        const char *abi = kind == SW_VIEW_COMMAND ? "*@*" : event ? "*@@" : draw ? "*@dddd" : resize ? "*@dd" : "*@";
        result = sw_call_import(p, cf_objc_extern("objc_msgSendSuper", sw_view_drag_result(kind) ? 'Q' : boolean ? 'B' : 'v', abi), args, dimensions + event + 2);
    } else result = sw_objc_send(p, kind == SW_VIEW_DRAW_DIVIDER ? "NSSplitView" :
                                 kind >= SW_WINDOW_SEND && kind <= SW_WINDOW_FULLSCREEN ? "NSWindow" : "NSView", selector, obj, args + 2, dimensions + event);
    if (sw_view_drag_result(kind)) return sw_option_value(p, sw_named_type(p, "NSDragOperation"), result, line);
    if (boolean) return (SwVal){.type = SW_TYPE_BOOL, .n = 1, .w = {sw_actor_norm(result, 1, true)}};
    return sw_void_value();
}

static SwVal sw_view_bool(SwiftParser *p, uint16_t obj, int hidden, int line) {
    sw_view_isolation(p, line);
    uint16_t raw = sw_objc_send(p, hidden ? "NSView" : "NSButton", hidden ? "isHidden" : "isEnabled", obj, NULL, 0);
    return (SwVal){.type = SW_TYPE_BOOL, .n = 1, .w = {sw_actor_norm(raw, 1, true)}};
}

void sw_controller_set_view(SwiftParser *p, SwVar *self, int line) {
    sw_view_isolation(p, line);
    uint16_t obj = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), sw_read_slot(self->slots[0]), WIRE_NONE, WIRE_NONE, 0);
    SwVal view = sw_convert(p, sw_expr(p, 1), sw_named_type(p, "NSView"), line);
    sw_objc_send(p, "NSViewController", "setView:", obj, view.w, 1);
}

void sw_view_property_set(SwiftParser *p, SwVal v, int property, int line) {
    sw_view_isolation(p, line);
    int type = property == SW_FRAME ? sw_named_type(p, "CGRect") : SW_TYPE_BOOL;
    SwVal value = sw_convert(p, sw_typed_expr(p, type), type, line);
    if (property == SW_FRAME)
        for (int i = 0; i < 4; i++) value.w[i] = sw_double_bits(p, value.w[i], 1);
    uint16_t obj = v.w[0];
    if (sw_is_class(p, v.type)) obj = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), obj, WIRE_NONE, WIRE_NONE, 0);
    sw_objc_send(p, property == SW_ENABLED ? "NSButton" : "NSView", sw_view_setters[property], obj, value.w, value.n);
}

void sw_alert_set(SwiftParser *p, SwVal v, const char *field, int line) {
    sw_view_isolation(p, line);
    const char *selector = !strcmp(field, "messageText") ? "setMessageText:" :
                           !strcmp(field, "informativeText") ? "setInformativeText:" : NULL;
    if (!selector) sw_die(line, "unsupported NSAlert setter '%s'", field);
    SwVal value = sw_convert(p, sw_expr(p, 1), SW_TYPE_STRING, line);
    uint16_t text = sw_nsstring_object(p, value, line);
    sw_objc_send(p, "NSAlert", selector, v.w[0], &text, 1);
    sw_objc_reference(p, text, 0);
}

static SwVal sw_scroller_style(SwiftParser *p, uint16_t obj, int line) {
    sw_view_isolation(p, line);
    uint16_t style = sw_objc_send(p, "NSScroller", "scrollerStyle", obj, NULL, 0);
    return (SwVal){.type = sw_named_type(p, "NSScroller.Style"), .n = 1, .w = {style}};
}

static SwVal sw_view_member(SwiftParser *p, uint16_t obj, int view_type, const char *field, int line) {
    int update = sw_view_update_name(field);
    if (update >= SW_WINDOW_SEND && update <= SW_WINDOW_FULLSCREEN) sw_die(line, "expected NSWindow receiver");
    if (p->types[view_type].ref != 5 && (!strcmp(field, "dividerThickness") || !strcmp(field, "dividerColor") ||
        !strcmp(field, "drawDivider"))) sw_die(line, "divider members require NSSplitView");
    sw_view_isolation(p, line);
    if (!strcmp(field, "dividerThickness")) {
        uint16_t raw = sw_objc_send(p, "NSSplitView", field, obj, NULL, 0);
        return (SwVal){.type = SW_TYPE_DOUBLE, .n = 1, .w = {sw_double_bits(p, raw, 0)}};
    }
    if (!strcmp(field, "dividerColor")) {
        uint16_t color = sw_objc_send(p, "NSSplitView", field, obj, NULL, 0);
        sw_objc_reference(p, color, 1);
        SwVal value = {.type = sw_named_type(p, "NSColor"), .n = 1, .w = {color}};
        sw_owned_result(p, value, line);
        return value;
    }
    if (update)
        return sw_view_update(p, obj, field, 0, line);
    if (!strcmp(field, "bounds") || !strcmp(field, "frame")) {
        return sw_view_rect(p, obj, field, line);
    }
    if (!strcmp(field, "addCursorRect")) {
        sw_expect_sym(p, "(");
        SwVal rect = sw_convert(p, sw_expr(p, 1), sw_named_type(p, "CGRect"), line);
        sw_expect_sym(p, ",");
        sw_foundation_label(p, "cursor");
        int type = sw_named_type(p, "NSCursor");
        SwVal cursor = sw_convert(p, sw_typed_expr(p, type), type, line);
        sw_expect_sym(p, ")");
        uint16_t args[5];
        for (int i = 0; i < 4; i++) args[i] = sw_double_bits(p, rect.w[i], 1);
        args[4] = cursor.w[0];
        sw_objc_send(p, "NSView", "addCursorRect:cursor:", obj, args, 5);
        return sw_void_value();
    }
    if (!strcmp(field, "window")) {
        uint16_t window = sw_objc_send(p, "NSView", field, obj, NULL, 0);
        sw_objc_reference(p, window, 1);
        int type = sw_type_intern(p, SW_T_OPTIONAL, 0, sw_named_type(p, "NSWindow"));
        SwVal result = {.type = type, .n = 2, .w = {sw_compare(CC_NE, window, sw_const(0)), window}};
        sw_owned_result(p, result, line);
        return result;
    }
    if (!strcmp(field, "makeBackingLayer") && p->imports_quartzcore) {
        sw_expect_sym(p, "(");
        sw_expect_sym(p, ")");
        uint16_t pool = sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPush", '@', ""), NULL, 0);
        uint16_t layer = sw_objc_send(p, "NSView", field, obj, NULL, 0);
        sw_objc_reference(p, layer, 1);
        sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPop", 'v', "@"), &pool, 1);
        SwVal result = {.type = sw_named_type(p, "CALayer"), .n = 1, .w = {layer}};
        sw_owned_result(p, result, line);
        return result;
    }
    if (!strcmp(field, "isHidden") || !strcmp(field, "isOpaque") || !strcmp(field, "isFlipped") ||
        !strcmp(field, "acceptsFirstResponder")) {
        uint16_t hidden = sw_objc_send(p, "NSView", field, obj, NULL, 0);
        return (SwVal){.type = SW_TYPE_BOOL, .n = 1, .w = {sw_actor_norm(hidden, 1, true)}};
    }
    if (strcmp(field, "hitTest")) sw_die(line, "unsupported NSView member '%s'", field);
    sw_expect_sym(p, "(");
    SwVal point = sw_convert(p, sw_expr(p, 1), sw_named_type(p, "CGPoint"), line);
    sw_expect_sym(p, ")");
    uint16_t args[] = {sw_double_bits(p, point.w[0], 1), sw_double_bits(p, point.w[1], 1)};
    uint16_t pool = sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPush", '@', ""), NULL, 0);
    uint16_t hit = sw_objc_send(p, "NSView", "hitTest:", obj, args, 2);
    sw_objc_reference(p, hit, 1);
    sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPop", 'v', "@"), &pool, 1);
    int type = sw_type_intern(p, SW_T_OPTIONAL, 0, sw_named_type(p, "NSView"));
    SwVal result = {.type = type, .n = 2, .w = {sw_compare(CC_NE, hit, sw_const(0)), hit}};
    sw_owned_result(p, result, line);
    return result;
}

static SwVal sw_key_event(SwiftParser *p, int line) {
    sw_next(&p->lex);
    sw_expect_sym(p, ".");
    if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "modifierFlags")) {
        sw_next(&p->lex);
        sw_load_framework(p, "/System/Library/Frameworks/AppKit.framework", line);
        uint16_t cls = sw_objc_lookup(p, "objc_getClass", "NSEvent");
        uint16_t raw = sw_objc_send(p, "NSEvent", "modifierFlags", cls, NULL, 0);
        return sw_option_value(p, sw_named_type(p, "NSEventModifierFlags"), raw, line);
    }
    sw_expect_word(p, "keyEvent");
    sw_expect_sym(p, "(");
    sw_foundation_label(p, "with");
    sw_expect_sym(p, ".");
    int down = !strcmp(p->lex.t.text, "keyDown");
    sw_expect_word(p, down ? "keyDown" : "keyUp");
    sw_expect_sym(p, ",");
    sw_foundation_label(p, "location");
    int point = sw_named_type(p, "CGPoint");
    SwVal pos = sw_convert(p, sw_typed_expr(p, point), point, line);
    sw_expect_sym(p, ",");
    sw_foundation_label(p, "modifierFlags");
    int flags_type = sw_named_type(p, "NSEventModifierFlags");
    SwVal flags = sw_typed_expr(p, flags_type);
    sw_expect_sym(p, ",");
    sw_foundation_label(p, "timestamp");
    SwVal time = sw_convert(p, sw_typed_expr(p, SW_TYPE_DOUBLE), SW_TYPE_DOUBLE, line);
    sw_expect_sym(p, ",");
    sw_foundation_label(p, "windowNumber");
    SwVal window = sw_convert(p, sw_expr(p, 1), SW_TYPE_INT, line);
    sw_expect_sym(p, ",");
    sw_foundation_label(p, "context");
    sw_expect_word(p, "nil");
    SwVal chars[2];
    for (int i = 0; i < 2; i++) {
        sw_expect_sym(p, ",");
        sw_foundation_label(p, i ? "charactersIgnoringModifiers" : "characters");
        chars[i] = sw_convert(p, sw_expr(p, 1), SW_TYPE_STRING, line);
    }
    sw_expect_sym(p, ",");
    sw_foundation_label(p, "isARepeat");
    SwVal repeat = sw_convert(p, sw_expr(p, 1), SW_TYPE_BOOL, line);
    sw_expect_sym(p, ",");
    sw_foundation_label(p, "keyCode");
    int type = sw_named_type(p, "UInt16");
    SwVal code = sw_convert(p, sw_typed_expr(p, type), type, line);
    sw_expect_sym(p, ")");
    uint16_t pool = sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPush", '@', ""), NULL, 0);
    sw_load_framework(p, "/System/Library/Frameworks/AppKit.framework", line);
    uint16_t cls = sw_objc_lookup(p, "objc_getClass", "NSEvent");
    uint16_t args[] = {sw_const(down ? 10 : 11), sw_double_bits(p, pos.w[0], 1), sw_double_bits(p, pos.w[1], 1),
                       flags.w[0], sw_double_bits(p, time.w[0], 1), window.w[0], sw_const(0),
                       sw_nsstring_object(p, chars[0], line), sw_nsstring_object(p, chars[1], line), repeat.w[0], code.w[0]};
    uint16_t obj = sw_objc_send(p, "NSEvent", "keyEventWithType:location:modifierFlags:timestamp:windowNumber:context:characters:charactersIgnoringModifiers:isARepeat:keyCode:", cls, args, 11);
    sw_objc_reference(p, obj, 1);
    sw_objc_reference(p, args[7], 0);
    sw_objc_reference(p, args[8], 0);
    sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPop", 'v', "@"), &pool, 1);
    return sw_event_optional(p, obj, line);
}

static SwVal sw_event_member(SwiftParser *p, SwVal v, const char *field, int line) {
    if (!strcmp(field, "magnification")) {
        uint16_t raw = sw_objc_send(p, "NSEvent", field, v.w[0], NULL, 0);
        return (SwVal){.type = SW_TYPE_DOUBLE, .n = 1, .w = {sw_double_bits(p, raw, 0)}};
    }
    if (!strcmp(field, "modifierFlags") || !strcmp(field, "phase")) {
        uint16_t raw = sw_objc_send(p, "NSEvent", field, v.w[0], NULL, 0);
        return sw_option_value(p, sw_named_type(p, !strcmp(field, "phase") ? "NSEventPhase" : "NSEventModifierFlags"), raw, line);
    }
    if (!strcmp(field, "keyCode") || !strcmp(field, "isARepeat")) {
        int key = !strcmp(field, "keyCode");
        uint16_t raw = sw_objc_send(p, "NSEvent", field, v.w[0], NULL, 0);
        return (SwVal){.type = key ? sw_named_type(p, "UInt16") : SW_TYPE_BOOL,
                       .n = 1, .w = {sw_actor_norm(raw, key ? 16 : 1, true)}};
    }
    if (strcmp(field, "characters") && strcmp(field, "charactersIgnoringModifiers"))
        sw_die(line, "unsupported NSEvent member '%s'", field);
    uint16_t pool = sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPush", '@', ""), NULL, 0);
    uint16_t str = sw_objc_send(p, "NSEvent", field, v.w[0], NULL, 0);
    int type = sw_type_intern(p, SW_T_OPTIONAL, 0, SW_TYPE_STRING);
    SwVal result = sw_nsstring_copy(p, str, type, line);
    sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPop", 'v', "@"), &pool, 1);
    return result;
}

static SwVal sw_cursor_factory(SwiftParser *p, int line) {
    sw_expect_sym(p, ".");
    static const struct { const char *member, *selector; } cursors[] = {
        {"arrow", "arrowCursor"},
        {"contextualMenu", "contextualMenuCursor"},
        {"pointingHand", "pointingHandCursor"},
        {"crosshair", "crosshairCursor"},
        {"iBeam", "IBeamCursor"},
        {"iBeamCursorForVerticalLayout", "IBeamCursorForVerticalLayout"},
        {"dragLink", "dragLinkCursor"},
        {"dragCopy", "dragCopyCursor"},
        {"operationNotAllowed", "operationNotAllowedCursor"},
        {"openHand", "openHandCursor"},
        {"closedHand", "closedHandCursor"},
        {"resizeLeftRight", "resizeLeftRightCursor"},
        {"resizeUpDown", "resizeUpDownCursor"},
        {"resizeUp", "resizeUpCursor"},
        {"resizeRight", "resizeRightCursor"},
        {"resizeDown", "resizeDownCursor"},
        {"resizeLeft", "resizeLeftCursor"},
        {"columnResize", "columnResizeCursor"},
        {"rowResize", "rowResizeCursor"},
        {"zoomIn", "zoomInCursor"},
        {"zoomOut", "zoomOutCursor"},
    };
    const char *selector = NULL;
    uint16_t args[2];
    int count = 0;
    if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "frameResize")) {
        selector = "frameResizeCursorFromPosition:inDirections:";
        sw_next(&p->lex);
        sw_expect_sym(p, "(");
        static const char *const positions[] = {NULL, "top", "left", "topLeft", "bottom", NULL, "bottomLeft",
                                                NULL, "right", "topRight", NULL, NULL, "bottomRight"};
        static const char *const directions[] = {NULL, "inward", "outward", "all"};
        for (int i = 0; i < 2; i++) {
            if (i) sw_expect_sym(p, ",");
            sw_foundation_label(p, i ? "directions" : "position");
            sw_expect_sym(p, ".");
            const char *const *names = i ? directions : positions;
            unsigned n = i ? sizeof(directions) / sizeof(*directions) : sizeof(positions) / sizeof(*positions);
            unsigned value = 1;
            while (value < n && (!names[value] || strcmp(names[value], p->lex.t.text))) value++;
            if (value == n || p->lex.t.kind != SW_ID) sw_die(line, "invalid frame resize cursor argument");
            args[count++] = sw_const(value);
            sw_next(&p->lex);
        }
        sw_expect_sym(p, ")");
    } else {
        for (unsigned i = 0; i < sizeof(cursors) / sizeof(*cursors); i++)
            if (!strcmp(p->lex.t.text, cursors[i].member)) selector = cursors[i].selector;
        if (!selector || p->lex.t.kind != SW_ID) sw_die(line, "unsupported NSCursor member '%s'", p->lex.t.text);
        sw_next(&p->lex);
    }
    uint16_t pool = sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPush", '@', ""), NULL, 0);
    sw_load_framework(p, "/System/Library/Frameworks/AppKit.framework", line);
    /* AppKit can return nil for arrowCursor before the application
     * initializes its default cursor. Other cursors work independently. */
    if (!strcmp(selector, "arrowCursor")) {
        uint16_t app = sw_objc_lookup(p, "objc_getClass", "NSApplication");
        sw_objc_send(p, "NSApplication", "sharedApplication", app, NULL, 0);
    }
    uint16_t cls = sw_objc_lookup(p, "objc_getClass", "NSCursor");
    uint16_t obj = sw_objc_send(p, "NSCursor", selector, cls, args, count);
    sw_require_objc(obj, line);
    sw_objc_reference(p, obj, 1);
    sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPop", 'v', "@"), &pool, 1);
    SwVal result = {.type = sw_named_type(p, "NSCursor"), .n = 1, .w = {obj}};
    sw_owned_result(p, result, line);
    return result;
}

static SwVal sw_color_constant(SwiftParser *p, int line) {
    sw_expect_sym(p, ".");
    static const char *const names[] = {"textColor", "textBackgroundColor", "selectedTextColor",
        "selectedTextBackgroundColor", "black", "white", "clear", "red", "green", "blue", "gray"};
    const char *selector = NULL;
    char buffer[48];
    for (unsigned i = 0; i < sizeof(names) / sizeof(*names); i++) {
        if (p->lex.t.kind != SW_ID || strcmp(p->lex.t.text, names[i])) continue;
        snprintf(buffer, sizeof(buffer), "%s%s", names[i], strstr(names[i], "Color") ? "" : "Color");
        selector = buffer;
        break;
    }
    if (!selector) sw_die(line, "unsupported NSColor member '%s'", p->lex.t.text);
    sw_next(&p->lex);
    uint16_t pool = sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPush", '@', ""), NULL, 0);
    sw_load_framework(p, "/System/Library/Frameworks/AppKit.framework", line);
    uint16_t cls = sw_objc_lookup(p, "objc_getClass", "NSColor");
    uint16_t obj = sw_objc_send(p, "NSColor", selector, cls, NULL, 0);
    sw_require_objc(obj, line);
    sw_objc_reference(p, obj, 1);
    sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPop", 'v', "@"), &pool, 1);
    SwVal result = {.type = sw_named_type(p, "NSColor"), .n = 1, .w = {obj}};
    sw_owned_result(p, result, line);
    return result;
}

static SwVal sw_appkit_factory(SwiftParser *p, const char *name, int line) {
    int font = !strcmp(name, "NSFont");
    sw_next(&p->lex);
    if (!font && p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, ".")) return sw_color_constant(p, line);
    if (font && sw_accept_sym(p, "(")) {
        sw_foundation_label(p, "name");
        SwVal family = sw_convert(p, sw_expr(p, 1), SW_TYPE_STRING, line);
        sw_expect_sym(p, ",");
        sw_foundation_label(p, "size");
        SwVal size = sw_convert(p, sw_typed_expr(p, SW_TYPE_DOUBLE), SW_TYPE_DOUBLE, line);
        sw_expect_sym(p, ")");
        uint16_t pool = sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPush", '@', ""), NULL, 0);
        sw_load_framework(p, "/System/Library/Frameworks/AppKit.framework", line);
        uint16_t cls = sw_objc_lookup(p, "objc_getClass", name);
        uint16_t args[] = {sw_nsstring_object(p, family, line), sw_double_bits(p, size.w[0], 1)};
        uint16_t obj = sw_objc_send(p, name, "fontWithName:size:", cls, args, 2);
        sw_objc_reference(p, obj, 1);
        sw_objc_send(p, NULL, "release", args[0], NULL, 0);
        sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPop", 'v', "@"), &pool, 1);
        int type = sw_type_intern(p, SW_T_OPTIONAL, 0, sw_named_type(p, name));
        SwVal result = {.type = type, .n = 2, .w = {sw_compare(CC_NE, obj, sw_const(0)), obj}};
        sw_owned_result(p, result, line);
        return result;
    }
    if (font) {
        sw_expect_sym(p, ".");
        sw_expect_word(p, "systemFont");
    }
    sw_expect_sym(p, "(");
    int gray = !font && !strcmp(p->lex.t.text, "white");
    const char *labels[] = {"srgbRed", "green", "blue", "alpha"};
    const char *selector = font ? "systemFontOfSize:" :
                           gray ? "colorWithWhite:alpha:" : "colorWithSRGBRed:green:blue:alpha:";
    int count = font ? 1 : gray ? 2 : 4;
    uint16_t args[4];
    for (int i = 0; i < count; i++) {
        if (i) sw_expect_sym(p, ",");
        sw_foundation_label(p, font ? "ofSize" : gray ? (i ? "alpha" : "white") : labels[i]);
        SwVal component = sw_convert(p, sw_typed_expr(p, SW_TYPE_DOUBLE), SW_TYPE_DOUBLE, line);
        args[i] = sw_double_bits(p, component.w[0], 1);
    }
    sw_expect_sym(p, ")");
    uint16_t pool = sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPush", '@', ""), NULL, 0);
    sw_load_framework(p, "/System/Library/Frameworks/AppKit.framework", line);
    uint16_t cls = sw_objc_lookup(p, "objc_getClass", name);
    uint16_t obj = sw_objc_send(p, name, selector, cls, args, count);
    sw_require_objc(obj, line);
    sw_objc_reference(p, obj, 1);
    sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPop", 'v', "@"), &pool, 1);
    SwVal result = {.type = sw_named_type(p, name), .n = 1, .w = {obj}};
    sw_owned_result(p, result, line);
    return result;
}

static SwVal sw_appkit_property(SwiftParser *p, SwVal value, const char *field, int line) {
    int font = p->types[value.type].kind == SW_T_NS_FONT;
    if (font && !strcmp(field, "fontName"))
        return sw_foundation_text(p, sw_objc_send(p, NULL, field, value.w[0], NULL, 0), line);
    if (font ? strcmp(field, "pointSize") :
        (strcmp(field, "redComponent") && strcmp(field, "greenComponent") &&
         strcmp(field, "blueComponent") && strcmp(field, "alphaComponent")))
        sw_die(line, "unsupported %s property '%s'", font ? "NSFont" : "NSColor", field);
    uint16_t raw = sw_objc_send(p, NULL, field, value.w[0], NULL, 0);
    return (SwVal){.type = SW_TYPE_DOUBLE, .n = 1, .w = {sw_double_bits(p, raw, 0)}};
}
