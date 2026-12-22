/* Local POSIX file URLs. Escape UTF-8 bytes only after path resolution, so
 * literal percent signs and encoded dot segments in filenames stay literal. */
static bool cf_ts_url_escape(unsigned char c) {
    return c <= 0x20 || c >= 0x7b || c == '"' || c == '#' || c == '%' ||
           c == '<' || c == '>' || c == '?' || c == '[' || c == '\\' ||
           c == ']' || c == '^' || c == 96;
}

CfTsAny *__cf_ts_path_to_file_url(const CfTsString *path) {
    CfTsString *resolved = cf_ts_path_resolve(path);
    size_t n;
    unsigned char *bytes = (unsigned char *)cf_ts_encode_utf8(resolved, &n);
    __cf_ts_string_release(resolved);
    if (n > ((size_t)-1 - 8) / 3) abort();
    CfTsString *href = cf_ts_new_string(8 + 3*n);
    const char *hex = "0123456789ABCDEF";
    size_t used = 7;
    for (size_t i = 0; i < used; i++) href->text[i] = "file://"[i];
    for (size_t i = 0; i < n; i++) {
        unsigned char c = bytes[i];
        if (cf_ts_url_escape(c)) {
            href->text[used++] = '%';
            href->text[used++] = hex[c >> 4];
            href->text[used++] = hex[c & 15];
        } else href->text[used++] = c;
    }
    free(bytes);
    if (path->length && path->text[path->length-1] == '/' && href->text[used-1] != '/')
        href->text[used++] = '/';
    cf_ts_shrink_string(href, used);
    CfTsAny *url = __cf_ts_any_object();
    ((TsAggregate *)url)->collection.file_url = true;
    cf_ts_node_field(url, "href", cf_ts_box_owned_string(href));
    cf_ts_node_field(url, "pathname", cf_ts_box_owned_string(cf_ts_node_slice(href, 7, used)));
    cf_ts_node_field(url, "protocol", cf_ts_box_owned_string(cf_ts_node_text("file:")));
    cf_ts_node_field(url, "origin", cf_ts_box_owned_string(cf_ts_node_text("null")));
    CfTsAny *empty = cf_ts_box_owned_string(cf_ts_node_text(""));
    cf_ts_node_field(url, "host", __cf_ts_any_retain(empty));
    cf_ts_node_field(url, "hostname", __cf_ts_any_retain(empty));
    cf_ts_node_field(url, "username", __cf_ts_any_retain(empty));
    cf_ts_node_field(url, "password", __cf_ts_any_retain(empty));
    cf_ts_node_field(url, "port", __cf_ts_any_retain(empty));
    cf_ts_node_field(url, "search", __cf_ts_any_retain(empty));
    cf_ts_node_field(url, "hash", empty);
    return url;
}

static int cf_ts_url_hex(unsigned char c) {
    if (c >= '0' && c <= '9') return c - '0';
    c |= 32;
    return c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
}

static bool cf_ts_url_match(const unsigned char *p, const char *s, size_t n) {
    for (size_t i = 0; i < n; i++) {
        unsigned char c = p[i];
        if (c >= 'A' && c <= 'Z') c += 32;
        if (c != s[i]) return false;
    }
    return true;
}

CfTsAny *__cf_ts_file_url_to_path(CfTsAny *input) {
    if (input->tag == CF_TS_OBJECT && ((TsAggregate *)input)->collection.file_url)
        input = cf_ts_node_get(input, "href");
    if (!input || input->tag != CF_TS_STRING) return cf_ts_type_error("expected a file URL");
    size_t n;
    unsigned char *p = (unsigned char *)cf_ts_encode_utf8(input->as.string, &n);
    size_t start = 5, used = 0;
    bool valid = n > start && cf_ts_url_match(p, "file:", 5) && p[start] == '/';
    if (valid && n >= 7 && p[6] == '/') {
        start = 7;
        if (start + 9 <= n && cf_ts_url_match(p+start, "localhost", 9)) start += 9;
        valid = start == n || p[start] == '/';
    }
    if (valid && start == n) p[used++] = '/';
    for (size_t i = start; valid && i < n; i++) {
        unsigned char c = p[i];
        if (c == '#' || c == '?') break;
        if (c == '%') {
            int hi = i+2 < n ? cf_ts_url_hex(p[i+1]) : -1;
            int lo = i+2 < n ? cf_ts_url_hex(p[i+2]) : -1;
            if (hi < 0 || lo < 0 || hi*16+lo == '/') {
                valid = false;
                break;
            }
            c = hi*16+lo;
            i += 2;
        }
        p[used++] = c;
    }
    CfTsString *path = valid ? cf_ts_decode_utf8(p, used) : 0;
    if (path) {
        size_t count;
        char *check = cf_ts_encode_utf8(path, &count);
        valid = count == used && !memcmp(check, p, used);
        free(check);
    }
    free(p);
    if (!valid) {
        if (path) __cf_ts_string_release(path);
        return cf_ts_type_error("invalid local file URL");
    }
    CfTsString *clean = cf_ts_path_clean(path, true);
    __cf_ts_string_release(path);
    return cf_ts_box_owned_string(clean);
}
