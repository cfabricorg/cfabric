/* ICU operates directly on the same UTF-16 offsets as JS. Resolve the host
 * symbols when the program actually constructs a regexp, never at build time. */
void *dlopen(const char *file, int flags);
void *dlsym(void *handle, const char *name);
typedef void *(*TsReOpen)(const uint16_t *, int, unsigned, void *, int *);
typedef void (*TsReClose)(void *);
typedef void (*TsReText)(void *, const uint16_t *, int, int *);
typedef signed char (*TsReFind)(void *, int, int *);
typedef int (*TsReIndex)(void *, int, int *);
typedef int (*TsReCount)(void *, int *);
static TsReOpen ts_re_open;
static TsReClose ts_re_close;
static TsReText ts_re_text;
static TsReFind ts_re_find;
static TsReIndex ts_re_start, ts_re_end;
static TsReCount ts_re_count;
static void *ts_re_icu;
static int ts_re_version;

static void *cf_ts_regex_symbol(const char *name) {
    if (!ts_re_version) return dlsym(ts_re_icu, name);
    char symbol[64];
    snprintf(symbol, sizeof(symbol), "%s_%d", name, ts_re_version);
    return dlsym(ts_re_icu, symbol);
}

static void cf_ts_regex_init(void) {
    if (ts_re_open) return;
    ts_re_icu = dlopen("/usr/lib/libicucore.A.dylib", 1);
    if (!ts_re_icu) ts_re_icu = dlopen("libicui18n.so", 1);
    for (int i = 99; !ts_re_icu && i >= 60; i--) {
        char file[48];
        snprintf(file, sizeof(file), "libicui18n.so.%d", i);
        ts_re_icu = dlopen(file, 1);
    }
    if (!ts_re_icu) cf_ts_core_error("regular expressions require system ICU");
    ts_re_open = (TsReOpen)cf_ts_regex_symbol("uregex_open");
    for (int i = 99; !ts_re_open && i >= 60; i--) {
        ts_re_version = i;
        ts_re_open = (TsReOpen)cf_ts_regex_symbol("uregex_open");
    }
    ts_re_close = (TsReClose)cf_ts_regex_symbol("uregex_close");
    ts_re_text = (TsReText)cf_ts_regex_symbol("uregex_setText");
    ts_re_find = (TsReFind)cf_ts_regex_symbol("uregex_find");
    ts_re_start = (TsReIndex)cf_ts_regex_symbol("uregex_start");
    ts_re_end = (TsReIndex)cf_ts_regex_symbol("uregex_end");
    ts_re_count = (TsReCount)cf_ts_regex_symbol("uregex_groupCount");
    if (!ts_re_open || !ts_re_close || !ts_re_text || !ts_re_find || !ts_re_start || !ts_re_end || !ts_re_count)
        cf_ts_core_error("incomplete ICU regex library");
}

static void *cf_ts_regex_open(const CfTsString *pattern, unsigned flags) {
    cf_ts_regex_init();
    CfTsString *text = pattern->length ? cf_ts_node_slice(pattern, 0, pattern->length) : cf_ts_node_text("(?:)");
    for (size_t i = 0; !(flags & 128) && i+1 < text->length; i++) {
        if (text->text[i] != '\\') continue;
        i++;
        if (text->text[i] == 'u' && i+1 < text->length && text->text[i+1] == '{') text->text[i] = 'x';
    }
    int status = 0;
    void *re = ts_re_open(text->text, text->length, (flags & 42) | ((flags & 128) && pattern->length ? 16 : 0), 0, &status);
    __cf_ts_string_release(text);
    return re;
}

static CfTsAny *cf_ts_regex_error(const char *message) {
    if (!cf_ts_guard_depth) cf_ts_core_error(message);
    CfTsAny *error = cf_ts_native_error("SyntaxError", message);
    __cf_ts_raise(error, false);
    return 0;
}

static unsigned cf_ts_regex_flags(CfTsAny *re) {
    return re->tag == CF_TS_OBJECT ? ((TsAggregate *)re)->collection.regexp : 0;
}

static CfTsAny *cf_ts_regex_create(CfTsString *source, CfTsString *flags, CfTsRegExp *program) {
    unsigned bits = 1;
    for (size_t i = 0; i < flags->length; i++) {
        unsigned c = flags->text[i];
        unsigned flag = c == 'i' ? 2 : c == 'g' ? 4 : c == 'm' ? 8 : c == 'u' ? 16 :
                        c == 's' ? 32 : c == 'y' ? 64 : 0;
        if (!flag || (bits & flag)) return cf_ts_regex_error("invalid regular expression flags");
        bits |= flag;
    }
    if (!program) {
        void *re = cf_ts_regex_open(source, bits);
        if (!re) return cf_ts_regex_error("invalid regular expression");
        ts_re_close(re);
    }
    CfTsAny *out = __cf_ts_any_object();
    ((TsAggregate *)out)->collection.regexp = bits;
    if (program) ((TsAggregate *)out)->events = &program->box;
    cf_ts_hidden_field(out, "source", source->length ? __cf_ts_any_from_string(source) :
                       cf_ts_box_owned_string(cf_ts_node_text("(?:)")));
    cf_ts_hidden_field(out, "flags", __cf_ts_any_from_string(flags));
    cf_ts_hidden_field(out, "lastIndex", __cf_ts_any_from_number(0));
    cf_ts_hidden_field(out, "global", __cf_ts_any_from_bool((bits & 4) != 0));
    cf_ts_hidden_field(out, "ignoreCase", __cf_ts_any_from_bool((bits & 2) != 0));
    cf_ts_hidden_field(out, "multiline", __cf_ts_any_from_bool((bits & 8) != 0));
    cf_ts_hidden_field(out, "unicode", __cf_ts_any_from_bool((bits & 16) != 0));
    cf_ts_hidden_field(out, "sticky", __cf_ts_any_from_bool((bits & 64) != 0));
    cf_ts_hidden_field(out, "dotAll", __cf_ts_any_from_bool((bits & 32) != 0));
    return out;
}

CfTsAny *__cf_ts_regexp(CfTsString *source, CfTsString *flags) {
    return cf_ts_regex_create(source, flags, 0);
}

CfTsAny *__cf_ts_regexp_compiled(CfTsRegExp *program, CfTsString *flags) {
    return cf_ts_regex_create((CfTsString *)(program + 1), flags, program);
}

static CfTsAny *cf_ts_argument(CfTsAny *args, size_t i) {
    return i < args->as.collection->length ? cf_ts_at(args, i) : __cf_ts_any_empty(false);
}

CfTsAny *__cf_ts_regexp_new(CfTsAny *args) {
    CfTsAny *pattern = cf_ts_argument(args, 0);
    CfTsAny *flags = cf_ts_argument(args, 1);
    if (cf_ts_regex_flags(pattern)) {
        if (flags->tag == CF_TS_UNDEFINED) flags = cf_ts_node_get(pattern, "flags");
        pattern = cf_ts_node_get(pattern, "source");
    }
    CfTsString *s = pattern->tag == CF_TS_UNDEFINED ? cf_ts_new_string(0) : cf_ts_property_key(pattern);
    CfTsString *f = flags->tag == CF_TS_UNDEFINED ? cf_ts_new_string(0) : cf_ts_property_key(flags);
    CfTsAny *result = __cf_ts_regexp(s, f);
    __cf_ts_string_release(s);
    __cf_ts_string_release(f);
    return result;
}

static CfTsAny *cf_ts_regex_ctor(CfTsAny *context, CfTsAny *self, CfTsAny *args) {
    return __cf_ts_regexp_new(args);
}

CfTsAny *__cf_ts_regexp_constructor(void) {
    return __cf_ts_closure(cf_ts_regex_ctor, __cf_ts_any_empty(false));
}

static bool cf_ts_regex_find(void *re, const CfTsString *text, int from, unsigned flags, int *a, int *b) {
    if (from < 0 || from > text->length) return false;
    int status = 0;
    if (!ts_re_find(re, from, &status) || status > 0) return false;
    *a = ts_re_start(re, 0, &status);
    *b = ts_re_end(re, 0, &status);
    return status <= 0 && (!(flags & 64) || *a == from);
}

/* The byte DFA is exact on ASCII. Restart at zero with ICU if a live
 * transition would need Unicode semantics, preserving UTF-16 offsets. */
bool __cf_ts_regexp_test(const CfTsString *text, const CfTsRegExp *program) {
    const CfTsString *source = (const CfTsString *)(program + 1);
    if (!program->width) {
        if (!program->anchored && !program->end) return __cf_ts_string_includes(text, source);
        size_t n = source->length - program->anchored - program->end;
        if (n > text->length || (program->anchored && program->end && n != text->length)) return false;
        size_t pos = program->anchored ? 0 : text->length - n;
        return !memcmp(text->text + pos, source->text + program->anchored, n * sizeof(uint16_t));
    }
    if (text->length < program->min_len) return false;
    size_t i = 0;
    if (program->first_byte) {
        while (text->text[i] != program->first_byte && text->text[i] < 128) {
            if (program->anchored || ++i > text->length - program->min_len) return false;
        }
    }
    const unsigned char *map = (const unsigned char *)source + cf_ts_string_bytes(source->length);
    const unsigned char *next = map + 128;
    unsigned state = program->initial;
    for (; i < text->length && state; i++) {
        if (state >= 128 && !program->end) return true;
        unsigned c = text->text[i];
        if (c >= 128) {
            void *re = cf_ts_regex_open(source, program->fold ? 2 : 0);
            if (!re) {
                cf_ts_regex_error("invalid regular expression");
                return false;
            }
            int status = 0;
            ts_re_text(re, text->text, text->length, &status);
            bool found = ts_re_find(re, 0, &status) && status <= 0;
            ts_re_close(re);
            return found;
        }
        state = next[(state & 127) * program->width + map[c]];
    }
    return state >= 128;
}

CfTsString *__cf_ts_regexp_subject(CfTsAny *arg) {
    return arg->tag == CF_TS_STRING ? __cf_ts_string_retain(arg->as.string) : cf_ts_property_key(arg);
}

static CfTsAny *cf_ts_capture(void *re, const CfTsString *s, int group) {
    int status = 0;
    int a = ts_re_start(re, group, &status), b = ts_re_end(re, group, &status);
    if (a < 0 || status > 0) return __cf_ts_any_empty(false);
    return cf_ts_box_owned_string(cf_ts_node_slice(s, a, b));
}

static void cf_ts_push_owned(CfTsAny *list, CfTsAny *value) {
    __cf_ts_array_push(list, value);
    __cf_ts_any_release(value);
}

static CfTsAny *cf_ts_match_list(void *re, CfTsString *s, int index, bool args) {
    CfTsAny *list = __cf_ts_any_array();
    int status = 0;
    int count = ts_re_count(re, &status);
    for (int i = 0; i <= count; i++) cf_ts_push_owned(list, cf_ts_capture(re, s, i));
    if (args) {
        cf_ts_push_owned(list, __cf_ts_any_from_number(index));
        cf_ts_push_owned(list, __cf_ts_any_from_string(s));
    } else {
        CfTsAny *meta = __cf_ts_any_object();
        cf_ts_node_field(meta, "index", __cf_ts_any_from_number(index));
        cf_ts_node_field(meta, "input", __cf_ts_any_from_string(s));
        ((TsAggregate *)list)->prototype = meta;
    }
    return list;
}

static CfTsAny *cf_ts_regex_exec(CfTsAny *object, CfTsString *text, bool test) {
    unsigned flags = cf_ts_regex_flags(object);
    if (!flags) return cf_ts_type_error("expected a RegExp receiver");
    CfTsRegExp *program = (CfTsRegExp *)((TsAggregate *)object)->events;
    if (test && program && program->box.tag == CF_TS_BUFFER)
        return __cf_ts_any_from_bool(__cf_ts_regexp_test(text, program));
    void *re = cf_ts_regex_open(cf_ts_node_get(object, "source")->as.string, flags);
    if (!re) return cf_ts_regex_error("invalid regular expression");
    int status = 0, a = 0, b = 0;
    ts_re_text(re, text->text, text->length, &status);
    double last = (flags & 68) ? __cf_ts_number(cf_ts_node_get(object, "lastIndex")) : 0;
    int from = last > text->length ? -1 : last > 0 ? (int)last : 0;
    bool ok = cf_ts_regex_find(re, text, from, flags, &a, &b);
    if (flags & 68) cf_ts_node_field(object, "lastIndex", __cf_ts_any_from_number(ok ? b : 0));
    CfTsAny *result = test ? __cf_ts_any_from_bool(ok) :
        ok ? cf_ts_match_list(re, text, a, false) : __cf_ts_any_empty(true);
    ts_re_close(re);
    return result;
}

CfTsAny *__cf_ts_regexp_object_test(CfTsString *text, CfTsAny *object) {
    return cf_ts_regex_exec(object, text, true);
}

static void cf_ts_add_slice(CfTsAny *pieces, const CfTsString *s, int start, int end) {
    cf_ts_push_owned(pieces, cf_ts_box_owned_string(cf_ts_node_slice(s, start, end)));
}

static bool cf_ts_replacement(CfTsAny *pieces, CfTsAny *replacement, void *re, CfTsString *s, int a, int b) {
    if (replacement->tag == CF_TS_OBJECT && ((TsAggregate *)replacement)->callback) {
        CfTsAny *args = cf_ts_match_list(re, s, a, true);
        CfTsAny *value = __cf_ts_invoke(replacement, __cf_ts_any_empty(false), args);
        __cf_ts_any_release(args);
        if (!value) return false;
        cf_ts_push_owned(pieces, cf_ts_box_owned_string(cf_ts_property_key(value)));
        __cf_ts_any_release(value);
        return true;
    }
    CfTsString *t = cf_ts_property_key(replacement);
    int status = 0, count = ts_re_count(re, &status);
    size_t start = 0;
    for (size_t i = 0; i+1 < t->length; i++) {
        if (t->text[i] != '$') continue;
        int c = t->text[i+1];
        int group = c >= '1' && c <= '9' ? c-'0' : 0;
        if (!(group && group <= count) && c != '$' && c != '&' && c != 96 && c != 39) continue;
        if (start != i) cf_ts_add_slice(pieces, t, start, i);
        if (c == '$') cf_ts_add_slice(pieces, t, i, i+1);
        else if (c == '&') cf_ts_add_slice(pieces, s, a, b);
        else if (c == 96) cf_ts_add_slice(pieces, s, 0, a);
        else if (c == 39) cf_ts_add_slice(pieces, s, b, s->length);
        else {
            if (i+2 < t->length && t->text[i+2] >= '0' && t->text[i+2] <= '9') {
                int pair = group*10 + t->text[i+2]-'0';
                if (pair <= count) { group = pair; i++; }
            }
            cf_ts_push_owned(pieces, cf_ts_capture(re, s, group));
        }
        i++;
        start = i+1;
    }
    if (start < t->length) cf_ts_add_slice(pieces, t, start, t->length);
    __cf_ts_string_release(t);
    return true;
}

static CfTsAny *cf_ts_regex_transform(CfTsString *s, CfTsString *op, CfTsAny *arg, CfTsAny *other) {
    bool match = cf_ts_node_equal(op, "match");
    bool search = cf_ts_node_equal(op, "search");
    bool split = cf_ts_node_equal(op, "split");
    bool all = cf_ts_node_equal(op, "replaceAll");
    unsigned flags = cf_ts_regex_flags(arg);
    if (flags && all && !(flags & 4)) return cf_ts_type_error("replaceAll requires a global RegExp");
    if (flags && match && !(flags & 4)) return cf_ts_regex_exec(arg, s, false);
    if (flags && (flags & 4) && !split && !search) cf_ts_node_field(arg, "lastIndex", __cf_ts_any_from_number(0));
    if (split && arg->tag == CF_TS_UNDEFINED) {
        CfTsAny *out = __cf_ts_any_array();
        cf_ts_push_owned(out, __cf_ts_any_from_string(s));
        return out;
    }
    CfTsString *pattern = flags ? __cf_ts_string_retain(cf_ts_node_get(arg, "source")->as.string) :
        (match || search) && arg->tag == CF_TS_UNDEFINED ? cf_ts_new_string(0) : cf_ts_property_key(arg);
    if (!flags && !match && !search) flags = 128;
    void *re = cf_ts_regex_open(pattern, flags);
    __cf_ts_string_release(pattern);
    if (!re) return cf_ts_regex_error("invalid regular expression");
    int status = 0, from = 0, a = 0, b = 0, prev = 0;
    ts_re_text(re, s->text, s->length, &status);
    int groups = ts_re_count(re, &status);
    CfTsAny *parts = __cf_ts_any_array();
    size_t limit = 0xffffffffu;
    if (split && other->tag == CF_TS_NUMBER) limit = (uint32_t)(long long)other->as.number;
    bool empty_separator = false;
    while (cf_ts_regex_find(re, s, from, flags, &a, &b)) {
        if (search || (match && !(flags & 4))) {
            __cf_ts_any_release(parts);
            CfTsAny *result = search ? __cf_ts_any_from_number(a) : cf_ts_match_list(re, s, a, false);
            ts_re_close(re);
            return result;
        }
        if (match) cf_ts_add_slice(parts, s, a, b);
        else if (split) {
            if (a == b && !s->length) empty_separator = true;
            if (a != b || (a != prev && a < s->length)) {
                if (parts->as.collection->length >= limit) break;
                cf_ts_add_slice(parts, s, prev, a);
                for (int i = 1; i <= groups && parts->as.collection->length < limit; i++)
                    cf_ts_push_owned(parts, cf_ts_capture(re, s, i));
                prev = b;
            }
        } else {
            cf_ts_add_slice(parts, s, prev, a);
            if (!cf_ts_replacement(parts, other, re, s, a, b)) {
                ts_re_close(re);
                __cf_ts_any_release(parts);
                return 0;
            }
            prev = b;
            if (!all && !(flags & 4)) break;
        }
        from = b;
        if (a == b) {
            if ((flags & 16) && b+1 < s->length && s->text[b] >= 0xd800 && s->text[b] < 0xdc00 &&
                s->text[b+1] >= 0xdc00 && s->text[b+1] < 0xe000) from++;
            from++;
        }
    }
    ts_re_close(re);
    if (search || (match && !parts->as.collection->length)) {
        __cf_ts_any_release(parts);
        return search ? __cf_ts_any_from_number(-1) : __cf_ts_any_empty(true);
    }
    if (match) return parts;
    if (!empty_separator && parts->as.collection->length < limit) cf_ts_add_slice(parts, s, prev, s->length);
    if (split) return parts;
    CfTsString *sep = cf_ts_new_string(0);
    CfTsString *text = __cf_ts_array_join(parts, sep);
    __cf_ts_string_release(sep);
    __cf_ts_any_release(parts);
    return cf_ts_box_owned_string(text);
}

CfTsAny *__cf_ts_regexp_method(CfTsAny *self, CfTsString *op, CfTsAny *args) {
    CfTsAny *arg = cf_ts_argument(args, 0);
    if (cf_ts_node_equal(op, "exec") || cf_ts_node_equal(op, "test")) {
        CfTsString *s = __cf_ts_regexp_subject(arg);
        CfTsAny *out = cf_ts_regex_exec(self, s, cf_ts_node_equal(op, "test"));
        __cf_ts_string_release(s);
        return out;
    }
    if (self->tag != CF_TS_STRING) return cf_ts_type_error("expected a string receiver");
    return cf_ts_regex_transform(self->as.string, op, arg, cf_ts_argument(args, 1));
}
