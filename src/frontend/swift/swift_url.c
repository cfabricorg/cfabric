#include "swift_internal.h"

/* File URLs own an immutable absolute POSIX path. Keep the root slash when
 * stripping directory separators. A component boundary is always a byte
 * boundary, even when the path contains multibyte UTF-8 characters. */
static uint16_t path_end(SwiftParser *p, SwVal path, int trim, int line) {
    unsigned end = sw_new_slot(p->core);
    sw_write_slot(end, path.w[1]);
    uint32_t loop = cf_new_label(line), done = cf_new_label(line);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, loop);
    uint16_t n = sw_read_slot(end);
    uint16_t more = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_GT, n, sw_const(1), WIRE_NONE, 0);
    sw_node(OP_BRZ, 0, 0, more, WIRE_NONE, WIRE_NONE, done);
    uint16_t prev = sw_node(OP_SUB, FLAG_PURE, 0, n, sw_const(1), WIRE_NONE, 0);
    uint16_t addr = sw_array_elem_addr(p, path.w[0], prev, line);
    uint16_t ch = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), addr, WIRE_NONE, WIRE_NONE, 0);
    uint16_t slash = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, ch, sw_const('/'), WIRE_NONE, 0);
    sw_node(trim ? OP_BRZ : OP_BRNZ, 0, 0, slash, WIRE_NONE, WIRE_NONE, done);
    sw_write_slot(end, prev);
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, loop);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
    return sw_read_slot(end);
}

static void require_path(uint16_t valid, int line) {
    uint32_t ok = cf_new_label(line);
    sw_node(OP_BRNZ, 0, 0, valid, WIRE_NONE, WIRE_NONE, ok);
    sw_node(OP_BREAKPOINT, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, 0);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, ok);
}

static SwVal path_argument(SwiftParser *p, uint16_t *directory, SwVal *base, int line) {
    SwVal path = sw_expr(p, 1);
    if (!sw_is_string(p, path.type)) sw_die(line, "file URL requires a String path");
    *directory = WIRE_NONE;
    int more = sw_accept_sym(p, ",");
    if (more && p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "isDirectory")) {
        sw_next(&p->lex);
        sw_expect_sym(p, ":");
        *directory = sw_bool_wire(p, sw_expr(p, 1), "isDirectory", line);
        more = sw_accept_sym(p, ",");
    }
    if (more) {
        if (!base) sw_die(line, "unexpected file path argument");
        sw_expect_word(p, "relativeTo");
        sw_expect_sym(p, ":");
        *base = sw_expr(p, 1);
    }
    sw_expect_sym(p, ")");
    return path;
}

/* .path omits the trailing slash. Preserve directory identity separately
 * for comparisons, including keys made by appending a path component. */
static void finish_url(SwiftParser *p, SwVal *path, uint16_t directory, int line) {
    uint16_t length = path_end(p, *path, 1, line);
    if (directory == WIRE_NONE)
        directory = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE, length, path->w[1], WIRE_NONE, 0);
    uint16_t root = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, length, sw_const(1), WIRE_NONE, 0);
    path->w[1] = length;
    path->w[2] = sw_node(OP_OR, FLAG_PURE | FLAG_BOOL, 0, directory, root, WIRE_NONE, 0);
    path->n = 3;
}

SwVal sw_file_url(SwiftParser *p, int line) {
    if (p->lex.t.kind != SW_ID || strcmp(p->lex.t.text, "fileURLWithPath"))
        sw_die(line, "only URL(fileURLWithPath:) is supported");
    sw_next(&p->lex);
    sw_expect_sym(p, ":");
    int native = cf_target_darwin() && !(g_cf.cli_flags & CLI_VERILOG);
    SwVal base = {.type = SW_TYPE_NIL};
    SwToken first = p->lex.t;
    uint16_t directory;
    SwVal path = path_argument(p, &directory, native ? &base : NULL, line);
    if (native) return sw_relative_file_url(p, path, directory, base, line);
    if (first.kind == SW_STR && !first.interp && first.text[0] != '/')
        sw_die(line, "file URL requires an absolute path");
    SwVal slash = sw_string_value(p, "/", 1, line);
    require_path(sw_string_has_affix(p, path, slash, 0, line).w[0], line);
    SwVal url = sw_materialize_field_payload(p, path, sw_type_intern(p, SW_T_URL, 0, 0), line);
    finish_url(p, &url, directory, line);
    return url;
}

/* Percent-encode UTF-8 bytes outside the file URL path character set. */
static SwVal file_absolute_string(SwiftParser *p, SwVal url, int line) {
    char allowed[256] = {0};
    const char *safe = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-._~!$&'()*+,=:@/";
    for (; *safe; safe++) allowed[(unsigned char)*safe] = 1;
    uint32_t literal = cf_store_literal(allowed, sizeof(allowed));
    uint16_t table = sw_node(OP_STR_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, literal);
    SwVal hex = sw_string_value(p, "0123456789ABCDEF", 16, line);
    SwVal prefix = sw_string_value(p, "file://", 7, line);
    uint16_t capacity = sw_node(OP_MUL, FLAG_PURE, 0, url.w[1], sw_const(3), WIRE_NONE, 0);
    capacity = sw_node(OP_ADD, FLAG_PURE, 0, capacity, sw_const(8), WIRE_NONE, 0);
    uint16_t out = sw_field_arena_alloc_words(p, capacity, line);
    sw_array_copy_dynamic(p, out, prefix.w[0], prefix.w[1], line);
    unsigned index = sw_new_slot(p->core), pos = sw_new_slot(p->core);
    sw_write_slot(index, sw_const(0));
    sw_write_slot(pos, prefix.w[1]);
    uint32_t loop = cf_new_label(line), done = cf_new_label(line);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, loop);
    uint16_t i = sw_read_slot(index);
    uint16_t more = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, i, url.w[1], WIRE_NONE, 0);
    sw_node(OP_BRZ, 0, 0, more, WIRE_NONE, WIRE_NONE, done);
    uint16_t src = sw_array_elem_addr(p, url.w[0], i, line);
    uint16_t byte = sw_node(OP_MEM_LD, FLAG_PURE, sw_mem_aux_i64(), src, WIRE_NONE, WIRE_NONE, 0);
    uint16_t entry = sw_node(OP_ADD, FLAG_PURE, 0, table, byte, WIRE_NONE, 0);
    uint16_t plain = sw_node(OP_MEM_LD, FLAG_PURE, MEM_AUX(MEM_U8, 0), entry, WIRE_NONE, WIRE_NONE, 0);
    uint16_t at = sw_read_slot(pos);
    uint16_t dst = sw_array_elem_addr(p, out, at, line);
    uint16_t first = sw_node(OP_MUX, FLAG_PURE, 0, byte, sw_const('%'), plain, 0);
    sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), dst, WIRE_NONE, first, 0);
    for (int j = 0; j < 2; j++) {
        uint16_t digit = sw_node(j ? OP_AND : OP_UDIV, FLAG_PURE, 0, byte, sw_const(j ? 15 : 16), WIRE_NONE, 0);
        uint16_t addr = sw_array_elem_addr(p, hex.w[0], digit, line);
        uint16_t ch = sw_node(OP_MEM_LD, FLAG_PURE, sw_mem_aux_i64(), addr, WIRE_NONE, WIRE_NONE, 0);
        sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), dst, WIRE_NONE, ch, (j + 1) * 8);
    }
    uint16_t width = sw_node(OP_MUX, FLAG_PURE, 0, sw_const(1), sw_const(3), plain, 0);
    sw_write_slot(pos, sw_node(OP_ADD, FLAG_PURE, 0, at, width, WIRE_NONE, 0));
    sw_write_slot(index, sw_node(OP_ADD, FLAG_PURE, 0, i, sw_const(1), WIRE_NONE, 0));
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, loop);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
    uint16_t length = sw_read_slot(pos);
    uint16_t tail = sw_array_elem_addr(p, out, length, line);
    sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), tail, WIRE_NONE, sw_const('/'), 0);
    uint16_t nonroot = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_GT, url.w[1], sw_const(1), WIRE_NONE, 0);
    uint16_t slash = sw_node(OP_AND, FLAG_PURE, 0, nonroot, url.w[2], WIRE_NONE, 0);
    length = sw_node(OP_ADD, FLAG_PURE, 0, length, slash, WIRE_NONE, 0);
    return (SwVal){.type = SW_TYPE_STRING, .n = 2, .w = {out, length}};
}

static SwVal file_url_member(SwiftParser *p, SwVal url, const char *name, SwVal component,
                             uint16_t directory, int line) {
    SwVal path = {.type = SW_TYPE_STRING, .n = 2, .w = {url.w[0], url.w[1]}};
    if (!strcmp(name, "scheme")) {
        SwVal scheme = sw_string_value(p, "file", 4, line);
        return sw_convert(p, scheme, sw_type_intern(p, SW_T_OPTIONAL, 0, SW_TYPE_STRING), line);
    }
    if (!strcmp(name, "absoluteString")) return file_absolute_string(p, url, line);
    if (!strcmp(name, "path")) return path;
    if (!strcmp(name, "lastPathComponent")) {
        uint16_t start = path_end(p, path, 0, line);
        uint16_t root = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, path.w[1], sw_const(1), WIRE_NONE, 0);
        start = sw_node(OP_MUX, FLAG_PURE, 0, sw_const(0), start, root, 0);
        path.w[0] = sw_array_elem_addr(p, path.w[0], start, line);
        path.w[1] = sw_node(OP_SUB, FLAG_PURE, 0, path.w[1], start, WIRE_NONE, 0);
        return path;
    }
    if (!strcmp(name, "deletingLastPathComponent")) {
        path.w[1] = path_end(p, path, 0, line);
        finish_url(p, &path, sw_const(1), line);
        path.type = url.type;
        return path;
    }
    if (!strcmp(name, "appendingPathComponent")) {
        SwVal slash = sw_string_value(p, "/", 1, line);
        uint16_t leading = sw_string_has_affix(p, component, slash, 0, line).w[0];
        uint16_t root = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, path.w[1], sw_const(1), WIRE_NONE, 0);
        uint16_t skip = sw_node(OP_AND, FLAG_PURE, 0, root, leading, WIRE_NONE, 0);
        component.w[0] = sw_array_elem_addr(p, component.w[0], skip, line);
        component.w[1] = sw_node(OP_SUB, FLAG_PURE, 0, component.w[1], skip, WIRE_NONE, 0);
        uint16_t joined = sw_node(OP_OR, FLAG_PURE, 0, root, leading, WIRE_NONE, 0);
        slash.w[1] = sw_node(OP_LNOT, FLAG_PURE | FLAG_BOOL, 0, joined, WIRE_NONE, WIRE_NONE, 0);
        uint16_t prefix = sw_node(OP_ADD, FLAG_PURE, 0, path.w[1], slash.w[1], WIRE_NONE, 0);
        uint16_t size = sw_node(OP_ADD, FLAG_PURE, 0, prefix, component.w[1], WIRE_NONE, 0);
        uint16_t fits = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LE,
                                size, sw_const(p->string_limit), WIRE_NONE, 0);
        require_path(fits, line);
        uint16_t dst = sw_field_arena_alloc_words(p, size, line);
        sw_array_copy_dynamic(p, dst, path.w[0], path.w[1], line);
        sw_array_copy_dynamic(p, sw_array_elem_addr(p, dst, path.w[1], line), slash.w[0], slash.w[1], line);
        sw_array_copy_dynamic(p, sw_array_elem_addr(p, dst, prefix, line), component.w[0], component.w[1], line);
        SwVal result = {.type = url.type, .n = 2, .w = {dst, size}};
        finish_url(p, &result, directory, line);
        return result;
    }
    sw_die(line, "unsupported URL member '%s'", name);
    return path;
}

SwVal sw_url_member(SwiftParser *p, SwVal url, const char *name, int line) {
    if (!strcmp(name, "hasDirectoryPath"))
        return (SwVal){.type = SW_TYPE_BOOL, .n = 1,
                       .w = {sw_node(OP_AND, FLAG_PURE, 0, url.w[2], sw_const(1), WIRE_NONE, 0)}};
    uint16_t file = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, url.w[2], sw_const(2), WIRE_NONE, 0);
    if (!strcmp(name, "isFileURL")) return (SwVal){.type = SW_TYPE_BOOL, .n = 1, .w = {file}};
    SwVal component = {0};
    uint16_t directory = WIRE_NONE;
    int append = !strcmp(name, "appendingPathComponent");
    const char *selector = name;
    if (append) {
        sw_expect_sym(p, "(");
        component = path_argument(p, &directory, NULL, line);
        selector = directory == WIRE_NONE ? "URLByAppendingPathComponent:" : "URLByAppendingPathComponent:isDirectory:";
    } else if (!strcmp(name, "deletingLastPathComponent")) {
        sw_expect_sym(p, "(");
        sw_expect_sym(p, ")");
        selector = "URLByDeletingLastPathComponent";
    }
    if (!cf_target_darwin() || (g_cf.cli_flags & CLI_VERILOG))
        return file_url_member(p, url, name, component, directory, line);
    if (!strcmp(name, "host") || !strcmp(name, "scheme"))
        return sw_url_operation(p, url, selector, NULL, WIRE_NONE, line);

    uint32_t serialized = cf_new_label(line), done = cf_new_label(line);
    sw_node(OP_BRZ, 0, 0, file, WIRE_NONE, WIRE_NONE, serialized);
    SwVal out = file_url_member(p, url, name, component, directory, line);
    unsigned slots[3];
    for (int i = 0; i < out.n; i++) {
        slots[i] = sw_new_slot(p->core);
        sw_write_slot(slots[i], out.w[i]);
    }
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, serialized);
    SwVal remote = !strcmp(name, "absoluteString") ? url :
        sw_url_operation(p, url, selector, append ? &component : NULL, directory, line);
    for (int i = 0; i < out.n; i++) sw_write_slot(slots[i], remote.w[i]);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
    for (int i = 0; i < out.n; i++) out.w[i] = sw_read_slot(slots[i]);
    return out;
}

/* URLResponse is an immutable reference. Keep an optional URL, optional
 * MIME type, length and optional encoding in one shared object. */
static const char *const response_names[] = {"url", "mimeType", "expectedContentLength", "textEncodingName"};

static int response_type(SwiftParser *p, int i) {
    if (i == 2) return SW_TYPE_INT;
    int type = i == 0 ? sw_type_intern(p, SW_T_URL, 0, 0) : SW_TYPE_STRING;
    return sw_type_intern(p, SW_T_OPTIONAL, 0, type);
}

SwVal sw_url_response(SwiftParser *p, int line) {
    uint16_t base = sw_alloc_words(p, 11, "URLResponse", line);
    int off = 0;
    for (int i = 0; i < 4; i++) {
        if (i) sw_expect_sym(p, ",");
        if (p->lex.t.kind != SW_ID || strcmp(p->lex.t.text, response_names[i]))
            sw_die(line, "expected URLResponse argument '%s'", response_names[i]);
        sw_next(&p->lex);
        sw_expect_sym(p, ":");
        SwVal value = sw_expr(p, 1);
        if (!i && (value.type < 0 || p->types[value.type].kind != SW_T_URL))
            sw_die(line, "URLResponse requires a URL");
        int type = response_type(p, i);
        value = sw_convert(p, value, type, line);
        value = sw_copy_aggregate_field(p, value, type, line);
        for (int j = 0; j < value.n; j++)
            sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), base, WIRE_NONE, value.w[j], 8 * off++);
        if (i == 1) {
            /* Darwin Foundation supplies this type when initialized with nil. */
            static const char fallback[] = "application/octet-stream";
            uint32_t done = cf_new_label(line);
            sw_node(OP_BRNZ, 0, 0, value.w[0], WIRE_NONE, WIRE_NONE, done);
            SwVal mime = sw_string_value(p, fallback, sizeof(fallback) - 1, line);
            mime = sw_convert(p, mime, type, line);
            for (int j = 0; j < mime.n; j++)
                sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), base, WIRE_NONE, mime.w[j], 8 * (off - mime.n + j));
            sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
        }
    }
    sw_expect_sym(p, ")");
    return (SwVal){.type = sw_type_intern(p, SW_T_URL_RESPONSE, 0, 0), .n = 1, .w = {base}};
}

SwVal sw_response_member(SwiftParser *p, SwVal response, const char *name, int line) {
    int off = 0;
    for (int i = 0; i < 4; i++) {
        int type = response_type(p, i), n = sw_type_nvals(p, type);
        if (strcmp(name, response_names[i])) {
            off += n;
            continue;
        }
        SwVal out = {.type = type, .n = n};
        for (int j = 0; j < n; j++)
            out.w[j] = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), response.w[0],
                               WIRE_NONE, WIRE_NONE, 8 * (off + j));
        return out;
    }
    sw_die(line, "unsupported URLResponse property '%s'", name);
    return sw_void_value();
}

/* Foundation NSURLErrorDomain values, also exposed as URLError.Code.rawValue. */
SwVal sw_url_error_code(SwiftParser *p, int line) {
    static const struct { const char *name; int value; } codes[] = {
        {"unknown", -1},
        {"cancelled", -999},
        {"badURL", -1000},
        {"timedOut", -1001},
        {"unsupportedURL", -1002},
        {"cannotFindHost", -1003},
        {"cannotConnectToHost", -1004},
        {"networkConnectionLost", -1005},
        {"dnsLookupFailed", -1006},
        {"httpTooManyRedirects", -1007},
        {"resourceUnavailable", -1008},
        {"notConnectedToInternet", -1009},
        {"redirectToNonExistentLocation", -1010},
        {"badServerResponse", -1011},
        {"userCancelledAuthentication", -1012},
        {"userAuthenticationRequired", -1013},
        {"zeroByteResource", -1014},
        {"cannotDecodeRawData", -1015},
        {"cannotDecodeContentData", -1016},
        {"cannotParseResponse", -1017},
        {"fileDoesNotExist", -1100},
        {"fileIsDirectory", -1101},
        {"noPermissionsToReadFile", -1102},
        {"dataLengthExceedsMaximum", -1103},
        {"secureConnectionFailed", -1200},
        {"serverCertificateHasBadDate", -1201},
        {"serverCertificateUntrusted", -1202},
        {"serverCertificateHasUnknownRoot", -1203},
        {"serverCertificateNotYetValid", -1204},
        {"clientCertificateRejected", -1205},
        {"clientCertificateRequired", -1206},
        {"cannotOpenFile", -3001},
    };
    sw_expect_sym(p, ".");
    for (unsigned i = 0; i < sizeof(codes) / sizeof(codes[0]); i++) {
        if (p->lex.t.kind != SW_ID || strcmp(p->lex.t.text, codes[i].name)) continue;
        sw_next(&p->lex);
        return (SwVal){.type = sw_type_intern(p, SW_T_URL_ERROR_CODE, 0, 0), .n = 1,
                       .w = {sw_const(codes[i].value)}};
    }
    sw_die(line, "unsupported URLError.Code");
    return sw_void_value();
}
