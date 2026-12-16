static size_t cf_ts_text_boundary(CfTsAny *arg, size_t fallback, size_t length) {
    if (arg->tag == CF_TS_UNDEFINED) return fallback;
    double pos = __cf_ts_number(arg);
    if (!(pos > 0)) return 0;
    return pos >= length ? length : (size_t)pos;
}

static CfTsAny *cf_ts_concat_list(CfTsAny *first, CfTsAny *args) {
    CfTsAny *out = __cf_ts_any_array();
    __cf_ts_array_extend(out, first);
    for (size_t i = 0; i < args->as.collection->length; i++) {
        CfTsAny *item = cf_ts_at(args, i);
        if (item->tag == CF_TS_ARRAY) __cf_ts_array_extend(out, item);
        else __cf_ts_array_push(out, item);
    }
    return out;
}

CfTsString *__cf_ts_string_repeat(CfTsString *s, double count) {
    /* Check before conversion to size_t. Keep output under 2^29 code units. */
    if (count <= -1 || count > 1.7976931348623157e308 ||
        (s->length && count >= (double)(0x1fffffff / s->length) + 1)) {
        if (!cf_ts_guard_depth) cf_ts_core_error("invalid repeat count");
        __cf_ts_raise(cf_ts_native_error("RangeError", "invalid repeat count"), false);
        return 0;
    }
    if (!(count >= 1) || !s->length) return cf_ts_new_string(0);
    size_t n = s->length, length = n * (size_t)count;
    if (length == n) return __cf_ts_string_retain(s);
    CfTsString *out = cf_ts_new_string(length);
    memcpy(out->text, s->text, n * sizeof(uint16_t));
    while (n < length) {
        size_t chunk = n < length - n ? n : length - n;
        memcpy(out->text + n, out->text, chunk * sizeof(uint16_t));
        n += chunk;
    }
    return out;
}

CfTsAny *__cf_ts_text_method(CfTsAny *self, CfTsString *op, CfTsAny *args) {
    CfTsAny *arg = cf_ts_argument(args, 0), *end = cf_ts_argument(args, 1);
    bool concat = cf_ts_node_equal(op, "concat");
    bool last = cf_ts_node_equal(op, "lastIndexOf");
    if (self->tag == CF_TS_ARRAY) {
        if (concat) return cf_ts_concat_list(self, args);
        if (last) {
            size_t n = self->as.collection->length;
            double offset = args->as.collection->length < 2 ? n : __cf_ts_number(end);
            if (offset <= -1) offset += n;
            if (!(offset >= 0)) return __cf_ts_any_from_number(-1);
            if (offset < n) n = (size_t)offset + 1;
            while (n) {
                n--;
                if (__cf_ts_any_equal(arg, cf_ts_at(self, n))) return __cf_ts_any_from_number(n);
            }
            return __cf_ts_any_from_number(-1);
        }
    }
    if (self->tag != CF_TS_STRING) return cf_ts_type_error("expected a string receiver");
    if (cf_ts_node_equal(op, "repeat")) {
        CfTsString *text = __cf_ts_string_repeat(self->as.string, __cf_ts_number(arg));
        return text ? cf_ts_box_owned_string(text) : 0;
    }
    const CfTsString *s = self->as.string;
    size_t n = s->length;
    if (concat) {
        size_t count = args->as.collection->length + 1;
        CfTsStringPart *parts = calloc(count, sizeof(CfTsStringPart));
        if (!parts) abort();
        for (size_t i = 0; i < count; i++) {
            parts[i].kind = CF_TS_PART_ANY;
            parts[i].value.any = i ? cf_ts_at(args, i-1) : self;
        }
        CfTsString *out = __cf_ts_join_parts(parts, count);
        free(parts);
        return cf_ts_box_owned_string(out);
    }
    if (last || cf_ts_node_equal(op, "startsWith") || cf_ts_node_equal(op, "endsWith")) {
        bool suffix = cf_ts_node_equal(op, "endsWith");
        CfTsString *needle = cf_ts_property_key(arg);
        size_t len = needle->length;
        size_t pos = cf_ts_text_boundary(end, last || suffix ? n : 0, n);
        if (suffix) pos = pos < len ? n+1 : pos-len;
        if (last && len <= n && pos > n-len) pos = n-len;
        bool found = false;
        if (len <= n && pos <= n-len) {
            for (;;) {
                if (!memcmp(s->text + pos, needle->text, len * sizeof(uint16_t))) { found = true; break; }
                if (!last || !pos) break;
                pos--;
            }
        }
        __cf_ts_string_release(needle);
        if (last) return __cf_ts_any_from_number(found ? (double)pos : -1.0);
        return __cf_ts_any_from_bool(found);
    }
    size_t a = cf_ts_text_boundary(arg, 0, n);
    if (cf_ts_node_equal(op, "charAt") || cf_ts_node_equal(op, "charCodeAt")) {
        bool valid = a < n && !(arg->tag != CF_TS_UNDEFINED && __cf_ts_number(arg) <= -1);
        if (cf_ts_node_equal(op, "charAt"))
            return cf_ts_box_owned_string(cf_ts_node_slice(s, a, valid ? a+1 : a));
        if (valid) return __cf_ts_any_from_number(s->text[a]);
        return __cf_ts_any_from_number(__cf_ts_number(__cf_ts_any_empty(false)));
    }
    size_t b = cf_ts_text_boundary(end, n, n);
    if (cf_ts_node_equal(op, "substr")) {
        if (arg->tag != CF_TS_UNDEFINED && __cf_ts_number(arg) < 0)
            a = cf_ts_slice_index(__cf_ts_number(arg), n);
        b = b > n-a ? n : a+b;
    } else if (a > b) {
        size_t t = a;
        a = b;
        b = t;
    }
    return cf_ts_box_owned_string(cf_ts_node_slice(s, a, b));
}
