/* Translate the line-oriented template language into a lexical V block.
 * Reuse the normal expression, interpolation and loop lowering paths. */
static CF_VEC(char *) template_sources;

typedef struct {
    char *data;
    size_t count, capacity;
    char output[48];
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

static void template_line(VTemplate *t, const char *s, int at, bool *comment) {
    template_write(t, cf_str_cstr(t->output));
    template_write(t, CF_STR_LIT(" += '"));
    while (*s) {
        if (!strncmp(s, "<!--", 4)) *comment = true;
        if (!strncmp(s, "-->", 3)) *comment = false;
        if (*comment) {
            if (*s == '\\' || *s == '\'' || *s == '$') template_write(t, CF_STR_LIT("\\"));
            template_write(t, cf_str(s++, 1));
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
            template_write(t, CF_STR_LIT("${"));
            template_write(t, cf_str_between(s + 2, lex.next - 1));
            template_write(t, CF_STR_LIT("}"));
            s = lex.next;
        } else if (*s == '@' && (isalpha((unsigned char)s[1]) || s[1] == '_')) {
            const char *name = ++s;
            do {
                s++;
                while (v_name_char((unsigned char)*s)) s++;
            } while (*s == '.' && (isalpha((unsigned char)s[1]) || s[1] == '_'));
            template_write(t, CF_STR_LIT("${"));
            while (*s == '[' || *s == '(') {
                VLexer lex = {.next = s, .token.line = at};
                v_advance(&lex);
                if (!v_skip_group(&lex, *s)) cf_die(at, "V: unterminated template selector");
                s = lex.token.text.ptr;
            }
            template_write(t, cf_str_between(name, s));
            template_write(t, CF_STR_LIT("}"));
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
        if (comment || !strncmp(start, "<!--", 4)) {
            template_line(t, s, at, &comment);
        } else if (!strncmp(start, "@if ", 4) && strchr(start, '{') && s[n - 1] == '}') {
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
        } else if (!strncmp(start, "@if ", 4) || !strncmp(start, "@for ", 5)) {
            template_write(t, cf_str_cstr(start + 1));
            template_write(t, s[n - 1] == '{' ? CF_STR_LIT("\n") : CF_STR_LIT(" {\n"));
        } else if (!strcmp(start, "@else") || !strncmp(start, "@else if ", 9)) {
            template_write(t, CF_STR_LIT("} "));
            template_write(t, cf_str_cstr(start + 1));
            template_write(t, CF_STR_LIT(" {\n"));
        } else if (!strcmp(start, "@end") || !strcmp(start, "@endif") || !strcmp(start, "@endfor") ||
                   !strcmp(start, "}")) {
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

static VValue file_directive(VParser *p, VToken tok) {
    expect(p, '(', "'(' before file path");
    int id = kind(p) == V_NAME ? find_local(p, token(p).text) : -1;
    bool simple = id >= 0 && peek(p) == ')';
    VValue value = expression(p, 1);
    expect(p, ')', "')' after file path");
    uint32_t offset;
    if (value.type == VT_STRING && g_cf.nodes[value.wire].op == OP_STR_ADDR) offset = g_cf.nodes[value.wire].imm;
    else if (simple && p->locals[id].literal_path) offset = p->locals[id].literal_path - 1;
    else cf_die(tok.line, "V: expected a compile-time file path");
    char path[PATH_MAX];
    template_path(path, p->program->files[p->file].path, g_cf.str_pool + offset, tok.line);
    if (tok.kind == V_CT_EMBED) {
        expect(p, '.', "'.to_string()' on an embedded file");
        VToken method = expect(p, V_NAME, "an embedded file method");
        if (!cf_str_eq(method.text, CF_STR_LIT("to_string"))) cf_die(tok.line, "V: unsupported embedded file method");
        expect(p, '(', "'(' after to_string");
        expect(p, ')', "')' after to_string");
        FILE *input = fopen(path, "rb");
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
    snprintf(t.output, sizeof(t.output), "__v_template_%zu", template_sources.count);
    template_write(&t, CF_STR_LIT("{ mut "));
    template_write(&t, cf_str_cstr(t.output));
    template_write(&t, CF_STR_LIT(" := ''\n"));
    expand_template(&t, path, tok.line, 0);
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
    return join_value(p, join);
}
