/* First-class ECMAScript builtins use the same ABI as compiled closures. */
static CfTsAny *cf_ts_intrinsics;
static CfTsAny *cf_ts_date_proto;
static CfTsAny *cf_ts_new_date(CfTsAny *args);
static CfTsAny *cf_ts_date_method(CfTsAny *name, CfTsAny *self, CfTsAny *args);
static CfTsAny *cf_ts_wrap_buffer(CfTsAny *bytes);
static CfTsAny *cf_ts_dataview_prototype(void);
static CfTsAny *cf_ts_new_view(const CfTsString *op, CfTsAny *args);
static CfTsAny *cf_ts_view_proto, *cf_ts_array_buffer_proto;
static size_t cf_ts_symbol_id;

static double cf_ts_parse_number(CfTsAny *arg, CfTsAny *base, bool integer) {
    CfTsString *text = cf_ts_property_key(arg);
    CfTsString *trimmed = __cf_ts_string_trim(text);
    size_t n;
    char *start = cf_ts_encode_utf8(trimmed, &n), *s = start, *end;
    __cf_ts_string_release(text);
    __cf_ts_string_release(trimmed);
    double value = 0;
    if (integer) {
        double r = __cf_ts_number(base);
        int radix = r >= -2147483648.0 && r <= 2147483647.0 ? (int)r : 0;
        bool negative = *s == '-';
        if (negative || *s == '+') s++;
        if ((!radix || radix == 16) && *s == '0' && (s[1] == 'x' || s[1] == 'X')) {
            s += 2;
            radix = 16;
        }
        if (!radix) radix = 10;
        end = s;
        while (radix >= 2 && radix <= 36 && *end) {
            int c = *end;
            int d = c >= '0' && c <= '9' ? c-'0' : c >= 'A' && c <= 'Z' ? c-'A'+10 :
                    c >= 'a' && c <= 'z' ? c-'a'+10 : 36;
            if (d >= radix) break;
            value = value * radix + d;
            end++;
        }
        if (negative) value = -value;
    } else value = strtod(s, &end);
    bool invalid = end == s;
    free(start);
    return invalid ? 0.0 / 0.0 : value;
}

static CfTsAny *cf_ts_base64(CfTsString *input, bool encode) {
    const char *table = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t length = input->length;
    CfTsString *text = cf_ts_new_string(encode ? 4 * ((length+2)/3) : length);
    unsigned bits = 0, acc = 0, pad = 0;
    size_t used = 0;
    for (size_t i = 0; i < length; i++) {
        unsigned c = input->text[i];
        if (encode) {
            if (c > 255) goto invalid;
            acc = (acc << 8) | c;
            bits += 8;
            while (bits >= 6) {
                bits -= 6;
                text->text[used++] = table[(acc >> bits) & 63];
            }
        } else {
            if (c == 32 || c == 9 || c == 10 || c == 12 || c == 13) continue;
            if (c == '=') { pad++; continue; }
            unsigned j = 0;
            while (j < 64 && table[j] != c) j++;
            if (j == 64 || pad) goto invalid;
            acc = (acc << 6) | j;
            bits += 6;
            if (bits >= 8) {
                bits -= 8;
                text->text[used++] = (acc >> bits) & 255;
            }
        }
    }
    if (encode) {
        if (bits) text->text[used++] = table[(acc << (6-bits)) & 63];
        while (used % 4) text->text[used++] = '=';
    } else if (bits == 6 || (pad && pad*2 != bits)) goto invalid;
    cf_ts_shrink_string(text, used);
    return cf_ts_box_owned_string(text);
invalid:
    __cf_ts_string_release(text);
    return cf_ts_type_error("invalid base64 input");
}

static CfTsAny *cf_ts_symbol(void) {
    /* Internal keys have a private prefix and a monotonically increasing id. */
    CfTsString *key = cf_ts_new_string(10);
    key->text[0] = 0;
    key->text[1] = 'S';
    size_t id = ++cf_ts_symbol_id;
    for (unsigned i = 0; i < 8; i++) key->text[i+2] = (id >> (8*i)) & 255;
    return cf_ts_box_owned_string(key);
}

/* Read the actual well-known key, including on inherited methods. */
static CfTsAny *cf_ts_iterator_method(const CfTsAny *source) {
    if (!cf_ts_intrinsics) return 0;
    CfTsAny *symbol = cf_ts_node_get(cf_ts_intrinsics, "Symbol");
    CfTsAny *key = symbol ? cf_ts_node_get(symbol, "iterator") : 0;
    if (!key || key->tag != CF_TS_STRING) return 0;
    for (const CfTsAny *obj = source; obj && obj->tag == CF_TS_OBJECT; obj = ((TsAggregate *)obj)->prototype) {
        CfTsProperty *field = cf_ts_own_field(obj, key->as.string);
        if (field) return cf_ts_property_value(source, field);
    }
    return 0;
}

static int cf_ts_collection_kind(const CfTsString *op) {
    if (cf_ts_node_equal(op, "Map")) return 0;
    if (cf_ts_node_equal(op, "Set")) return 1;
    if (cf_ts_node_equal(op, "WeakMap")) return 2;
    if (cf_ts_node_equal(op, "WeakSet")) return 3;
    return -1;
}

static CfTsAny *cf_ts_global_call(CfTsAny *name, CfTsAny *self, CfTsAny *args) {
    const CfTsString *op = name->as.string;
    CfTsAny *arg = cf_ts_argument(args, 0), *second = cf_ts_argument(args, 1);
    size_t n = args->as.collection->length;
    if (cf_ts_node_equal(op, "String"))
        return cf_ts_box_owned_string(n ? cf_ts_property_key(arg) : cf_ts_new_string(0));
    if (cf_ts_node_equal(op, "Boolean")) return __cf_ts_any_from_bool(__cf_ts_any_truthy(arg));
    if (cf_ts_node_equal(op, "Symbol")) return cf_ts_symbol();
    if (cf_ts_node_equal(op, "abs") || cf_ts_node_equal(op, "floor")) {
        double x = __cf_ts_number(arg);
        if (cf_ts_node_equal(op, "abs")) x = x < 0 ? -x : x;
        else if (x > -9007199254740992.0 && x < 9007199254740992.0 && x != 0) {
            double truncated = (long long)x;
            x = truncated > x ? truncated - 1 : truncated;
        }
        return __cf_ts_any_from_number(x);
    }
    if (cf_ts_node_equal(op, "isFinite")) {
        double x = __cf_ts_number(arg);
        return __cf_ts_any_from_bool(x >= -1.7976931348623157e308 && x <= 1.7976931348623157e308);
    }
    if (cf_ts_node_equal(op, "isNaN")) {
        double x = __cf_ts_number(arg);
        return __cf_ts_any_from_bool(x != x);
    }
    if (cf_ts_node_equal(op, "parseInt") || cf_ts_node_equal(op, "parseFloat"))
        return __cf_ts_any_from_number(cf_ts_parse_number(arg, second, cf_ts_node_equal(op, "parseInt")));
    if (cf_ts_node_equal(op, "fromCharCode")) {
        CfTsString *text = cf_ts_new_string(n);
        for (size_t i = 0; i < n; i++) {
            double c = __cf_ts_number(cf_ts_at(args, i));
            text->text[i] = c > -9.22e18 && c < 9.22e18 ? (uint16_t)(long long)c : 0;
        }
        return cf_ts_box_owned_string(text);
    }
    if (cf_ts_node_equal(op, "atob") || cf_ts_node_equal(op, "btoa")) {
        CfTsString *text = cf_ts_property_key(arg);
        CfTsAny *value = cf_ts_base64(text, cf_ts_node_equal(op, "btoa"));
        __cf_ts_string_release(text);
        return value;
    }
    if (cf_ts_node_equal(op, "Date")) return cf_ts_new_date(args);
    if (cf_ts_node_equal(op, "Uint8Array") || cf_ts_node_equal(op, "ArrayBuffer") || cf_ts_node_equal(op, "DataView"))
        return cf_ts_new_view(op, args);
    if (cf_ts_node_equal(op, "isView"))
        return __cf_ts_any_from_bool(arg->tag == CF_TS_BUFFER || (arg->tag == CF_TS_OBJECT &&
            cf_ts_view_proto && ((TsAggregate *)arg)->prototype == cf_ts_view_proto));
    if (cf_ts_node_equal(op, "isArray")) return __cf_ts_any_from_bool(arg->tag == CF_TS_ARRAY);
    if (cf_ts_node_equal(op, "Array")) {
        if (n != 1 || arg->tag != CF_TS_NUMBER) return __cf_ts_any_retain(args);
        double length = arg->as.number;
        if (!(length >= 0 && length <= 4294967295.0) || (unsigned)length != length)
            return cf_ts_type_error("invalid array length");
        CfTsAny *out = __cf_ts_any_array();
        for (size_t i = 0; i < (size_t)length; i++) __cf_ts_array_push(out, __cf_ts_any_empty(false));
        return out;
    }
    if (cf_ts_node_equal(op, "hasOwn")) {
        CfTsString *key = cf_ts_property_key(second);
        bool has = cf_ts_own_field(arg, key) != 0;
        if (arg->tag == CF_TS_ARRAY || arg->tag == CF_TS_STRING || arg->tag == CF_TS_BUFFER)
            has = cf_ts_node_equal(key, "length") || cf_ts_core_array_index(key) < cf_ts_array_like_length(arg);
        __cf_ts_string_release(key);
        return __cf_ts_any_from_bool(has);
    }
    if (cf_ts_node_equal(op, "assign")) {
        for (size_t i = 1; i < n; i++) __cf_ts_object_copy(arg, cf_ts_at(args, i));
        return __cf_ts_any_retain(arg);
    }
    if (cf_ts_node_equal(op, "defineProperty")) return __cf_ts_define(arg, second, cf_ts_argument(args, 2));
    if (cf_ts_node_equal(op, "create")) return __cf_ts_create(arg, second);
    if (cf_ts_node_equal(op, "getOwnPropertyDescriptor")) return __cf_ts_descriptor(arg, second);
    if (cf_ts_node_equal(op, "ownKeys") || cf_ts_node_equal(op, "getOwnPropertyNames")) {
        CfTsAny *out = __cf_ts_object_items(arg, 4);
        if (out && (arg->tag == CF_TS_ARRAY || arg->tag == CF_TS_STRING))
            cf_ts_push_owned(out, cf_ts_box_owned_string(cf_ts_node_text("length")));
        return out;
    }
    if (cf_ts_node_equal(op, "error") || cf_ts_node_equal(op, "log")) {
        CfTsString *space = cf_ts_node_text(" ");
        CfTsString *text = __cf_ts_array_join(args, space);
        __cf_ts_string_release(space);
        if (cf_ts_node_equal(op, "error")) __cf_ts_console_error(text);
        else __cf_ts_string_log(text);
        __cf_ts_string_release(text);
        return __cf_ts_any_empty(false);
    }
    if (cf_ts_node_equal(op, "toString")) {
        const char *kind = self->tag == CF_TS_ARRAY ? "[object Array]" :
            self->tag == CF_TS_OBJECT && ((TsAggregate *)self)->callback ? "[object Function]" :
            self->tag == CF_TS_STRING ? "[object String]" : self->tag == CF_TS_NUMBER ? "[object Number]" :
            self->tag == CF_TS_BOOLEAN ? "[object Boolean]" : "[object Object]";
        return cf_ts_box_owned_string(cf_ts_node_text(kind));
    }
    int kind = cf_ts_collection_kind(op);
    if (kind >= 0 && self->tag == CF_TS_OBJECT) return __cf_ts_collection(kind, arg);
    return cf_ts_type_error("invalid builtin call");
}

CfTsAny *__cf_ts_intrinsic(CfTsString *name) {
    if (!cf_ts_intrinsics) cf_ts_intrinsics = __cf_ts_any_object();
    CfTsProperty *field = cf_ts_own_field(cf_ts_intrinsics, name);
    if (field) return cf_ts_slot_own(field);
    CfTsAny *key = __cf_ts_any_from_string(name);
    CfTsAny *fn = __cf_ts_closure(cf_ts_global_call, key);
    cf_ts_hidden_field(fn, "name", key);
    int kind = cf_ts_collection_kind(name);
    if (kind >= 0) {
        cf_ts_hidden_field(fn, "prototype", cf_ts_collection_proto(kind));
    } else if (cf_ts_node_equal(name, "Date")) {
        cf_ts_date_proto = __cf_ts_any_object();
        cf_ts_builtin_method(cf_ts_date_proto, "getTime", cf_ts_date_method);
        cf_ts_builtin_method(cf_ts_date_proto, "valueOf", cf_ts_date_method);
        cf_ts_builtin_method(cf_ts_date_proto, "toISOString", cf_ts_date_method);
        cf_ts_hidden_field(fn, "prototype", cf_ts_date_proto);
        cf_ts_builtin_method(fn, "now", cf_ts_date_method);
    } else if (cf_ts_node_equal(name, "DataView")) {
        cf_ts_hidden_field(fn, "prototype", cf_ts_dataview_prototype());
    } else if (cf_ts_node_equal(name, "ArrayBuffer")) {
        if (!cf_ts_array_buffer_proto) cf_ts_array_buffer_proto = __cf_ts_any_object();
        cf_ts_hidden_field(fn, "prototype", __cf_ts_any_retain(cf_ts_array_buffer_proto));
        cf_ts_builtin_method(fn, "isView", cf_ts_global_call);
    } else if (cf_ts_node_equal(name, "Array")) {
        cf_ts_hidden_field(fn, "prototype", __cf_ts_array_prototype());
        cf_ts_builtin_method(fn, "isArray", cf_ts_global_call);
    } else if (cf_ts_node_equal(name, "Symbol")) {
        cf_ts_hidden_field(fn, "iterator", cf_ts_symbol());
        cf_ts_hidden_field(fn, "toStringTag", cf_ts_symbol());
    } else if (cf_ts_node_equal(name, "String")) {
        cf_ts_builtin_method(fn, "fromCharCode", cf_ts_global_call);
    } else if (cf_ts_node_equal(name, "Function")) {
        CfTsAny *proto = __cf_ts_any_object();
        cf_ts_builtin_method(proto, "toString", cf_ts_global_call);
        cf_ts_hidden_field(fn, "prototype", proto);
    } else if (cf_ts_node_equal(name, "Reflect")) {
        cf_ts_builtin_method(fn, "ownKeys", cf_ts_global_call);
    }
    cf_ts_object_put(cf_ts_intrinsics, name, fn);
    return fn;
}

CfTsAny *__cf_ts_unbound(CfTsString *name) {
    CfTsAny *error = cf_ts_named_error("ReferenceError");
    cf_ts_node_field(error, "message", __cf_ts_any_from_string(name));
    __cf_ts_raise(error, false);
    return 0;
}
