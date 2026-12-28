/* Translate the line-oriented template language into a lexical V block.
 * Reuse the normal expression, interpolation and loop lowering paths. */
static CF_VEC(char *) template_sources;

typedef struct {
    char *data;
    size_t count, capacity;
    char output[48];
    CfStr html;
    char *params;
    bool partials;
} VTemplate;

static void template_write(VTemplate *t, CfStr part) {
    if (part.len > INT32_MAX - t->count) cf_die(0, "V: template is too large");
    char *data = cf_vec_reserve(t->data, &t->capacity, t->count + part.len + 1, 1);
    if (!data) cf_die(0, "V: cannot expand template");
    t->data = data;
    memcpy(data + t->count, part.ptr, part.len);
    t->count += part.len;
    data[t->count] = 0;
}

static void template_path(char path[PATH_MAX], const char *source, const char *file, int at) {
    const char *slash = source ? strrchr(source, '/') : NULL;
    int prefix = slash && file[0] != '/' ? (int)(slash - source + 1) : 0;
    int n = snprintf(path, PATH_MAX, "%.*s%s", prefix, source ? source : "", file);
    if (n < 0 || n >= PATH_MAX) cf_die(at, "V: template path too long");
}

static void template_expression(VTemplate *t, CfStr expression) {
    template_write(t, CF_STR_LIT("${"));
    if (t->html.len) {
        template_write(t, t->html);
        template_write(t, CF_STR_LIT(".filter("));
    }
    template_write(t, expression);
    template_write(t, t->html.len ? CF_STR_LIT(")}") : CF_STR_LIT("}"));
}

static void template_line(VTemplate *t, const char *s, int at, bool *comment) {
    template_write(t, cf_str_cstr(t->output));
    template_write(t, CF_STR_LIT(" += '"));
    while (*s) {
        if (CF_CSTR_PREFIX(s, "<!--")) *comment = true;
        if (CF_CSTR_PREFIX(s, "-->")) *comment = false;
        if (*comment) {
            if (*s == '\\' || *s == '\'' || *s == '$') template_write(t, CF_STR_LIT("\\"));
            template_write(t, cf_str(s++, 1));
        } else if (*s == '$' && s[1] == '$') {
            template_write(t, t->html.len ? CF_STR_LIT("\\$") : CF_STR_LIT("\\\\@"));
            s += 2;
        } else if (t->partials && CF_CSTR_PREFIX(s, "@html(")) {
            VLexer lex = {.next = s + 5, .token.line = at};
            unsigned depth = 0;
            do {
                v_advance(&lex);
                if (!lex.token.kind) cf_die(at, "V: unterminated HTML partial");
                if (lex.token.kind == '(') depth++;
                if (lex.token.kind == ')') depth--;
            } while (depth);
            template_write(t, CF_STR_LIT("${$html"));
            template_write(t, cf_str_between(s + 5, lex.next));
            template_write(t, CF_STR_LIT(".str()}"));
            s = lex.next;
        } else if (*s == '@' && s[1] == '@') {
            template_write(t, CF_STR_LIT("@"));
            s += 2;
        } else if ((*s == '@' || *s == '$') && (s[1] == '{' || (*s == '@' && s[1] == '('))) {
            int open = s[1], close = open == '(' ? ')' : '}';
            VLexer lex = {.next = s + 2, .token.line = at};
            unsigned depth = 1;
            while (depth) {
                v_advance(&lex);
                if (!lex.token.kind) cf_die(at, "V: unterminated template expression");
                if (lex.token.kind == open) depth++;
                if (lex.token.kind == close) depth--;
            }
            template_expression(t, cf_str_between(s + 2, lex.next - 1));
            s = lex.next;
        } else if (!t->html.len && *s == '@' && (isalpha((unsigned char)s[1]) || s[1] == '_')) {
            const char *name = ++s;
            do {
                s++;
                while (v_name_char((unsigned char)*s)) s++;
            } while (*s == '.' && (isalpha((unsigned char)s[1]) || s[1] == '_'));
            while (*s == '[' || *s == '(') {
                VLexer lex = {.next = s, .token.line = at};
                v_advance(&lex);
                if (!v_skip_group(&lex, *s)) cf_die(at, "V: unterminated template selector");
                s = lex.token.text.ptr;
            }
            template_expression(t, cf_str_between(name, s));
        } else {
            if (*s == '\\' || *s == '\'' || *s == '$') template_write(t, CF_STR_LIT("\\"));
            template_write(t, cf_str(s++, 1));
        }
    }
    template_write(t, CF_STR_LIT("\\n'\n"));
}

static void expand_template(VTemplate *t, const char *path, int at, unsigned depth) {
    if (depth > 32) cf_die(at, "V: too many nested template includes");
    char *text = cf_load_source_owned(path);
    if (!text) cf_die(at, "V: cannot read template '%s'", path);
    bool comment = false;
    for (char *s = text, *next; *s; s = next) {
        next = strchr(s, '\n');
        if (next) *next++ = 0;
        else next = s + strlen(s);
        size_t n = strlen(s);
        if (n && s[n - 1] == '\r') s[--n] = 0;
        char *start = s + strspn(s, " \t");
        if (comment || CF_CSTR_PREFIX(start, "<!--")) {
            template_line(t, s, at, &comment);
        } else if (t->html.len && CF_CSTR_PREFIX(start, "@params") && isspace((unsigned char)start[7])) {
            if (t->params) cf_die(at, "V: duplicate HTML template parameters");
            t->params = strdup(start + 8);
            if (!t->params) cf_die(at, "V: cannot copy HTML parameter list");
        } else if (CF_CSTR_PREFIX(start, "@if ") && strchr(start, '{') && s[n - 1] == '}') {
            char *body = strchr(start, '{') + 1;
            template_write(t, cf_str_between(start + 1, body));
            template_write(t, CF_STR_LIT("\n"));
            body += strspn(body, " \t");
            char *end = s + n - 1;
            while (end > body && isspace((unsigned char)end[-1])) end--;
            memmove(start, body, end - body);
            start[end - body] = 0;
            template_line(t, s, at, &comment);
            template_write(t, CF_STR_LIT("}\n"));
        } else if (CF_CSTR_PREFIX(start, "@if ") || CF_CSTR_PREFIX(start, "@for ")) {
            template_write(t, cf_str_cstr(start + 1));
            template_write(t, s[n - 1] == '{' ? CF_STR_LIT("\n") : CF_STR_LIT(" {\n"));
        } else if (!strcmp(start, "@else") || CF_CSTR_PREFIX(start, "@else if ")) {
            template_write(t, CF_STR_LIT("} "));
            template_write(t, cf_str_cstr(start + 1));
            template_write(t, CF_STR_LIT(" {\n"));
        } else if (!strcmp(start, "@end") || !strcmp(start, "@endif") || !strcmp(start, "@endfor") ||
                   (!t->html.len && !strcmp(start, "}"))) {
            template_write(t, CF_STR_LIT("}\n"));
        } else if (strstr(start, "@include ")) {
            char *file = strstr(start, "@include ") + 9;
            if (*file != '\'' && *file != '"') cf_die(at, "V: expected a quoted template include");
            char *end = strchr(file + 1, *file);
            if (!end) cf_die(at, "V: unterminated template include");
            *end = 0;
            char child[PATH_MAX];
            template_path(child, path, file + 1, at);
            const char *suffix = strrchr(path, '.');
            const char *base = strrchr(child, '/');
            if (suffix && !strchr(suffix, '/') && !strchr(base ? base + 1 : child, '.')) {
                if (strlen(child) + strlen(suffix) >= sizeof(child)) cf_die(at, "V: template path too long");
                strcat(child, suffix);
            }
            expand_template(t, child, at, depth + 1);
        } else template_line(t, s, at, &comment);
    }
    free(text);
}

static void bind_html_parameters(VParser *p, char *params, int at) {
    VType types[MAX_CALL_ARGS] = {0};
    VToken names[MAX_CALL_ARGS];
    VValue args[MAX_CALL_ARGS];
    uint8_t count = 0;
    if (params) {
        V_RESERVE(template_sources, template_sources.count + 1, at, "V: cannot retain template parameters");
        template_sources.data[template_sources.count++] = params;
        VLexer call = p->lex;
        p->lex = (VLexer){.next = params, .token.line = at};
        v_advance(&p->lex);
        do {
            if (count == MAX_CALL_ARGS) cf_die(at, "V: too many HTML parameters");
            names[count] = expect(p, V_NAME, "an HTML parameter name");
            types[count++] = parse_type(p);
        } while (take(p, ','));
        if (kind(p)) cf_die(at, "V: invalid HTML parameter list");
        p->lex = call;
        if (kind(p) != ')') expect(p, ',', "',' before HTML arguments");
    }
    parse_args(p, types, 0, count, (VParameterMask){0}, false, args);
    /* Resolve arguments in the caller, then bind names in the template. */
    p->local = -1;
    for (uint8_t i = 0; i < count; i++) store_local(p, names[i], false, args[i]);
}

static void expect_embed_to_string(VParser *p) {
    expect(p, '.', "'.to_string()' on an embedded file");
    VToken method = expect(p, V_NAME, "an embedded file method");
    if (!cf_str_eq(method.text, CF_STR_LIT("to_string"))) cf_die(method.line, "V: unsupported embedded file method");
    expect(p, '(', "'(' after to_string");
    expect(p, ')', "')' after to_string");
}

/* Fold os.join_path only for normalized relative components. Leave
 * roots, dot components and target-specific normalization to os. */
static bool literal_join_path(VParser *p, VStaticValue *result) {
    if (kind(p) != V_NAME || peek(p) != '.') return false;
    VLexer cursor = p->lex;
    v_advance(&cursor);
    v_advance(&cursor);
    if (!cf_str_eq(cursor.token.text, CF_STR_LIT("join_path"))) return false;
    if (p->core && find_local(p, token(p).text) >= 0) return false;
    int module = v_find_import(&p->program->files[p->file], token(p).text, false);
    if (module < 0 || !cf_str_eq(p->program->modules[module].name, CF_STR_LIT("os"))) return false;
    v_advance(&cursor);
    if (cursor.token.kind != '(') return false;
    char path[PATH_MAX];
    size_t used = 0;
    do {
        v_advance(&cursor);
        VToken part = cursor.token;
        uint32_t offset;
        if (part.kind == V_STRING || part.kind == V_RAWSTRING) offset = store_v_literal(part);
        else if (part.kind == V_NAME) {
            int id = p->core ? find_local(p, part.text) : -1;
            if (id >= 0) {
                if (!p->locals[id].literal_path) return false;
                offset = p->locals[id].literal_path - 1;
            } else {
                const VConstant *c = find_constant(current_module(p), part.text);
                if (!c || c->type != VT_STRING || runtime_constant(c)) return false;
                offset = c->value.string;
            }
        } else return false;
        const char *text = g_cf.str_pool + offset;
        size_t length = strlen(text);
        if (!length || binary_literal_size(offset) || strpbrk(text, "/\\:") ||
            !strcmp(text, ".") || !strcmp(text, "..") || used + length + 2 > sizeof(path)) return false;
        if (used) path[used++] = !strcmp(v_target_platform(), "windows") ? '\\' : '/';
        memcpy(path + used, text, length);
        used += length;
        v_advance(&cursor);
    } while (cursor.token.kind == ',');
    if (cursor.token.kind != ')') return false;
    v_advance(&cursor);
    if (!ends_expression(cursor.token.kind)) return false;
    path[used] = 0;
    *result = (VStaticValue){.type = VT_STRING, .value.string = cf_store_literal(path, used + 1)};
    p->lex = cursor;
    return true;
}

static VValue file_directive(VParser *p, VToken tok) {
    expect(p, '(', "'(' before file path");
    int id = kind(p) == V_NAME ? find_local(p, token(p).text) : -1;
    bool simple = id >= 0 && peek(p) == ')';
    VValue value = expression(p, 1);
    bool html = tok.kind == V_CT_HTML;
    if (!html) expect(p, ')', "')' after file path");
    uint32_t offset;
    if (value.type == VT_STRING && g_cf.nodes[value.wire].op == OP_STR_ADDR) offset = g_cf.nodes[value.wire].imm;
    else if (simple && p->locals[id].literal_path) offset = p->locals[id].literal_path - 1;
    else cf_die(tok.line, "V: expected a compile-time file path");
    char path[PATH_MAX];
    template_path(path, html && p->html_source ? p->html_source : p->program->files[p->file].path, g_cf.str_pool + offset, tok.line);
    if (tok.kind == V_CT_EMBED) {
        if (kind(p) == '.') expect_embed_to_string(p);
        FILE *input = cf_safe_fopen(path);
        if (!input || fseek(input, 0, SEEK_END)) cf_die(tok.line, "V: cannot open embedded file '%s'", path);
        long length = ftell(input);
        if (length < 0 || length >= INT32_MAX) cf_die(tok.line, "V: invalid embedded file size");
        rewind(input);
        uint32_t data = cf_reserve_literal((uint32_t)length + 1);
        size_t bytes = fread(g_cf.str_pool + data, 1, (size_t)length, input);
        fclose(input);
        if (bytes != (size_t)length) cf_die(tok.line, "V: cannot read embedded file '%s'", path);
        g_cf.str_pool[data + bytes] = 0;
        if (memchr(g_cf.str_pool + data, 0, bytes)) remember_binary_literal(data, bytes, tok.line);
        return v_string_literal(p, data);
    }
    VTemplate t = {0};
    const char *outer_source = p->html_source;
    int outer_local = p->local;
    int raw = -1;
    if (html) {
        VFile *file = &p->program->files[p->file];
        for (size_t i = 0; i < file->import_count; i++) {
            VImport import = file->imports[i];
            if (import.member || import.module >= p->program->module_count) continue;
            const char *dir = p->program->modules[import.module].directory;
            const char suffix[] = "/x/templating/html";
            if (strlen(dir) < sizeof(suffix) - 1 || strcmp(dir + strlen(dir) - (sizeof(suffix) - 1), suffix)) continue;
            t.html = import.name;
            raw = find_function(p, import.module, CF_STR_LIT("raw"), VT_VOID);
            break;
        }
        if (raw < 0) cf_die(tok.line, "V: $html requires import x.templating.html");
        const char *ext = strrchr(path, '.');
        t.partials = ext && !strcmp(ext, ".html");
    }
    snprintf(t.output, sizeof(t.output), "__v_template_%zu", template_sources.count);
    template_write(&t, CF_STR_LIT("{ mut "));
    template_write(&t, cf_str_cstr(t.output));
    template_write(&t, CF_STR_LIT(" := ''\n"));
    expand_template(&t, path, tok.line, 0);
    if (html) {
        bind_html_parameters(p, t.params, tok.line);
        p->html_source = path;
    }
    template_write(&t, cf_str_cstr(t.output));
    template_write(&t, CF_STR_LIT("\n}"));
    V_RESERVE(template_sources, template_sources.count + 1, tok.line, "V: cannot retain template source");
    template_sources.data[template_sources.count++] = t.data;
    VLexer after = p->lex;
    p->lex = (VLexer){.next = t.data, .token.line = tok.line};
    v_advance(&p->lex);
    VJoin join = {.slot = WIRE_NONE, .expected = VT_STRING};
    block(p, &join);
    if (kind(p)) cf_die(tok.line, "V: unmatched template directive");
    p->lex = after;
    p->local = outer_local;
    p->html_source = outer_source;
    VValue output = join_value(p, join);
    return html ? invoke_function(p, raw, &output, tok.line) : output;
}
