/* POSIX paths are lexical UTF-16 strings. Only resolve and relative may
 * consult the host, to obtain an absolute working directory. */
char *getcwd(char *buf, size_t size);

bool __cf_ts_path_absolute(const CfTsString *s) {
    return s->length && s->text[0] == '/';
}

static CfTsString *cf_ts_path_slice(const CfTsString *s, size_t start, size_t end) {
    CfTsString *result = cf_ts_new_string(end - start);
    size_t i;
    for (i = start; i < end; i++) result->text[i - start] = s->text[i];
    return result;
}

static size_t cf_ts_path_end(const CfTsString *s) {
    size_t end = s->length;
    while (end && s->text[end - 1] == '/') end--;
    return end;
}

static size_t cf_ts_path_base(const CfTsString *s, size_t end) {
    while (end && s->text[end - 1] != '/') end--;
    return end;
}

static size_t cf_ts_path_ext(const CfTsString *s, size_t base, size_t end) {
    size_t i = end;
    if (end == base + 2 && s->text[base] == '.' && s->text[base + 1] == '.') return end;
    while (i > base + 1) {
        if (s->text[--i] == '.') return i;
    }
    return end;
}

CfTsString *__cf_ts_path_basename(const CfTsString *s) {
    size_t end = cf_ts_path_end(s);
    return cf_ts_path_slice(s, cf_ts_path_base(s, end), end);
}

CfTsString *__cf_ts_path_extname(const CfTsString *s) {
    size_t end = cf_ts_path_end(s);
    return cf_ts_path_slice(s, cf_ts_path_ext(s, cf_ts_path_base(s, end), end), end);
}

CfTsString *__cf_ts_path_dirname(const CfTsString *s) {
    size_t base = cf_ts_path_base(s, cf_ts_path_end(s));
    if (base > 2) return cf_ts_path_slice(s, 0, base - 1);
    if (__cf_ts_path_absolute(s)) return cf_ts_path_slice(s, 0, base == 2 ? 2 : 1);
    if (base) return cf_ts_path_slice(s, 0, base - 1);
    CfTsString *dot = cf_ts_new_string(1);
    dot->text[0] = '.';
    return dot;
}

static void cf_ts_path_field(CfTsAny *out, const char *name, const CfTsString *s, size_t a, size_t b) {
    size_t n = 0, i;
    while (name[n]) n++;
    CfTsString *key = cf_ts_new_string(n);
    for (i = 0; i < n; i++) key->text[i] = name[i];
    CfTsAny *value = cf_ts_box_owned_string(cf_ts_path_slice(s, a, b));
    __cf_ts_object_set(out, key, value);
    __cf_ts_string_release(key);
    __cf_ts_any_release(value);
}

CfTsAny *__cf_ts_path_parse(const CfTsString *s) {
    CfTsAny *out = __cf_ts_any_object();
    size_t end = cf_ts_path_end(s), base = cf_ts_path_base(s, end);
    size_t ext = cf_ts_path_ext(s, base, end);
    size_t root = __cf_ts_path_absolute(s) ? 1 : 0;
    /* POSIX parse("/..") counts the final dot as an extension, unlike extname. */
    if (root && base == 1 && end == 3 && s->text[1] == '.' && s->text[2] == '.') ext = 2;
    cf_ts_path_field(out, "root", s, 0, root);
    cf_ts_path_field(out, "dir", s, 0, base > root ? base - 1 : root);
    cf_ts_path_field(out, "base", s, base, end);
    cf_ts_path_field(out, "ext", s, ext, end);
    cf_ts_path_field(out, "name", s, base, ext);
    return out;
}

/* Compact components in one pass. The output itself is the stack, with
 * 'floor' protecting the root and any leading .. components. */
static CfTsString *cf_ts_path_clean(const CfTsString *s, bool trailing) {
    CfTsString *out = cf_ts_new_string(s->length + 2);
    bool absolute = __cf_ts_path_absolute(s);
    size_t i = 0, n = 0, floor = 0;
    if (absolute) {
        out->text[n++] = '/';
        floor = 1;
    }
    while (i < s->length) {
        size_t start = i;
        while (i < s->length && s->text[i] != '/') i++;
        size_t len = i - start;
        if (i < s->length) i++;
        if (!len || (len == 1 && s->text[start] == '.')) continue;
        bool parent = len == 2 && s->text[start] == '.' && s->text[start + 1] == '.';
        if (parent) {
            if (n > floor) {
                while (n > floor && out->text[n - 1] != '/') n--;
                if (n > floor) n--;
                continue;
            }
            if (absolute) continue;
        }
        if (n && out->text[n - 1] != '/') out->text[n++] = '/';
        size_t j;
        for (j = 0; j < len; j++) out->text[n++] = s->text[start + j];
        if (parent) floor = n;
    }
    if (!n) out->text[n++] = '.';
    if (trailing && s->length && s->text[s->length - 1] == '/' && out->text[n - 1] != '/')
        out->text[n++] = '/';
    out->length = n;
    return out;
}

CfTsString *__cf_ts_path_normalize(const CfTsString *s) {
    return cf_ts_path_clean(s, true);
}

static CfTsString *cf_ts_path_cwd(void) {
    char *bytes = getcwd(0, 0);
    if (!bytes) cf_ts_core_error("node:path cannot read the working directory");
    size_t length = 0;
    while (bytes[length]) length++;
    CfTsString *s = cf_ts_decode_utf8((const unsigned char *)bytes, length);
    free(bytes);
    return s;
}

static void cf_ts_path_append(CfTsString *out, const CfTsString *s) {
    size_t i;
    if (!s->length) return;
    if (out->length) out->text[out->length++] = '/';
    for (i = 0; i < s->length; i++) out->text[out->length++] = s->text[i];
}

CfTsString *__cf_ts_path_join(const CfTsAny *args, bool resolve) {
    const CfTsCollection *parts = args->as.collection;
    size_t i, start = 0, size = 0;
    bool use_cwd = resolve;
    CfTsString *cwd = 0;
    for (i = 0; i < parts->length; i++) {
        const CfTsString *s = parts->entries[i].value->as.string;
        if (resolve && __cf_ts_path_absolute(s)) {
            start = i;
            size = 0;
            use_cwd = false;
        }
        size += s->length + 1;
    }
    if (use_cwd) {
        cwd = cf_ts_path_cwd();
        size += cwd->length;
    }
    CfTsString *raw = cf_ts_new_string(size);
    raw->length = 0;
    if (cwd) {
        cf_ts_path_append(raw, cwd);
        __cf_ts_string_release(cwd);
    }
    for (i = start; i < parts->length; i++) cf_ts_path_append(raw, parts->entries[i].value->as.string);
    CfTsString *out = cf_ts_path_clean(raw, !resolve);
    __cf_ts_string_release(raw);
    return out;
}

static CfTsString *cf_ts_path_resolve(const CfTsString *s) {
    if (__cf_ts_path_absolute(s)) return cf_ts_path_clean(s, false);
    CfTsString *cwd = cf_ts_path_cwd();
    CfTsString *raw = cf_ts_new_string(cwd->length + s->length + 1);
    raw->length = 0;
    cf_ts_path_append(raw, cwd);
    cf_ts_path_append(raw, s);
    CfTsString *out = cf_ts_path_clean(raw, false);
    __cf_ts_string_release(raw);
    __cf_ts_string_release(cwd);
    return out;
}

CfTsString *__cf_ts_path_relative(const CfTsString *from, const CfTsString *to) {
    CfTsString *a = cf_ts_path_resolve(from), *b = cf_ts_path_resolve(to);
    size_t i = 1, common = 1, n = 0;
    while (i < a->length && i < b->length && a->text[i] == b->text[i]) {
        if (a->text[i] == '/') common = i + 1;
        i++;
    }
    if ((i == a->length || a->text[i] == '/') && (i == b->length || b->text[i] == '/'))
        common = i + 1;
    CfTsString *out = cf_ts_new_string(3 * a->length + b->length);
    for (i = common; i < a->length; i++) {
        if (i != common && a->text[i - 1] != '/') continue;
        if (n) out->text[n++] = '/';
        out->text[n++] = '.';
        out->text[n++] = '.';
    }
    if (n && common < b->length) out->text[n++] = '/';
    for (i = common; i < b->length; i++) out->text[n++] = b->text[i];
    out->length = n;
    __cf_ts_string_release(a);
    __cf_ts_string_release(b);
    return out;
}
