#include "vala.h"
#include <ctype.h>
#include <stdlib.h>

static bool boolean(VParser *p) {
    if (vala_take_word(p, CF_STR_LIT("true"))) return true;
    if (vala_take_word(p, CF_STR_LIT("false"))) return false;
    cf_die(vala_line(p), "Vala: expected a boolean attribute value");
}

static double position(VParser *p) {
    bool negative = vala_take(p, '-');
    VToken token = vala_peek(p);
    if (!vala_take(p, V_REAL) && !vala_take(p, V_INT))
        cf_die(token.line, "Vala: expected a numeric ABI position");
    char *end;
    double value = strtod(token.text.ptr, &end);
    if (end != token.text.ptr + token.text.len)
        cf_die(token.line, "Vala: invalid ABI position");
    return negative ? -value : value;
}

static void signal_option(VParser *p, VAttributes *attr, CfStr key) {
    if (cf_str_eq(key, CF_STR_LIT("detailed"))) attr->signal_detailed = boolean(p);
    else if (cf_str_eq(key, CF_STR_LIT("action"))) attr->signal_action = boolean(p);
    else if (cf_str_eq(key, CF_STR_LIT("no_recurse"))) attr->signal_no_recurse = boolean(p);
    else if (cf_str_eq(key, CF_STR_LIT("no_hooks"))) attr->signal_no_hooks = boolean(p);
    else if (cf_str_eq(key, CF_STR_LIT("run"))) {
        CfStr run = vala_peek(p).text;
        vala_expect(p, V_TEXT, "quoted signal run phase");
        if (cf_str_eq(run, CF_STR_LIT("first"))) attr->signal_run = V_SIGNAL_FIRST;
        else if (cf_str_eq(run, CF_STR_LIT("last"))) attr->signal_run = V_SIGNAL_LAST;
        else if (cf_str_eq(run, CF_STR_LIT("cleanup"))) attr->signal_run = V_SIGNAL_CLEANUP;
        else cf_die(vala_line(p), "Vala: unsupported signal phase '%.*s'", CF_STR_FMT(run));
    } else {
        cf_die(vala_line(p), "Vala: unsupported Signal option '%.*s'", CF_STR_FMT(key));
    }
}

static void ccode_option(VParser *p, VAttributes *attr, CfStr key) {
    CfStr *text = NULL;
    if (cf_str_eq(key, CF_STR_LIT("cname"))) text = &attr->cname;
    else if (cf_str_eq(key, CF_STR_LIT("finish_name"))) text = &attr->finish_name;
    else if (cf_str_eq(key, CF_STR_LIT("cprefix"))) text = &attr->cprefix;
    else if (cf_str_eq(key, CF_STR_LIT("lower_case_cprefix"))) text = &attr->lower_case_cprefix;
    else if (p->binding_source && cf_str_eq(key, CF_STR_LIT("lower_case_csuffix"))) text = &attr->lower_case_csuffix;
    else if (p->binding_source && cf_str_eq(key, CF_STR_LIT("type_id"))) text = &attr->type_id;
    else if (cf_str_eq(key, CF_STR_LIT("cheader_filename"))) text = &attr->c_header;
    else if (p->binding_source && cf_str_eq(key, CF_STR_LIT("type_cname"))) text = &attr->c_class;
    else if (p->binding_source && cf_str_eq(key, CF_STR_LIT("vfunc_name"))) text = &attr->vfunc_name;
    else if (cf_str_eq(key, CF_STR_LIT("quark_function"))) text = &attr->quark_function;
    else if (cf_str_eq(key, CF_STR_LIT("ref_function"))) text = &attr->ref_function;
    else if (cf_str_eq(key, CF_STR_LIT("unref_function"))) text = &attr->unref_function;
    else if (cf_str_eq(key, CF_STR_LIT("ref_sink_function"))) text = &attr->ref_sink_function;
    else if (cf_str_eq(key, CF_STR_LIT("dup_function")) ||
             (p->binding_source && cf_str_eq(key, CF_STR_LIT("copy_function")))) text = &attr->dup_function;
    else if (cf_str_eq(key, CF_STR_LIT("free_function"))) text = &attr->free_function;
    if (text) {
        *text = vala_peek(p).text;
        if (!vala_take(p, V_VERBATIM)) vala_expect(p, V_TEXT, "quoted CCode attribute value");
    } else if (cf_str_eq(key, CF_STR_LIT("array_length"))) {
        attr->no_length = !boolean(p);
    } else if (cf_str_eq(key, CF_STR_LIT("array_null_terminated"))) {
        attr->null_terminated = boolean(p);
    } else if (cf_str_eq(key, CF_STR_LIT("ref_function_void"))) {
        attr->ref_function_void = boolean(p);
    } else if (cf_str_eq(key, CF_STR_LIT("has_target"))) {
        attr->no_target = !boolean(p);
    } else if (cf_str_eq(key, CF_STR_LIT("has_type_id"))) {
        attr->no_type_id = !boolean(p);
    } else if (cf_str_eq(key, CF_STR_LIT("array_length_pos"))) {
        attr->length_pos = position(p);
        attr->length_pos_set = true;
    } else if (cf_str_eq(key, CF_STR_LIT("type"))) {
        attr->native_closure = cf_str_eq(vala_peek(p).text, CF_STR_LIT("GClosure*"));
        vala_expect(p, V_TEXT, "quoted C ABI type");
    } else if (cf_str_eq(key, CF_STR_LIT("sentinel"))) {
        VToken sentinel = vala_peek(p);
        vala_expect(p, V_TEXT, "quoted variadic sentinel");
        attr->sentinel_set = true;
        if (cf_str_eq(sentinel.text, CF_STR_LIT("NULL"))) {
            attr->sentinel = V_SENTINEL_NULL;
        } else if (sentinel.text.len) {
            char *end;
            long long value = strtoll(sentinel.text.ptr, &end, 0);
            if (end != sentinel.text.ptr + sentinel.text.len || value < INT32_MIN || value > INT32_MAX)
                cf_die(sentinel.line, "Vala: unsupported variadic sentinel");
            attr->sentinel = V_SENTINEL_INT;
            attr->sentinel_value = (int32_t)value;
        }
    } else if (cf_str_eq(key, CF_STR_LIT("error_pos"))) {
        attr->error_pos = position(p);
        attr->error_pos_set = true;
    } else if (cf_str_eq(key, CF_STR_LIT("pos"))) {
        attr->position = position(p);
        attr->position_set = true;
    } else if (cf_str_eq(key, CF_STR_LIT("instance_pos"))) {
        attr->instance_pos = position(p);
        attr->instance_pos_set = true;
        attr->receiver_last = attr->instance_pos < 0;
    } else if (cf_str_eq(key, CF_STR_LIT("delegate_target_pos"))) {
        attr->delegate_target_pos = position(p);
        attr->delegate_target_pos_set = true;
    } else if (cf_str_eq(key, CF_STR_LIT("destroy_notify_pos"))) {
        attr->destroy_notify_pos = position(p);
        attr->destroy_notify_pos_set = true;
    } else if (cf_str_eq(key, CF_STR_LIT("scope"))) {
        CfStr scope = vala_peek(p).text;
        vala_expect(p, V_TEXT, "quoted callback scope");
        if (cf_str_eq(scope, CF_STR_LIT("call"))) attr->scope = V_CALLBACK_CALL;
        else if (cf_str_eq(scope, CF_STR_LIT("async"))) attr->scope = V_CALLBACK_ONCE;
        else if (cf_str_eq(scope, CF_STR_LIT("notified"))) attr->scope = V_CALLBACK_NOTIFIED;
        else cf_die(vala_line(p), "Vala: unsupported callback scope '%.*s'", CF_STR_FMT(scope));
        attr->scope_set = true;
    } else if (cf_str_eq(key, CF_STR_LIT("notify"))) {
        attr->no_notify = !boolean(p);
    } else if (cf_str_eq(key, CF_STR_LIT("returns_floating_reference"))) {
        attr->floating_result = boolean(p);
    } else if (cf_str_eq(key, CF_STR_LIT("array_length_type"))) {
        attr->array_length_type = vala_peek(p).text;
        vala_expect(p, V_TEXT, "quoted array length type");
    } else {
        static const char *const metadata[] = {
            "gir_namespace", "gir_version", "type", "array_length_cname", "const_cname", "type_signature",
            "get_value_function", "set_value_function", "take_value_function", "param_spec_function",
            "marshaller_type_name", "has_construct_function", "has_new_function", "feature_test_macro", "destroy_function", "lvalue_access",
        };
        if (p->binding_source) for (size_t i = 0; i < sizeof(metadata) / sizeof(*metadata); i++) {
            if (!cf_str_eq(key, cf_str_cstr(metadata[i]))) continue;
            if (vala_take(p, V_TEXT) || vala_take_word(p, CF_STR_LIT("true")) ||
                vala_take_word(p, CF_STR_LIT("false"))) return;
            cf_die(vala_line(p), "Vala: expected binding metadata value");
        }
        cf_die(vala_line(p), "Vala: unsupported CCode option '%.*s'", CF_STR_FMT(key));
    }
}

static void read_attribute(VParser *p, VAttributes *attr) {
    CfStr name = vala_name(p);
    if (cf_str_eq(name, CF_STR_LIT("GenericAccessors"))) {
        if (vala_take(p, '(')) vala_expect(p, ')', "')' after GenericAccessors");
        attr->generic_accessors = true;
        return;
    }
    bool compact = cf_str_eq(name, CF_STR_LIT("Compact"));
    bool flags = cf_str_eq(name, CF_STR_LIT("Flags"));
    bool signal = cf_str_eq(name, CF_STR_LIT("Signal"));
    enum VFormatAttribute format = V_FORMAT_NONE;
    if (cf_str_eq(name, CF_STR_LIT("PrintfFormat"))) format = V_FORMAT_PRINTF;
    if (cf_str_eq(name, CF_STR_LIT("ScanfFormat"))) format = V_FORMAT_SCANF;
    if (format) attr->format = format;
    if (cf_str_eq(name, CF_STR_LIT("SimpleType"))) {
        attr->simple_type = true;
        if (vala_take(p, '(')) vala_expect(p, ')', "')' after SimpleType");
        return;
    }
    if (format || (p->binding_source && (cf_str_eq(name, CF_STR_LIT("Version")) ||
                              cf_str_eq(name, CF_STR_LIT("GIR")) ||
                              cf_str_eq(name, CF_STR_LIT("Diagnostics")) ||
                              cf_str_eq(name, CF_STR_LIT("NoReturn")) ||
                              cf_str_eq(name, CF_STR_LIT("Deprecated")) ||
                              cf_str_eq(name, CF_STR_LIT("HasEmitter")) ||
                              cf_str_eq(name, CF_STR_LIT("ConcreteAccessor")) ||
                              cf_str_eq(name, CF_STR_LIT("FormatArg")) ||
                              cf_str_eq(name, CF_STR_LIT("Immutable")) ||
                              cf_str_eq(name, CF_STR_LIT("IntegerType"))))) {
        if (!vala_take(p, '(')) return;
        p->pos = p->unit->tokens[p->pos - 1].group_end;
        if (!vala_take(p, ')')) cf_die(vala_line(p), "Vala: unterminated binding attribute");
        return;
    }
    if (p->binding_source && cf_str_eq(name, CF_STR_LIT("NoWrapper"))) {
        if (vala_take(p, '(')) vala_expect(p, ')', "')' after NoWrapper");
        attr->no_wrapper = true;
        return;
    }
    if (p->binding_source && cf_str_eq(name, CF_STR_LIT("NoAccessorMethod"))) {
        if (vala_take(p, '(')) vala_expect(p, ')', "')' after NoAccessorMethod");
        attr->no_accessor_method = true;
        return;
    }
    if (cf_str_eq(name, CF_STR_LIT("DBus"))) {
        vala_expect(p, '(', "'(' after DBus");
        if (!vala_take_word(p, CF_STR_LIT("name"))) cf_die(vala_line(p), "Vala: expected a D-Bus name");
        vala_expect(p, '=', "'=' after D-Bus name");
        attr->dbus_name = vala_peek(p).text;
        vala_expect(p, V_TEXT, "quoted D-Bus name");
        vala_expect(p, ')', "')' after D-Bus name");
        return;
    }
    bool modifies_receiver = cf_str_eq(name, CF_STR_LIT("ReturnsModifiedPointer"));
    bool destroys_receiver = cf_str_eq(name, CF_STR_LIT("DestroysInstance"));
    if (modifies_receiver || destroys_receiver) {
        if (vala_take(p, '(')) vala_expect(p, ')', "')' after ownership attribute");
        attr->modifies_receiver |= modifies_receiver;
        attr->destroys_receiver |= destroys_receiver;
        return;
    }
    if (!compact && !flags && !signal && !cf_str_eq(name, CF_STR_LIT("CCode")))
        cf_die(vala_line(p), "Vala: unsupported attribute '%.*s'", CF_STR_FMT(name));
    attr->compact |= compact;
    attr->flags |= flags;
    if (vala_take(p, '(') && !vala_take(p, ')')) {
        do {
            CfStr key = vala_name(p);
            vala_expect(p, '=', "'=' in attribute");
            if (signal) signal_option(p, attr, key);
            else if (!compact && !flags) ccode_option(p, attr, key);
            else if (compact && cf_str_eq(key, CF_STR_LIT("opaque"))) attr->opaque = boolean(p);
            else cf_die(vala_line(p), "Vala: unsupported Compact option '%.*s'", CF_STR_FMT(key));
        } while (vala_take(p, ','));
        vala_expect(p, ')', "')' after attribute options");
    }
}

VAttributes vala_attributes(VParser *p) {
    VAttributes attr = {0};
    while (vala_take(p, '[')) {
        do {
            read_attribute(p, &attr);
        } while (vala_take(p, ','));
        vala_expect(p, ']', "']' after attribute");
    }
    return attr;
}

void vala_symbol(VParser *p, char *out, CfStr symbol) {
    if (!symbol.len || symbol.len >= CF_IDENT_SIZE)
        cf_die(vala_line(p), "Vala: invalid native symbol length");
    for (size_t i = 0; i < symbol.len; i++) {
        unsigned char c = symbol.ptr[i];
        if (c != '_' && !(c >= 'A' && c <= 'Z') && !(c >= 'a' && c <= 'z') &&
            !(i && c >= '0' && c <= '9'))
            cf_die(vala_line(p), "Vala: invalid native symbol '%.*s'", CF_STR_FMT(symbol));
    }
    cf_str_terminate(out, symbol);
}

size_t vala_native_words(VParser *p, char *out, size_t used, size_t capacity, CfStr name) {
    for (size_t i = 0; i < name.len; i++) {
        unsigned char c = name.ptr[i], previous = i ? name.ptr[i - 1] : 0;
        bool split = i && isupper(c) && (islower(previous) ||
            (isupper(previous) && i + 1 < name.len && islower((unsigned char)name.ptr[i + 1])));
        if (used + split >= capacity) cf_die(vala_line(p), "Vala: native symbol is too long");
        if (split) out[used++] = '_';
        out[used++] = c == '.' ? '_' : (char)tolower(c);
    }
    return used;
}
