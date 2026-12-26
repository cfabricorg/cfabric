/* Module/crate graph scanning and name resolution support for the Rust
 * frontend. Included by parse.c so it can reuse the lexer and macro expander.
 *
 * All strings and arrays owned by the graph live in the RsModule arena and are
 * released with the module. Store modules separately so recursive scans can
 * retain pointers to their parents while the index grows. */

#define RS_MG_MAX_CRATES 16
#define RS_MG_MAX_PATH 8

enum {
    RS_MG_ITEM_FN = 1,
    RS_MG_ITEM_STRUCT,
    RS_MG_ITEM_CTOR_STRUCT,
    RS_MG_ITEM_ENUM,
    RS_MG_ITEM_VARIANT,
    RS_MG_ITEM_CONST,
    RS_MG_ITEM_FOREIGN_STATIC,
    RS_MG_ITEM_TRAIT,
    RS_MG_ITEM_MODULE,
    RS_MG_ITEM_ALIAS,
    RS_MG_ITEM_PRIMITIVE
};

enum {
    RS_MG_VIS_PRIVATE = 0,
    RS_MG_VIS_PUB = 2,
    RS_MG_VIS_SCOPE = 3 /* plus ancestor module index */
};

typedef struct {
    const char *name;
    size_t len;
    const char *mangled;
    size_t mlen;
    const char *variant;
    size_t variant_len;
    int kind;
    unsigned vis;
    int home_module;
    int target_module; /* for modules and imported module aliases */
    int origin;        /* 0 declared, 1 imported alias */
    int line;
    int col;
    RsLexer *alias_source;
    struct RsTypeAlias *alias_type;
} RsMgItem;

typedef struct {
    int module;
    unsigned pub_vis;
    int is_glob;
    const char *segs[RS_MG_MAX_PATH];
    size_t lens[RS_MG_MAX_PATH];
    size_t seg_count;
    const char *alias;
    size_t alias_len;
    int line;
    int col;
    int resolved;
    bool has_macro;
    int target_module;
} RsMgUse;

typedef struct {
    const char *name;
    size_t name_len;
    char *dir;
    char *path;
    const char *source;
    int parent;
    int crate;
    RsMacroScope macros;
    RsLexer *pending;
    bool retry_path;
    bool late_macros;
    int parsed;
} RsMgModule;

typedef struct {
    const char *name;
    size_t name_len;
    int root_module;
    unsigned long deps_mask;
    const char *cfg[RS_CFG_MAX_SPECS];
    size_t cfg_count;
    bool no_core, no_std, no_implicit_prelude, coherence_core;
    int prelude_use; /* one-based index of the crate prelude glob */
} RsMgCrate;

typedef struct {
    int module_count;
    int item_count;
    int use_count;
    int crate_count;
    int root_crate;
    int root_module;
    int order[RS_MG_MAX_CRATES];
    int module_cap, item_cap, use_cap;
    RsMgModule **modules;
    RsMgItem *items;
    RsMgUse *uses;
    RsMgCrate crates[RS_MG_MAX_CRATES];
} RsMgGraph;

typedef struct {
    int kind;
    const char *mangled;
    size_t mlen;
    const char *variant;
    size_t variant_len;
    int target_module;
    int home_module;
} RsMgResolved;

typedef struct RsBlockImport {
    const char *name;
    size_t len;
    int module;
    RsMgResolved target;
    struct RsBlockImport *next;
} RsBlockImport;

static RsBlockImport *s_block_imports;

static RsMgGraph s_mg;
static int s_parse_module_id;
static const char *s_crate_graph_file;

static char *mg_arena_copy(RsArena *arena, const char *text, size_t length) {
    char *copy = (char *)rs_alloc(arena, length + 1);
    if (length) memcpy(copy, text, length);
    copy[length] = '\0';
    return copy;
}

static int mg_text_eq(const char *text, size_t length, const char *literal) {
    size_t lit_len = strlen(literal);
    return length == lit_len && memcmp(text, literal, length) == 0;
}

static char *mg_path_dirname(RsArena *arena, const char *path) {
    if (!path || !path[0]) return mg_arena_copy(arena, ".", 1);
    const char *slash = strrchr(path, '/');
    if (!slash) return mg_arena_copy(arena, ".", 1);
    if (slash == path) return mg_arena_copy(arena, "/", 1);
    return mg_arena_copy(arena, path, (size_t)(slash - path));
}

static char *mg_path_join(RsArena *arena, const char *left, const char *right,
                          size_t right_len) {
    size_t left_len = strlen(left);
    int slash = left_len > 0 && left[left_len - 1] != '/';
    char *joined = (char *)rs_alloc(arena, left_len + (size_t)slash + right_len + 1);
    size_t used = 0;
    if (left_len) {
        memcpy(joined, left, left_len);
        used = left_len;
    }
    if (slash) joined[used++] = '/';
    memcpy(joined + used, right, right_len);
    joined[used + right_len] = '\0';
    return joined;
}

static void mg_reset(void) {
    memset(&s_mg, 0, sizeof(s_mg));
    s_mg.root_crate = 0;
    s_mg.root_module = 0;
    s_parse_module_id = 0;
}

static char *mg_read_file(RsArena *arena, const char *path, int line, int col,
                          const char *what, int *ok) {
    if (ok) *ok = 0;
    FILE *file = cf_safe_fopen(path);
    if (!file) return NULL;
    if (fseek(file, 0, SEEK_END) != 0) {
        fclose(file);
        return NULL;
    }
    long size = ftell(file);
    if (size < 0 || fseek(file, 0, SEEK_SET) != 0) {
        fclose(file);
        return NULL;
    }
    char *buffer = (char *)rs_alloc(arena, (size_t)size + 1);
    size_t got = fread(buffer, 1, (size_t)size, file);
    fclose(file);
    if (got != (size_t)size) return NULL;
    buffer[got] = '\0';
    (void)line;
    (void)col;
    (void)what;
    if (ok) *ok = 1;
    return buffer;
}

static int mg_find_crate(const char *name, size_t len) {
    for (int i = 0; i < s_mg.crate_count; i++) {
        if (s_mg.crates[i].name_len == len &&
            memcmp(s_mg.crates[i].name, name, len) == 0)
            return i;
    }
    return -1;
}

static int mg_module_crate(int module) {
    if (module < 0 || module >= s_mg.module_count) return 0;
    return s_mg.modules[module]->crate;
}

static int mg_crate_cfg_match(const char *key, size_t klen, const char *value,
                              size_t vlen, int has_value) {
    int id = mg_module_crate(s_parse_module_id);
    if (id < 0) return 0;
    RsMgCrate *crate = &s_mg.crates[id];
    for (size_t i = 0; i < crate->cfg_count; i++) {
        const char *spec = crate->cfg[i];
        if (strncmp(spec, key, klen)) continue;
        if (!has_value && !spec[klen]) return 1;
        if (has_value && spec[klen] == '=' &&
            mg_text_eq(value, vlen, spec + klen + 1)) return 1;
    }
    return 0;
}

static int mg_crate_root_module(int crate) {
    if (crate < 0 || crate >= s_mg.crate_count) return -1;
    return s_mg.crates[crate].root_module;
}

static int mg_is_descendant(int child, int ancestor) {
    int current = child;
    while (current >= 0 && current < s_mg.module_count) {
        if (current == ancestor) return 1;
        current = s_mg.modules[current]->parent;
    }
    return 0;
}

static void *mg_grow(RsArena *arena, void *old, int *capacity, size_t width,
                     int line, int col) {
    if (*capacity > INT_MAX / 2 || (size_t)*capacity > SIZE_MAX / width / 4)
        cf_micro_diag_error_at(line, col, "Rust module graph too large");
    int n = *capacity ? *capacity * 2 : 32;
    void *data = rs_alloc(arena, (size_t)n * width);
    if (*capacity) memcpy(data, old, (size_t)*capacity * width);
    *capacity = n;
    return data;
}

static int mg_new_module(RsModule *mod, int parent, int crate,
                         const char *name, size_t name_len, const char *dir,
                         const char *path, const char *source, int line,
                         int col) {
    if (s_mg.module_count == s_mg.module_cap)
        s_mg.modules = mg_grow(&mod->arena, s_mg.modules, &s_mg.module_cap,
                             sizeof(*s_mg.modules), line, col);
    int id = s_mg.module_count++;
    RsMgModule *m = rs_alloc(&mod->arena, sizeof(*m));
    s_mg.modules[id] = m;
    m->name = mg_arena_copy(&mod->arena, name, name_len);
    m->name_len = name_len;
    m->dir = mg_arena_copy(&mod->arena, dir, strlen(dir));
    m->path = mg_arena_copy(&mod->arena, path ? path : "", path ? strlen(path) : 0);
    m->source = source;
    m->parent = parent;
    m->crate = crate;
    m->parsed = 0;
    return id;
}

static char *mg_mangle_decl(RsModule *mod, int module, const char *name,
                            size_t len, size_t *out_len) {
    if (module == s_mg.root_module) {
        char *copy = mg_arena_copy(&mod->arena, name, len);
        *out_len = len;
        return copy;
    }
    char prefix[32];
    int n = snprintf(prefix, sizeof(prefix), "_rs_m%d__", module);
    size_t mlen = (size_t)n + len;
    char *mangled = (char *)rs_alloc(&mod->arena, mlen + 1);
    memcpy(mangled, prefix, (size_t)n);
    memcpy(mangled + n, name, len);
    mangled[mlen] = '\0';
    *out_len = mlen;
    return mangled;
}

/* Neither modules nor record structs introduce a value constructor. */
static bool mg_distinct_namespaces(int a, int b) {
    return ((a == RS_MG_ITEM_STRUCT || a == RS_MG_ITEM_MODULE) && b == RS_MG_ITEM_FN) ||
           ((b == RS_MG_ITEM_STRUCT || b == RS_MG_ITEM_MODULE) && a == RS_MG_ITEM_FN);
}

static void mg_add_decl(RsModule *mod, int module, const char *name, size_t len,
                        int kind, unsigned vis, int line, int col,
                        int target_module) {
    if (s_mg.item_count == s_mg.item_cap)
        s_mg.items = mg_grow(&mod->arena, s_mg.items, &s_mg.item_cap,
                             sizeof(*s_mg.items), line, col);
    for (int i = 0; i < s_mg.item_count; i++) {
        RsMgItem *item = &s_mg.items[i];
        if (item->home_module == module && item->origin == 0 &&
            !mg_distinct_namespaces(item->kind, kind) &&
            item->len == len && memcmp(item->name, name, len) == 0) {
            cf_micro_diag_error_at(line, col,
                                   "the name '%.*s' is defined multiple times in this module",
                                   (int)len, name);
        }
    }
    RsMgItem *item = &s_mg.items[s_mg.item_count++];
    memset(item, 0, sizeof(*item));
    item->name = mg_arena_copy(&mod->arena, name, len);
    item->len = len;
    item->kind = kind;
    item->vis = vis;
    item->home_module = module;
    item->target_module = target_module;
    item->origin = 0;
    item->line = line;
    item->col = col;
    if (kind != RS_MG_ITEM_MODULE) {
        item->mangled = mg_mangle_decl(mod, module, name, len, &item->mlen);
    }
}

static void mg_record_use(RsModule *mod, int module, unsigned pub_vis,
                          int is_glob, const char *const *segs,
                          const size_t *lens, size_t count, const char *alias,
                          size_t alias_len, int line, int col) {
    if (s_mg.use_count == s_mg.use_cap)
        s_mg.uses = mg_grow(&mod->arena, s_mg.uses, &s_mg.use_cap,
                             sizeof(*s_mg.uses), line, col);
    RsMgUse *use = &s_mg.uses[s_mg.use_count++];
    memset(use, 0, sizeof(*use));
    use->module = module;
    use->pub_vis = pub_vis;
    use->is_glob = is_glob;
    use->seg_count = count;
    for (size_t i = 0; i < count; i++) {
        use->segs[i] = mg_arena_copy(&mod->arena, segs[i], lens[i]);
        use->lens[i] = lens[i];
    }
    use->alias = mg_arena_copy(&mod->arena, alias ? alias : "", alias_len);
    use->alias_len = alias_len;
    use->line = line;
    use->col = col;
}

/* ------------------------------------------------------------------ */
/* Prescan token helpers                                               */
/* ------------------------------------------------------------------ */

typedef struct {
    const char *segs[RS_MG_MAX_PATH];
    size_t lens[RS_MG_MAX_PATH];
    size_t count;
} MgPath;

static RsTok *mcur(RsLexer *lex) {
    return &lex->cur;
}

static void madv(RsLexer *lex) {
    rs_lex_next(lex);
}

static int mmatch(RsLexer *lex, RsTokKind kind) {
    if (mcur(lex)->kind == kind) {
        madv(lex);
        return 1;
    }
    return 0;
}

static RsTok mexpect_tok(RsLexer *lex, RsTokKind kind, const char *what) {
    RsTok tok = *mcur(lex);
    if (tok.kind != kind)
        cf_micro_diag_error_at(tok.span.line, tok.span.col, "expected %s, got %s",
                               what, rs_tok_name(tok.kind));
    madv(lex);
    return tok;
}

static void mskip_braces(RsLexer *lex);
static void mskip_to_semi(RsLexer *lex);
static void mskip_item(RsLexer *lex);

static int mskip_attributes(RsLexer *lex, RsTok *path, bool *macro_use, bool *builtin, bool *exported, bool *prelude) {
    int enabled = 1;
    while (mcur(lex)->kind == RS_TOK_HASH) {
        madv(lex);
        bool inner = mmatch(lex, RS_TOK_BANG);
        if (mcur(lex)->kind != RS_TOK_LBRACKET)
            cf_micro_diag_error_at(mcur(lex)->span.line, mcur(lex)->span.col,
                                   "expected '[' after '#'");
        madv(lex);
        if (mcur(lex)->kind == RS_TOK_ID && mg_text_eq(mcur(lex)->text, mcur(lex)->text_len, "cfg")) {
            madv(lex);
            if (!rs_cfg_eval_attribute(lex)) enabled = 0;
            madv(lex);
            continue;
        }
        RsTok toks[4];
        size_t count = 0;
        int depth = 1;
        while (depth > 0) {
            if (mcur(lex)->kind == RS_TOK_EOF)
                cf_micro_diag_error_at(mcur(lex)->span.line, mcur(lex)->span.col,
                                       "unterminated attribute");
            if (mcur(lex)->kind == RS_TOK_LBRACKET) depth++;
            else if (mcur(lex)->kind == RS_TOK_RBRACKET) {
                depth--;
                if (depth == 0) {
                    madv(lex);
                    break;
                }
            }
            if (depth > 0 && count < sizeof(toks) / sizeof(toks[0]))
                toks[count++] = *mcur(lex);
            madv(lex);
        }
        if (path && inner && count == 1) {
            int crate = mg_module_crate(s_parse_module_id);
            if (crate >= 0 && s_parse_module_id == mg_crate_root_module(crate)) {
                RsMgCrate *c = &s_mg.crates[crate];
                if (mg_text_eq(toks[0].text, toks[0].text_len, "no_core")) c->no_core = true;
                if (mg_text_eq(toks[0].text, toks[0].text_len, "no_std")) c->no_std = true;
                if (mg_text_eq(toks[0].text, toks[0].text_len, "no_implicit_prelude"))
                    c->no_implicit_prelude = true;
            }
        }
        if (prelude && count == 1 && mg_text_eq(toks[0].text, toks[0].text_len, "prelude_import"))
            *prelude = true;
        if (exported && count && mg_text_eq(toks[0].text, toks[0].text_len, "macro_export"))
            *exported = true;
        if (builtin && count && mg_text_eq(toks[0].text, toks[0].text_len, "rustc_builtin_macro"))
            *builtin = true;
        if (macro_use && count == 1 && mg_text_eq(toks[0].text, toks[0].text_len, "macro_use"))
            *macro_use = true;
        if (path && count && mg_text_eq(toks[0].text, toks[0].text_len, "path")) {
            if (count != 3 || toks[1].kind != RS_TOK_EQ || toks[2].kind != RS_TOK_STR)
                cf_micro_diag_error_at(toks[0].span.line, toks[0].span.col,
                                       "expected #[path = \"file.rs\"]");
            *path = toks[2];
        }

    }
    return enabled;
}

/* An extern function with a body is an ordinary definition in the
 * module, unlike declarations inside an extern block. */
static bool mextern_fn(RsLexer *lex, bool *unsafe_fn, RsTok *abi) {
    RsLexer next = *lex;
    (void)mmatch(&next, RS_TOK_CONST);
    bool unsafe = mg_text_eq(mcur(&next)->text, mcur(&next)->text_len, "unsafe");
    if (unsafe) madv(&next);
    if (!mg_text_eq(mcur(&next)->text, mcur(&next)->text_len, "extern")) return false;
    madv(&next);
    if (mcur(&next)->kind != RS_TOK_STR) return false;
    RsTok convention = *mcur(&next);
    madv(&next);
    if (mcur(&next)->kind != RS_TOK_FN) return false;
    if (unsafe_fn) *unsafe_fn = unsafe;
    if (abi) *abi = convention;
    *lex = next;
    return true;
}

static void mextern_prefix(RsLexer *lex) {
    if (!mg_text_eq(mcur(lex)->text, mcur(lex)->text_len, "unsafe")) return;
    RsLexer next = *lex;
    madv(&next);
    if (mg_text_eq(mcur(&next)->text, mcur(&next)->text_len, "extern")) *lex = next;
}

static bool mforeign_safe(RsLexer *lex) {
    bool safe = mg_text_eq(mcur(lex)->text, mcur(lex)->text_len, "safe");
    if (safe || mg_text_eq(mcur(lex)->text, mcur(lex)->text_len, "unsafe")) madv(lex);
    return safe;
}

/* Const-qualified trait and impl items have the same runtime signatures. */
static void mconst_trait_or_impl(RsLexer *lex) {
    if (mcur(lex)->kind != RS_TOK_CONST) return;
    RsLexer next = *lex;
    madv(&next);
    RsLexer item = next;
    if (mg_text_eq(mcur(&item)->text, mcur(&item)->text_len, "unsafe")) madv(&item);
    if (mcur(&item)->kind == RS_TOK_TRAIT || mcur(&item)->kind == RS_TOK_IMPL)
        *lex = next;
}

static bool mtrait_qualifiers(RsLexer *lex, bool *is_auto) {
    RsLexer next = *lex;
    bool unsafe_item = mg_text_eq(mcur(&next)->text, mcur(&next)->text_len, "unsafe");
    if (unsafe_item) madv(&next);
    bool auto_item = mg_text_eq(mcur(&next)->text, mcur(&next)->text_len, "auto");
    if (auto_item) madv(&next);
    if (mcur(&next)->kind != RS_TOK_TRAIT &&
        (auto_item || mcur(&next)->kind != RS_TOK_IMPL)) return false;
    if (is_auto) *is_auto = auto_item;
    *lex = next;
    return unsafe_item;
}

static bool munsafe_fn(RsLexer *lex) {
    if (mcur(lex)->kind != RS_TOK_ID ||
        !mg_text_eq(mcur(lex)->text, mcur(lex)->text_len, "unsafe")) return false;
    RsLexer next = *lex;
    madv(&next);
    if (mcur(&next)->kind != RS_TOK_FN) return false;
    *lex = next;
    return true;
}

/* Collect async function names during module discovery. The parser
 * must still reject active definitions until Future lowering exists. */
static bool masync_fn(RsLexer *lex) {
    if (mcur(lex)->kind != RS_TOK_ID ||
        !mg_text_eq(mcur(lex)->text, mcur(lex)->text_len, "async")) return false;
    RsLexer next = *lex;
    madv(&next);
    if (mcur(&next)->kind != RS_TOK_FN && !munsafe_fn(&next)) return false;
    *lex = next;
    return true;
}

static void mskip_disabled_item(RsLexer *lex, RsTokKind kind) {
    if (kind == RS_TOK_MOD) {
        madv(lex);
        (void)mexpect_tok(lex, RS_TOK_ID, "module name");
        if (mmatch(lex, RS_TOK_SEMI)) return;
        if (mcur(lex)->kind == RS_TOK_LBRACE) {
            mskip_braces(lex);
            return;
        }
        cf_micro_diag_error_at(mcur(lex)->span.line, mcur(lex)->span.col,
                               "expected ';' or '{' after module name");
    }
    if (kind == RS_TOK_USE) {
        madv(lex);
        mskip_to_semi(lex);
        return;
    }
    if (kind == RS_TOK_FN || kind == RS_TOK_STRUCT || kind == RS_TOK_ENUM ||
        kind == RS_TOK_TRAIT || kind == RS_TOK_IMPL) {
        madv(lex);
        mskip_item(lex);
        return;
    }
    if (kind == RS_TOK_CONST) {
        madv(lex);
        if (mcur(lex)->kind == RS_TOK_FN || munsafe_fn(lex)) {
            madv(lex);
            mskip_item(lex);
        } else {
            mskip_to_semi(lex);
        }
        return;
    }
    if (kind == RS_TOK_ID &&
        (mg_text_eq(mcur(lex)->text, mcur(lex)->text_len, "static") ||
         mg_text_eq(mcur(lex)->text, mcur(lex)->text_len, "type"))) {
        madv(lex);
        mskip_to_semi(lex);
        return;
    }
    if (kind == RS_TOK_ID &&
        mg_text_eq(mcur(lex)->text, mcur(lex)->text_len, "extern")) {
        madv(lex);
        if (mcur(lex)->kind == RS_TOK_STR) madv(lex);
        if (mcur(lex)->kind == RS_TOK_LBRACE) mskip_braces(lex);
        else mskip_to_semi(lex);
        return;
    }
    if (kind == RS_TOK_ID &&
        mg_text_eq(mcur(lex)->text, mcur(lex)->text_len, "macro_rules")) {
        madv(lex);
        if (mmatch(lex, RS_TOK_BANG)) {
            if (mcur(lex)->kind == RS_TOK_ID) madv(lex);
        }
        mskip_item(lex);
        return;
    }
    if (kind == RS_TOK_ID &&
        mg_text_eq(mcur(lex)->text, mcur(lex)->text_len, "union")) {
        madv(lex);
        mskip_item(lex);
        return;
    }
    cf_micro_diag_error_at(mcur(lex)->span.line, mcur(lex)->span.col,
                           "unexpected token %s at module scope",
                           rs_tok_name(kind));
}

static unsigned mparse_visibility(RsLexer *lex, int module) {
    if (!mmatch(lex, RS_TOK_PUB)) return RS_MG_VIS_PRIVATE;
    if (!mmatch(lex, RS_TOK_LPAREN)) return RS_MG_VIS_PUB;
    bool path = mmatch(lex, RS_TOK_IN);
    int target = module;
    bool first = true;
    do {
        RsTok scope = mexpect_tok(lex, RS_TOK_ID, "visibility scope");
        if (first && mg_text_eq(scope.text, scope.text_len, "crate")) {
            target = mg_crate_root_module(mg_module_crate(module));
        } else if (mg_text_eq(scope.text, scope.text_len, "super")) {
            target = s_mg.modules[target]->parent;
        } else if (!first) {
            /* Walk only the ancestry of this item. A sibling is never
             * a valid pub(in ...) scope, even if it is already loaded. */
            int child = module;
            while (child >= 0 && s_mg.modules[child]->parent != target)
                child = s_mg.modules[child]->parent;
            if (child < 0 || s_mg.modules[child]->name_len != scope.text_len ||
                memcmp(s_mg.modules[child]->name, scope.text, scope.text_len))
                target = -1;
            else target = child;
        } else if (!mg_text_eq(scope.text, scope.text_len, "self")) {
            target = -1;
        }
        if (target < 0)
            cf_micro_diag_error_at(scope.span.line, scope.span.col,
                                   "visibility scope must be an ancestor module");
        first = false;
    } while (path && mmatch(lex, RS_TOK_COLONCOLON));
    mexpect_tok(lex, RS_TOK_RPAREN, "')' after visibility");
    return RS_MG_VIS_SCOPE + (unsigned)target;
}

static void mskip_braces(RsLexer *lex) {
    RsTok open = mexpect_tok(lex, RS_TOK_LBRACE, "'{'");
    (void)open;
    int depth = 1;
    while (depth > 0) {
        if (mcur(lex)->kind == RS_TOK_EOF)
            cf_micro_diag_error_at(mcur(lex)->span.line, mcur(lex)->span.col,
                                   "unterminated block");
        if (mcur(lex)->kind == RS_TOK_LBRACE) depth++;
        else if (mcur(lex)->kind == RS_TOK_RBRACE) depth--;
        madv(lex);
    }
}

/* Skip a function/struct/enum/trait/impl item: stop after its body block or
 * trailing semicolon. */
static void mskip_item(RsLexer *lex) {
    int paren = 0, bracket = 0, angles = 0;
    while (mcur(lex)->kind != RS_TOK_EOF) {
        RsTokKind k = mcur(lex)->kind;
        if (k == RS_TOK_LBRACE) {
            mskip_braces(lex);
            if (!paren && !bracket && !angles) return;
            continue; /* e.g. const N: usize = { 1 << 2 } */
        }
        if (!paren && !bracket) {
            if (k == RS_TOK_LT) angles++;
            else if (k == RS_TOK_SHL) angles += 2;
            else if (k == RS_TOK_GT && angles) angles--;
            else if (k == RS_TOK_SHR) angles = angles > 1 ? angles - 2 : 0;
        }
        if (paren == 0 && bracket == 0 && k == RS_TOK_SEMI) {
            madv(lex);
            return;
        }
        if (k == RS_TOK_LPAREN) paren++;
        else if (k == RS_TOK_RPAREN) paren--;
        else if (k == RS_TOK_LBRACKET) bracket++;
        else if (k == RS_TOK_RBRACKET) bracket--;
        madv(lex);
    }
    cf_micro_diag_error_at(mcur(lex)->span.line, mcur(lex)->span.col,
                           "unterminated item");
}

static void mskip_to_semi(RsLexer *lex) {
    int paren = 0, bracket = 0;
    while (mcur(lex)->kind != RS_TOK_EOF) {
        RsTokKind k = mcur(lex)->kind;
        if (paren == 0 && bracket == 0 && k == RS_TOK_SEMI) {
            madv(lex);
            return;
        }
        if (paren == 0 && bracket == 0 && k == RS_TOK_LBRACE) {
            mskip_braces(lex);
            continue;
        }
        if (k == RS_TOK_LPAREN) paren++;
        else if (k == RS_TOK_RPAREN) paren--;
        else if (k == RS_TOK_LBRACKET) bracket++;
        else if (k == RS_TOK_RBRACKET) bracket--;
        madv(lex);
    }
    cf_micro_diag_error_at(mcur(lex)->span.line, mcur(lex)->span.col,
                           "unterminated declaration");
}

static void mg_scan_module(RsModule *mod, int module_id);

static int mg_find_child_module(int parent, const char *name, size_t len);
static void mg_scan_module(RsModule *mod, int module_id);

static void mg_parse_use_branch(RsModule *mod, RsLexer *lex, int module,
                                unsigned use_vis, MgPath *prefix,
                                int use_line, int use_col) {
    size_t base = prefix->count;
    for (;;) {
        if (mcur(lex)->kind == RS_TOK_STAR) {
            if (prefix->count == 0)
                cf_micro_diag_error_at(mcur(lex)->span.line, mcur(lex)->span.col,
                                       "wildcard import needs a module path");
            mg_record_use(mod, module, use_vis, 1, prefix->segs, prefix->lens,
                          prefix->count, NULL, 0, use_line, use_col);
            madv(lex);
            return;
        }
        RsTok seg = mexpect_tok(lex, RS_TOK_ID, "identifier in use path");
        if (prefix->count >= RS_MG_MAX_PATH)
            cf_micro_diag_error_at(seg.span.line, seg.span.col,
                                   "use path is too long (max %d segments)",
                                   RS_MG_MAX_PATH);
        prefix->segs[prefix->count] = seg.text;
        prefix->lens[prefix->count] = seg.text_len;
        prefix->count++;
        if (!mmatch(lex, RS_TOK_COLONCOLON)) break;
        if (mcur(lex)->kind == RS_TOK_STAR) {
            mg_record_use(mod, module, use_vis, 1, prefix->segs, prefix->lens,
                          prefix->count, NULL, 0, use_line, use_col);
            madv(lex);
            return;
        }
        if (mcur(lex)->kind == RS_TOK_LBRACE) {
            madv(lex);
            if (mcur(lex)->kind == RS_TOK_RBRACE)
                cf_micro_diag_error_at(mcur(lex)->span.line, mcur(lex)->span.col,
                                       "empty use group");
            for (;;) {
                if (mcur(lex)->kind == RS_TOK_RBRACE) break;
                if (mcur(lex)->kind == RS_TOK_STAR) {
                    mg_record_use(mod, module, use_vis, 1, prefix->segs,
                                  prefix->lens, prefix->count, NULL, 0,
                                  use_line, use_col);
                    madv(lex);
                } else {
                    size_t saved_count = prefix->count;
                    mg_parse_use_branch(mod, lex, module, use_vis, prefix,
                                        use_line, use_col);
                    prefix->count = saved_count;
                }
                if (!mmatch(lex, RS_TOK_COMMA)) break;
                if (mcur(lex)->kind == RS_TOK_RBRACE) break;
            }
            mexpect_tok(lex, RS_TOK_RBRACE, "'}' after use group");
            return;
        }
        if (mcur(lex)->kind != RS_TOK_ID)
            cf_micro_diag_error_at(mcur(lex)->span.line, mcur(lex)->span.col,
                                   "expected identifier after '::'");
    }
    if (base && prefix->count == base + 1 &&
        mg_text_eq(prefix->segs[base], prefix->lens[base], "self"))
        prefix->count = base;
    const char *alias = prefix->segs[prefix->count - 1];
    size_t alias_len = prefix->lens[prefix->count - 1];
    if (mmatch(lex, RS_TOK_AS)) {
        RsTok at = mexpect_tok(lex, RS_TOK_ID, "alias identifier");
        alias = at.text;
        alias_len = at.text_len;
    }
    mg_record_use(mod, module, use_vis, 0, prefix->segs, prefix->lens,
                  prefix->count, alias, alias_len, use_line, use_col);
}

static void mg_scan_handle_mod(RsModule *mod, RsLexer *lex, int module,
                               unsigned vis, RsTok name, RsTok path) {
    RsMgModule *parent = s_mg.modules[module];
    const char *base = parent->dir;
    /* In an out-of-line module the attribute is relative to the file,
     * whereas inline modules introduce their own directory. */
    if (path.text && parent->parent >= 0 &&
        strcmp(parent->path, s_mg.modules[parent->parent]->path) != 0)
        base = mg_path_dirname(&mod->arena, parent->path);
    char *child_dir = path.text
        ? (path.text[0] == '/' ? mg_arena_copy(&mod->arena, path.text, path.text_len)
                              : mg_path_join(&mod->arena, base, path.text, path.text_len))
        : mg_path_join(&mod->arena, base, name.text, name.text_len);
    if (mmatch(lex, RS_TOK_SEMI)) {
        char *candidate = child_dir;
        if (!path.text) {
            size_t len = strlen(child_dir);
            candidate = rs_alloc(&mod->arena, len + 4);
            memcpy(candidate, child_dir, len);
            memcpy(candidate + len, ".rs", 4);
        }
        int ok = 0;
        char *source = mg_read_file(&mod->arena, candidate, name.span.line,
                                    name.span.col, "module file", &ok);
        if (!ok && !path.text) {
            char *modrs = mg_path_join(&mod->arena, child_dir, "mod.rs", 6);
            source = mg_read_file(&mod->arena, modrs, name.span.line,
                                  name.span.col, "module file", &ok);
            if (ok) candidate = modrs;
        }
        if (!ok)
            cf_micro_diag_error_at(name.span.line, name.span.col,
                                   "cannot open module file '%s'", candidate);
        if (path.text) child_dir = mg_path_dirname(&mod->arena, candidate);
        int child = mg_new_module(mod, module, parent->crate, name.text,
                                  name.text_len, child_dir, candidate, source,
                                  name.span.line, name.span.col);
        mg_add_decl(mod, module, name.text, name.text_len, RS_MG_ITEM_MODULE,
                    vis, name.span.line, name.span.col, child);
        mg_scan_module(mod, child);
        return;
    }
    if (mcur(lex)->kind == RS_TOK_LBRACE) {
        RsTok open = *mcur(lex);
        madv(lex);
        int depth = 1;
        size_t close_pos = 0;
        while (depth > 0) {
            if (mcur(lex)->kind == RS_TOK_EOF)
                cf_micro_diag_error_at(open.span.line, open.span.col,
                                       "unterminated inline module");
            if (mcur(lex)->kind == RS_TOK_LBRACE) depth++;
            else if (mcur(lex)->kind == RS_TOK_RBRACE) {
                depth--;
                if (depth == 0) {
                    close_pos = mcur(lex)->span.pos;
                    madv(lex);
                    break;
                }
            }
            madv(lex);
        }
        size_t content_start = open.span.pos + open.span.len;
        if (close_pos < content_start) close_pos = content_start;
        size_t prefix_lines = open.span.line > 1 ? (size_t)(open.span.line - 1) : 0;
        size_t content_len = close_pos - content_start;
        char *inline_src = (char *)rs_alloc(&mod->arena,
                                             prefix_lines + content_len + 1);
        memset(inline_src, '\n', prefix_lines);
        memcpy(inline_src + prefix_lines, parent->source + content_start,
               content_len);
        inline_src[prefix_lines + content_len] = '\0';
        int child = mg_new_module(mod, module, parent->crate, name.text,
                                  name.text_len, child_dir, parent->path,
                                  inline_src, name.span.line, name.span.col);
        mg_add_decl(mod, module, name.text, name.text_len, RS_MG_ITEM_MODULE,
                    vis, name.span.line, name.span.col, child);
        mg_scan_module(mod, child);
        return;
    }
    cf_micro_diag_error_at(mcur(lex)->span.line, mcur(lex)->span.col,
                           "expected ';' or '{' after module name");
}

static int mg_find_child_module(int parent, const char *name, size_t len) {
    for (int i = 0; i < s_mg.module_count; i++) {
        RsMgModule *m = s_mg.modules[i];
        if (m->parent == parent && m->name_len == len &&
            memcmp(m->name, name, len) == 0)
            return i;
    }
    return -1;
}

static const char *s_mg_diag_path = NULL;
static const char *s_mg_diag_source = NULL;

static void mg_expand_suffix(RsModule *mod, RsMgModule *module, RsLexer *lex) {
    /* Re-expand only the unscanned suffix. Existing token spans
     * still point to the arena-owned original prefix. */
    size_t pos = mcur(lex)->span.pos;
    const char *suffix = expand_macro_rules(module->source + pos, &mod->arena,
                                            &module->macros);
    if (suffix != module->source + pos) {
        char *joined = rs_alloc(&mod->arena, pos + strlen(suffix) + 1);
        memcpy(joined, module->source, pos);
        strcpy(joined + pos, suffix);
        module->source = lex->src = s_mg_diag_source = joined;
        cf_micro_diag_set_source("rust", module->path, joined);
        lex->pos = pos;
        lex->line = mcur(lex)->span.line;
        lex->col = mcur(lex)->span.col;
        madv(lex);
    }
}

static int mg_lookup_path(int from_module, const char *const *segs,
                          const size_t *lens, size_t count, RsMgResolved *out,
                          char *err, size_t errsz);
static int mg_visible(unsigned vis, int home, int from_module);

static bool mg_import_macro_from(RsModule *mod, RsMgUse *use, int target, bool through_glob) {
    size_t last = use->seg_count - 1;
    RsMacroScope *source = &s_mg.modules[target]->macros;
    RsMacroScope *dest = &s_mg.modules[use->module]->macros;
    RsMacroRule *rules = NULL;
    size_t n = dest->count;
    for (size_t i = 0; i < source->count; i++) {
        RsMacroRule rule = source->rules[i];
        if (rule.name_len != use->lens[last] ||
            memcmp(rule.name, use->segs[last], rule.name_len)) continue;
        if (last && (!rule.reexport || rule.owner != target || !mg_visible(rule.visibility, target, use->module)))
            continue;
        if (use->pub_vis == RS_MG_VIS_PUB && !rule.exported) continue;
        if (!last && rule.reexport && rule.owner == target &&
            rule.name_len == use->alias_len && !memcmp(rule.name, use->alias, rule.name_len))
            continue;
        if (!rules) {
            rules = rs_alloc(&mod->arena, (n + source->count) * sizeof(*rules));
            if (n) memcpy(rules, dest->rules, n * sizeof(*rules));
        }
        if (mg_text_eq(use->alias, use->alias_len, "_")) {
            use->has_macro = true;
            return false;
        }
        rule.name = use->alias;
        rule.name_len = use->alias_len;
        if (!rule.reexport) rule.def_crate = s_mg.modules[target]->crate;
        rule.owner = use->module;
        rule.visibility = use->pub_vis;
        rule.reexport = true;
        rules[n++] = rule;
    }
    if (!rules && last && !through_glob) {
        /* A private value or module may shadow another value, while a
         * public glob still supplies the macro namespace. */
        for (int i = 0; i < s_mg.use_count; i++) {
            RsMgUse *glob = &s_mg.uses[i];
            if (!glob->is_glob || glob->module != target ||
                !mg_visible(glob->pub_vis, target, use->module)) continue;
            RsMgResolved path;
            char err[192];
            if (mg_lookup_path(target, glob->segs, glob->lens, glob->seg_count,
                               &path, err, sizeof(err)) == 1 && path.kind == RS_MG_ITEM_MODULE &&
                mg_import_macro_from(mod, use, path.target_module, true)) return true;
        }
    }
    if (!rules) return false;
    dest->rules = rules;
    dest->count = n;
    use->has_macro = true;
    return true;
}

/* Macro bindings remain separate from value and type declarations. An
 * explicit use may bring both a normal item and a macro into scope. */
static bool mg_import_macro(RsModule *mod, RsMgUse *use) {
    if (use->is_glob || !use->seg_count) return false;
    size_t last = use->seg_count - 1;
    int target = use->module;
    if (last) {
        char err[192];
        RsMgResolved path;
        if (mg_lookup_path(use->module, use->segs, use->lens, last, &path,
                           err, sizeof(err)) != 1 || path.kind != RS_MG_ITEM_MODULE) return false;
        target = path.target_module;
    }
    return mg_import_macro_from(mod, use, target, false);
}

/* An enum provides an import scope for its variants. Retain the original
 * enum and variant names even if a use site renames a constructor. */
static void mg_scan_variants(RsModule *mod, int parent, RsLexer lex) {
    RsMgItem *type = &s_mg.items[s_mg.item_count - 1];
    RsMgModule *owner = s_mg.modules[parent];
    int scope = mg_new_module(mod, parent, owner->crate, "", 0, owner->dir,
                              owner->path, "", type->line, type->col);
    type->target_module = scope;
    const char *name = type->mangled;
    size_t len = type->mlen;
    while (mcur(&lex)->kind != RS_TOK_EOF && mcur(&lex)->kind != RS_TOK_LBRACE)
        madv(&lex);
    if (!mmatch(&lex, RS_TOK_LBRACE)) return;
    while (mcur(&lex)->kind != RS_TOK_RBRACE && mcur(&lex)->kind != RS_TOK_EOF) {
        int enabled = mskip_attributes(&lex, NULL, NULL, NULL, NULL, NULL);
        RsTok v = *mcur(&lex);
        if (v.kind != RS_TOK_ID) break;
        if (enabled) {
            mg_add_decl(mod, scope, v.text, v.text_len, RS_MG_ITEM_VARIANT,
                        RS_MG_VIS_PUB, v.span.line, v.span.col, -1);
            RsMgItem *item = &s_mg.items[s_mg.item_count - 1];
            item->variant = item->name;
            item->variant_len = item->len;
            item->mangled = name;
            item->mlen = len;
        }
        int depth = 0;
        while (mcur(&lex)->kind != RS_TOK_EOF) {
            RsTokKind kind = mcur(&lex)->kind;
            if (!depth && kind == RS_TOK_RBRACE) return;
            madv(&lex);
            if (!depth && kind == RS_TOK_COMMA) break;
            if (kind == RS_TOK_LPAREN || kind == RS_TOK_LBRACKET || kind == RS_TOK_LBRACE) depth++;
            if (kind == RS_TOK_RPAREN || kind == RS_TOK_RBRACKET || kind == RS_TOK_RBRACE) depth--;
        }
    }
}

static void mg_scan_module(RsModule *mod, int module_id) {
    int saved_module = s_parse_module_id;
    s_parse_module_id = module_id;
    RsMgModule *module = s_mg.modules[module_id];
    if (!module->pending && module->parent >= 0)
        module->macros = s_mg.modules[module->parent]->macros;
    module->macros.module = module_id;
    if (module->path && module->source)
        cf_micro_diag_set_source("rust", module->path, module->source);
    if (!module->pending)
        module->source = expand_macro_rules(module->source, &mod->arena, &module->macros);
    const char *prev_path = s_mg_diag_path;
    const char *prev_source = s_mg_diag_source;
    if (module->path && module->source) {
        s_mg_diag_path = module->path;
        s_mg_diag_source = module->source;
        cf_micro_diag_set_source("rust", module->path, module->source);
    }
    RsLexer lex;
    if (module->pending) {
        lex = *module->pending;
        module->pending = NULL;
        mg_expand_suffix(mod, module, &lex);
    } else rs_lex_init(&lex, module->source);
    size_t include_work = 0, include_count = 0;
    while (mcur(&lex)->kind != RS_TOK_EOF) {
        RsTok path = {0};
        bool macro_use = false;
        bool prelude = false;
        int attr_enabled = mskip_attributes(&lex, &path, &macro_use, NULL, NULL, &prelude);
        unsigned vis = mparse_visibility(&lex, module_id);
        if (!mextern_fn(&lex, NULL, NULL)) mextern_prefix(&lex);
        if (!masync_fn(&lex)) (void)munsafe_fn(&lex);
        mconst_trait_or_impl(&lex);
        (void)mtrait_qualifiers(&lex, NULL);
        RsTok tok = *mcur(&lex);
        if (!attr_enabled) {
            mskip_disabled_item(&lex, tok.kind);
            continue;
        }
        if (tok.kind == RS_TOK_ID && mg_text_eq(tok.text, tok.text_len, "include")) {
            madv(&lex);
            mexpect_tok(&lex, RS_TOK_BANG, "'!' after include");
            mexpect_tok(&lex, RS_TOK_LPAREN, "'(' after include!");
            RsTok file = mexpect_tok(&lex, RS_TOK_STR, "include! file path");
            (void)mmatch(&lex, RS_TOK_COMMA);
            mexpect_tok(&lex, RS_TOK_RPAREN, "')' after include! path");
            mexpect_tok(&lex, RS_TOK_SEMI, "';' after include! item");
            const char *dir = mg_path_dirname(&mod->arena, module->path);
            const char *filename = file.text[0] == '/'
                ? mg_arena_copy(&mod->arena, file.text, file.text_len)
                : mg_path_join(&mod->arena, dir, file.text, file.text_len);
            int ok = 0;
            char *items = mg_read_file(&mod->arena, filename, tok.span.line, tok.span.col,
                                       "include! file", &ok);
            if (!ok)
                cf_micro_diag_error_at(tok.span.line, tok.span.col,
                                       "cannot open include! file '%s'", filename);
            /* Re-scan inserted items in the current namespace. Keep the
             * preceding source alive for already recorded declarations. */
            size_t pos = tok.span.pos;
            const char *tail = module->source + mcur(&lex)->span.pos;
            size_t len = strlen(items);
            size_t bytes = pos + len + strlen(tail) + 2;
            if (++include_count > 128 || bytes > 64u * 1024u * 1024u - include_work ||
                !strcmp(filename, module->path))
                cf_micro_diag_error_at(tok.span.line, tok.span.col, "include! expansion limit exceeded");
            include_work += bytes;
            char *joined = rs_alloc(&mod->arena, bytes);
            memcpy(joined, module->source, pos);
            memcpy(joined + pos, items, len);
            joined[pos + len] = '\n';
            strcpy(joined + pos + len + 1, tail);
            const char *suffix = expand_macro_rules(joined + pos, &mod->arena, &module->macros);
            if (suffix != joined + pos) {
                char *expanded = rs_alloc(&mod->arena, pos + strlen(suffix) + 1);
                memcpy(expanded, joined, pos);
                strcpy(expanded + pos, suffix);
                joined = expanded;
            }
            module->source = lex.src = s_mg_diag_source = joined;
            cf_micro_diag_set_source("rust", module->path, joined);
            lex.pos = pos;
            lex.line = tok.span.line;
            lex.col = tok.span.col;
            madv(&lex);
            continue;
        }
        if (tok.kind == RS_TOK_FN) {
            madv(&lex);
            RsTok name = mexpect_tok(&lex, RS_TOK_ID, "function name");
            mg_add_decl(mod, module_id, name.text, name.text_len,
                        RS_MG_ITEM_FN, vis, name.span.line, name.span.col, -1);
            mskip_item(&lex);
            continue;
        }
        if (tok.kind == RS_TOK_STRUCT ||
            (tok.kind == RS_TOK_ID && mg_text_eq(tok.text, tok.text_len, "union"))) {
            madv(&lex);
            RsTok name = mexpect_tok(&lex, RS_TOK_ID, "struct name");
            bool ctor = mcur(&lex)->kind == RS_TOK_LPAREN || mcur(&lex)->kind == RS_TOK_SEMI;
            mg_add_decl(mod, module_id, name.text, name.text_len,
                        ctor ? RS_MG_ITEM_CTOR_STRUCT : RS_MG_ITEM_STRUCT, vis, name.span.line,
                        name.span.col, -1);
            mskip_item(&lex);
            continue;
        }
        if (tok.kind == RS_TOK_ENUM) {
            madv(&lex);
            RsTok name = mexpect_tok(&lex, RS_TOK_ID, "enum name");
            mg_add_decl(mod, module_id, name.text, name.text_len,
                        RS_MG_ITEM_ENUM, vis, name.span.line, name.span.col, -1);
            mg_scan_variants(mod, module_id, lex);
            mskip_item(&lex);
            continue;
        }
        if (tok.kind == RS_TOK_TRAIT) {
            madv(&lex);
            RsTok name = mexpect_tok(&lex, RS_TOK_ID, "trait name");
            mg_add_decl(mod, module_id, name.text, name.text_len,
                        RS_MG_ITEM_TRAIT, vis, name.span.line, name.span.col, -1);
            mskip_item(&lex);
            continue;
        }
        if (tok.kind == RS_TOK_IMPL) {
            madv(&lex);
            mskip_item(&lex);
            continue;
        }
        if (tok.kind == RS_TOK_CONST) {
            madv(&lex);
            if (mcur(&lex)->kind == RS_TOK_FN || munsafe_fn(&lex)) {
                madv(&lex);
                RsTok name = mexpect_tok(&lex, RS_TOK_ID, "function name");
                mg_add_decl(mod, module_id, name.text, name.text_len,
                            RS_MG_ITEM_FN, vis, name.span.line,
                            name.span.col, -1);
                mskip_item(&lex);
            } else {
                RsTok name = mexpect_tok(&lex, RS_TOK_ID, "constant name");
                if (!mg_text_eq(name.text, name.text_len, "_"))
                    mg_add_decl(mod, module_id, name.text, name.text_len,
                                RS_MG_ITEM_CONST, vis, name.span.line,
                                name.span.col, -1);
                mskip_to_semi(&lex);
            }
            continue;
        }
        if (tok.kind == RS_TOK_ID && mg_text_eq(tok.text, tok.text_len, "static")) {
            madv(&lex);
            (void)mmatch(&lex, RS_TOK_MUT);
            RsTok name = mexpect_tok(&lex, RS_TOK_ID, "static name");
            mg_add_decl(mod, module_id, name.text, name.text_len,
                        RS_MG_ITEM_CONST, vis, name.span.line, name.span.col, -1);
            mskip_to_semi(&lex);
            continue;
        }
        if (tok.kind == RS_TOK_ID && mg_text_eq(tok.text, tok.text_len, "type")) {
            madv(&lex);
            RsTok name = mexpect_tok(&lex, RS_TOK_ID, "type alias name");
            mg_add_decl(mod, module_id, name.text, name.text_len,
                        RS_MG_ITEM_ALIAS, vis, name.span.line, name.span.col, -1);
            if (mcur(&lex)->kind == RS_TOK_EQ) {
                RsMgItem *alias = &s_mg.items[s_mg.item_count - 1];
                alias->alias_source = rs_alloc(&mod->arena, sizeof(lex));
                *alias->alias_source = lex;
            }
            mskip_to_semi(&lex);
            continue;
        }
        if (prelude && tok.kind != RS_TOK_USE)
            cf_micro_diag_error_at(tok.span.line, tok.span.col, "prelude_import requires a use item");
        if (tok.kind == RS_TOK_USE) {
            madv(&lex);
            MgPath prefix;
            memset(&prefix, 0, sizeof(prefix));
            int first = s_mg.use_count;
            mg_parse_use_branch(mod, &lex, module_id, vis, &prefix,
                                tok.span.line, tok.span.col);
            mexpect_tok(&lex, RS_TOK_SEMI, "';' after use declaration");
            if (prelude) {
                if (module->parent >= 0 || s_mg.use_count != first + 1 || !s_mg.uses[first].is_glob)
                    cf_micro_diag_error_at(tok.span.line, tok.span.col, "expected a crate prelude glob");
                s_mg.crates[module->crate].prelude_use = first + 1;
            }
            bool imported = false;
            for (int i = first; i < s_mg.use_count; i++)
                imported |= mg_import_macro(mod, &s_mg.uses[i]);
            if (imported) mg_expand_suffix(mod, module, &lex);
            continue;
        }
        if (tok.kind == RS_TOK_MOD) {
            madv(&lex);
            RsTok name = mexpect_tok(&lex, RS_TOK_ID, "module name");
            int child = s_mg.module_count;
            mg_scan_handle_mod(mod, &lex, module_id, vis, name, path);
            if (macro_use && s_mg.modules[child]->macros.count > module->macros.count) {
                module->macros = s_mg.modules[child]->macros;
                module->macros.module = module_id;
                mg_expand_suffix(mod, module, &lex);
            }
            continue;
        }
        if (tok.kind == RS_TOK_ID && mg_text_eq(tok.text, tok.text_len, "extern")) {
            madv(&lex);
            if (mcur(&lex)->kind == RS_TOK_STR) {
                madv(&lex);
                mexpect_tok(&lex, RS_TOK_LBRACE, "extern block");
                while (!mmatch(&lex, RS_TOK_RBRACE)) {
                    int enabled = mskip_attributes(&lex, NULL, NULL, NULL, NULL, NULL);
                    unsigned access = mparse_visibility(&lex, module_id);
                    if (mg_text_eq(mcur(&lex)->text, mcur(&lex)->text_len, "type")) {
                        madv(&lex);
                        RsTok name = mexpect_tok(&lex, RS_TOK_ID, "foreign type name");
                        if (enabled)
                            mg_add_decl(mod, module_id, name.text, name.text_len,
                                        RS_MG_ITEM_STRUCT, access, name.span.line, name.span.col, -1);
                        mexpect_tok(&lex, RS_TOK_SEMI, "';' after foreign type");
                        continue;
                    }
                    (void)mforeign_safe(&lex);
                    if (mg_text_eq(mcur(&lex)->text, mcur(&lex)->text_len, "static")) {
                        madv(&lex);
                        (void)mmatch(&lex, RS_TOK_MUT);
                        RsTok name = mexpect_tok(&lex, RS_TOK_ID, "foreign static name");
                        mexpect_tok(&lex, RS_TOK_COLON, "':' after foreign static name");
                        if (enabled)
                            mg_add_decl(mod, module_id, name.text, name.text_len,
                                        RS_MG_ITEM_FOREIGN_STATIC, access, name.span.line, name.span.col, -1);
                        mskip_to_semi(&lex);
                        continue;
                    }
                    mexpect_tok(&lex, RS_TOK_FN, "foreign function");
                    RsTok name = mexpect_tok(&lex, RS_TOK_ID, "foreign function name");
                    if (enabled)
                        mg_add_decl(mod, module_id, name.text, name.text_len,
                                    RS_MG_ITEM_FN, access, name.span.line, name.span.col, -1);
                    mskip_to_semi(&lex);
                }
                continue;
            }
            if (mcur(&lex)->kind == RS_TOK_ID &&
                mg_text_eq(mcur(&lex)->text, mcur(&lex)->text_len, "crate")) {
                madv(&lex);
                RsTok cname = mexpect_tok(&lex, RS_TOK_ID, "crate name");
                int is_self = mg_text_eq(cname.text, cname.text_len, "self");
                int is_core = mg_text_eq(cname.text, cname.text_len, "core");
                int is_alloc = mg_text_eq(cname.text, cname.text_len, "alloc");
                if (is_alloc && (g_cf.cli_flags & CLI_VERILOG)) {
                    cf_micro_diag_error_at(
                        cname.span.line, cname.span.col,
                        "extern crate alloc is not supported with --verilog");
                }
                if (!is_self && !is_core && !is_alloc &&
                    mg_find_crate(cname.text, cname.text_len) < 0) {
                    cf_micro_diag_error_at(cname.span.line, cname.span.col,
                                           "unknown extern crate '%.*s'",
                                           (int)cname.text_len, cname.text);
                }
                RsTok alias = cname;
                if (mmatch(&lex, RS_TOK_AS))
                    alias = mexpect_tok(&lex, RS_TOK_ID, "crate alias");
                else if (is_self)
                    cf_micro_diag_error_at(cname.span.line, cname.span.col,
                                           "extern crate self requires an alias");
                int from = mg_module_crate(module_id);
                int dep = is_self ? from : mg_find_crate(cname.text, cname.text_len);
                if (dep >= 0 && !mg_text_eq(alias.text, alias.text_len, "_")) {
                    if (dep != from && !(s_mg.crates[from].deps_mask & (1UL << dep)))
                        cf_micro_diag_error_at(cname.span.line, cname.span.col,
                                               "crate '%.*s' is not a dependency",
                                               (int)cname.text_len, cname.text);
                    mg_add_decl(mod, module_id, alias.text, alias.text_len,
                                RS_MG_ITEM_MODULE, vis, alias.span.line, alias.span.col,
                                mg_crate_root_module(dep));
                }
                mexpect_tok(&lex, RS_TOK_SEMI, "';' after extern crate");
                continue;
            }
            cf_micro_diag_error_at(tok.span.line, tok.span.col,
                                   "unexpected token %s at module scope",
                                   rs_tok_name(tok.kind));
        }
        if (tok.kind == RS_TOK_ID && mg_text_eq(tok.text, tok.text_len, "macro_rules")) {
            madv(&lex);
            if (mmatch(&lex, RS_TOK_BANG)) {
                (void)mexpect_tok(&lex, RS_TOK_ID, "macro name");
                if (mcur(&lex)->kind == RS_TOK_LBRACE) {
                    mskip_braces(&lex);
                    continue;
                }
            }
            cf_micro_diag_error_at(tok.span.line, tok.span.col,
                                   "unsupported macro declaration at module scope");
        }
        if (tok.kind == RS_TOK_ID) {
            RsLexer next = lex;
            madv(&next);
            bool qualified = false;
            while (mmatch(&next, RS_TOK_COLONCOLON) && mcur(&next)->kind == RS_TOK_ID) {
                qualified = true;
                madv(&next);
            }
            if (mcur(&next)->kind == RS_TOK_BANG) {
                module->retry_path = qualified;
                /* A use may reference a sibling declared later. Save the
                 * cursor so already collected items are never redefined. */
                module->pending = rs_alloc(&mod->arena, sizeof(lex));
                *module->pending = lex;
                break;
            }
        }
        cf_micro_diag_error_at(tok.span.line, tok.span.col,
                               "unexpected token %s at module scope",
                               rs_tok_name(tok.kind));
    }
    s_parse_module_id = saved_module;
    s_mg_diag_path = prev_path;
    s_mg_diag_source = prev_source;
    if (prev_path && prev_source)
        cf_micro_diag_set_source("rust", prev_path, prev_source);
}

/* ------------------------------------------------------------------ */
/* Name resolution                                                     */
/* ------------------------------------------------------------------ */

static int mg_visible(unsigned vis, int home, int from_module) {
    if (vis == RS_MG_VIS_PUB) return 1;
    if (vis >= RS_MG_VIS_SCOPE) home = (int)(vis - RS_MG_VIS_SCOPE);
    return mg_is_descendant(from_module, home);
}

static int mg_lookup_scope_depth(int from_module, int module, const char *name,
                                 size_t len, RsMgResolved *out, bool call, int depth,
                                 char *err, size_t errsz) {
    if (depth > 16) return 0;
    RsMgItem *item = NULL;
    for (int i = 0; i < s_mg.item_count; i++) {
        RsMgItem *candidate = &s_mg.items[i];
        if (candidate->home_module != module || candidate->len != len ||
            memcmp(candidate->name, name, len)) continue;
        item = candidate;
        if ((item->kind == RS_MG_ITEM_FN) == call) break;
    }
    if (item) {
        if (!mg_visible(item->vis, item->home_module, from_module)) {
            if (out) memset(out, 0, sizeof(*out));
            if (err && errsz)
                snprintf(err, errsz, "item '%.*s' is private", (int)len, name);
            return -1;
        }
        if (out) {
            memset(out, 0, sizeof(*out));
            out->kind = item->kind == RS_MG_ITEM_CTOR_STRUCT ? RS_MG_ITEM_STRUCT : item->kind;
            out->mangled = item->mangled;
            out->mlen = item->mlen;
            out->variant = item->variant;
            out->variant_len = item->variant_len;
            out->target_module = item->target_module;
            out->home_module = item->home_module;
        }
        return 1;
    }
    /* Glob imports: only visible inside the importing module tree unless the
     * use itself was public. */
    for (int i = 0; i < s_mg.use_count; i++) {
        RsMgUse *use = &s_mg.uses[i];
        if (!use->is_glob || !use->resolved || use->module != module) continue;
        if (!mg_visible(use->pub_vis, module, from_module))
            continue;
        int found = mg_lookup_scope_depth(from_module, use->target_module, name,
                                          len, out, call, depth + 1, err, errsz);
        /* A private member of a glob source is not part of its exports.
         * Other glob sources may still supply a visible declaration. */
        if (found > 0) return found;
    }
    if (out) memset(out, 0, sizeof(*out));
    return 0;
}

/* Reuse the prelude exported by the selected source library. A crate's
 * own explicit prelude takes precedence, including inside core and std. */
static int mg_prelude_use(int crate) {
    const RsMgCrate *c = &s_mg.crates[crate];
    if (c->prelude_use) return c->prelude_use;
    if (c->no_core || c->no_implicit_prelude) return 0;
    int dep = c->no_std ? -1 : mg_find_crate("std", 3);
    if (dep < 0 || !(c->deps_mask & (1UL << dep))) dep = mg_find_crate("core", 4);
    if (dep < 0 || !(c->deps_mask & (1UL << dep))) return 0;
    return s_mg.crates[dep].prelude_use;
}

/* Resolve a path from from_module. Returns 1 on success, 0 when the path is
 * not a module/item path (the caller may try an associated-type prefix), and
 * -1 on a hard error (privacy or forbidden dependency). */
static int mg_lookup_path_kind(int from_module, const char *const *segs,
                          const size_t *lens, size_t count, RsMgResolved *out,
                          char *err, size_t errsz, bool call) {
    if (out) memset(out, 0, sizeof(*out));
    if (!count) return 0;
    int module = -1;
    size_t idx = 0;
    int crate = mg_module_crate(from_module);
    int root_module = mg_crate_root_module(crate);

    if (mg_text_eq(segs[0], lens[0], "crate")) {
        module = root_module;
        idx = 1;
    } else if (mg_text_eq(segs[0], lens[0], "self")) {
        module = from_module;
        idx = 1;
    } else if (mg_text_eq(segs[0], lens[0], "super")) {
        module = from_module;
        while (idx < count && mg_text_eq(segs[idx], lens[idx], "super")) {
            int parent = s_mg.modules[module]->parent;
            if (parent < 0) {
                snprintf(err, errsz, "'super' used at crate root");
                return -1;
            }
            module = parent;
            idx++;
        }
    } else {
        RsMgResolved first;
        int found = 0;
        for (const RsBlockImport *item = s_block_imports; item; item = item->next) {
            if (item->module == from_module && item->len == lens[0] &&
                !memcmp(item->name, segs[0], lens[0])) {
                first = item->target;
                found = 1;
                break;
            }
        }
        if (!found) found = mg_lookup_scope_depth(from_module, from_module, segs[0], lens[0],
                                    &first, call && count == 1, 0, err, errsz);
        int prelude_index = !found ? mg_prelude_use(crate) : 0;
        if (prelude_index) {
            RsMgUse *prelude = &s_mg.uses[prelude_index - 1];
            if (prelude->resolved && prelude->target_module != from_module) {
                int visible = mg_lookup_scope_depth(from_module, prelude->target_module,
                    segs[0], lens[0], &first, call && count == 1, 0, err, errsz);
                if (visible > 0) found = visible;
            }
        }
        if (found < 0) return -1;
        if (found > 0) {
            if (count == 1) {
                if (out) *out = first;
                return 1;
            }
            if (first.kind != RS_MG_ITEM_MODULE && first.kind != RS_MG_ITEM_ENUM) return 0;
            module = first.target_module;
            idx = 1;
        } else {
            int ci = -1;
            for (int i = 0; i < s_mg.crate_count; i++) {
                if (s_mg.crates[i].name_len == lens[0] &&
                    memcmp(s_mg.crates[i].name, segs[0], lens[0]) == 0) {
                    ci = i;
                    break;
                }
            }
            /* Root extern crate aliases enter the extern prelude. Only
             * consider actual crate roots, not arbitrary local modules. */
            if (ci < 0 && from_module != root_module) {
                for (int i = 0; i < s_mg.item_count; i++) {
                    const RsMgItem *item = &s_mg.items[i];
                    if (item->home_module != root_module || item->origin ||
                        item->kind != RS_MG_ITEM_MODULE || item->len != lens[0] ||
                        memcmp(item->name, segs[0], lens[0])) continue;
                    int candidate = mg_module_crate(item->target_module);
                    if (mg_crate_root_module(candidate) == item->target_module) ci = candidate;
                }
            }
            if (ci < 0) return 0;
            if (ci != crate && !(s_mg.crates[crate].deps_mask & (1UL << ci))) {
                if (err && errsz)
                    snprintf(err, errsz,
                             "crate '%.*s' is not a dependency of crate '%.*s'",
                             (int)lens[0], segs[0],
                             (int)s_mg.crates[crate].name_len,
                             s_mg.crates[crate].name);
                return -1;
            }
            module = s_mg.crates[ci].root_module;
            idx = 1;
        }
    }
    if (idx >= count) {
        if (out) {
            memset(out, 0, sizeof(*out));
            out->kind = RS_MG_ITEM_MODULE;
            out->target_module = module;
            out->home_module = module;
        }
        return 1;
    }
    for (; idx < count; idx++) {
        RsMgResolved item;
        int found = mg_lookup_scope_depth(from_module, module, segs[idx], lens[idx],
                                    &item, call && idx + 1 == count, 0, err, errsz);
        if (found <= 0) return found;
        if (idx + 1 == count) {
            if (out) *out = item;
            return 1;
        }
        if (item.kind != RS_MG_ITEM_MODULE && item.kind != RS_MG_ITEM_ENUM) return 0;
        module = item.target_module;
    }
    return 0;
}

static int mg_lookup_path(int from_module, const char *const *segs,
                          const size_t *lens, size_t count, RsMgResolved *out,
                          char *err, size_t errsz) {
    return mg_lookup_path_kind(from_module, segs, lens, count, out, err, errsz, false);
}

static void mg_add_import_alias(RsModule *mod, RsMgUse *use,
                                const RsMgResolved *target,
                                const char *alias, size_t alias_len) {
    for (int i = 0; i < s_mg.item_count; i++) {
        RsMgItem *item = &s_mg.items[i];
        if (item->home_module == use->module && item->len == alias_len &&
            !mg_distinct_namespaces(item->kind, target->kind) &&
            memcmp(item->name, alias, alias_len) == 0) {
            cf_micro_diag_error_at(use->line, use->col,
                                   "the name '%.*s' is defined multiple times in this module",
                                   (int)alias_len, alias);
        }
    }
    if (s_mg.item_count == s_mg.item_cap)
        s_mg.items = mg_grow(&mod->arena, s_mg.items, &s_mg.item_cap,
                             sizeof(*s_mg.items), use->line, use->col);
    RsMgItem *item = &s_mg.items[s_mg.item_count++];
    memset(item, 0, sizeof(*item));
    item->name = mg_arena_copy(&mod->arena, alias, alias_len);
    item->len = alias_len;
    item->mangled = target->mangled;
    item->mlen = target->mlen;
    item->kind = target->kind;
    item->variant = target->variant;
    item->variant_len = target->variant_len;
    item->target_module = target->kind == RS_MG_ITEM_MODULE || target->kind == RS_MG_ITEM_ENUM
                              ? target->target_module
                              : -1;
    item->home_module = use->module;
    item->origin = 1;
    item->vis = use->pub_vis ? use->pub_vis : RS_MG_VIS_PRIVATE;
    item->line = use->line;
    item->col = use->col;
}

static void mg_import_source(const RsMgUse *use) {
    RsMgModule *module = s_mg.modules[use->module];
    cf_micro_diag_set_source("rust", module->path, module->source);
}

static void mg_resolve_imports(RsModule *mod) {
    int remaining = s_mg.use_count;
    while (remaining > 0) {
        int progress = 0;
        RsMgUse *blocked = NULL;
        char blocked_error[192];
        for (int i = 0; i < s_mg.use_count; i++) {
            RsMgUse *use = &s_mg.uses[i];
            if (use->resolved) continue;
            mg_import_source(use);
            if (use->seg_count > 0 &&
                ((mg_text_eq(use->segs[0], use->lens[0], "core") &&
                  mg_find_crate("core", 4) < 0) ||
                 (mg_text_eq(use->segs[0], use->lens[0], "alloc") &&
                  mg_find_crate("alloc", 5) < 0 &&
                  !(g_cf.cli_flags & CLI_VERILOG)))) {
                use->resolved = 1;
                progress++;
                remaining--;
                continue;
            }
            char error[192];
            error[0] = '\0';
            RsMgResolved target;
            int rc = mg_lookup_path(use->module, use->segs, use->lens,
                                    use->seg_count, &target, error,
                                    sizeof(error));
            if (!rc && use->seg_count == 1 &&
                (rs_parse_type_name(use->segs[0], use->lens[0]) != RS_TY_INFER ||
                 mg_text_eq(use->segs[0], use->lens[0], "char") ||
                 mg_text_eq(use->segs[0], use->lens[0], "str"))) {
                target = (RsMgResolved){.kind = RS_MG_ITEM_PRIMITIVE,
                                        .mangled = use->segs[0], .mlen = use->lens[0]};
                rc = 1;
            }
            if (rc < 0 && !use->is_glob) {
                /* A private type-namespace item can coexist with a public
                 * function. Retry only the terminal value name. */
                RsMgResolved fn;
                char value_error[192];
                if (mg_lookup_path_kind(use->module, use->segs, use->lens, use->seg_count,
                                        &fn, value_error, sizeof(value_error), true) == 1 &&
                    fn.kind == RS_MG_ITEM_FN) {
                    target = fn;
                    rc = 1;
                }
            }
            if (rc <= 0 && !use->has_macro && mg_import_macro(mod, use))
                s_mg.modules[use->module]->late_macros = true;
            if (rc <= 0 && use->has_macro) {
                use->resolved = 1;
                progress++;
                remaining--;
                continue;
            }
            if (rc < 0) {
                /* A later reexport can supply a visible name in another
                 * namespace. Report privacy errors only at a fixed point. */
                if (!blocked) {
                    blocked = use;
                    snprintf(blocked_error, sizeof(blocked_error), "%s",
                             error[0] ? error : "invalid import");
                }
                continue;
            }
            if (rc == 0) continue;
            if (use->is_glob) {
                if (target.kind != RS_MG_ITEM_MODULE && target.kind != RS_MG_ITEM_ENUM) {
                    use->seg_count = 0; /* mark as hard error later */
                    snprintf(error, sizeof(error),
                             "cannot glob-import from a non-module item");
                    cf_micro_diag_error_at(use->line, use->col, "%s", error);
                }
                use->target_module = target.target_module;
                use->resolved = 1;
                progress++;
                remaining--;
                continue;
            }
            /* An anonymous import requires resolution and privacy checks
             * but does not bind the identifier _ in the module. */
            if (mg_text_eq(use->alias, use->alias_len, "_")) {
                use->resolved = 1;
                progress++;
                remaining--;
                continue;
            }
            mg_add_import_alias(mod, use, &target, use->alias, use->alias_len);
            if (target.kind == RS_MG_ITEM_STRUCT || target.kind == RS_MG_ITEM_MODULE) {
                RsMgResolved fn;
                if (mg_lookup_path_kind(use->module, use->segs, use->lens, use->seg_count,
                                        &fn, error, sizeof(error), true) == 1 && fn.kind == RS_MG_ITEM_FN)
                    mg_add_import_alias(mod, use, &fn, use->alias, use->alias_len);
            }
            use->resolved = 1;
            progress++;
            remaining--;
        }
        if (remaining > 0 && progress == 0) {
            if (blocked) {
                mg_import_source(blocked);
                cf_micro_diag_error_at(blocked->line, blocked->col, "%s", blocked_error);
            }
            RsMgUse *use = NULL;
            for (int i = 0; i < s_mg.use_count; i++) {
                if (!s_mg.uses[i].resolved) {
                    use = &s_mg.uses[i];
                    break;
                }
            }
            if (!use) break;
            mg_import_source(use);
            char pathbuf[160];
            size_t used = 0;
            pathbuf[0] = '\0';
            for (size_t j = 0; j < use->seg_count && used + 4 < sizeof(pathbuf); j++) {
                int n = snprintf(pathbuf + used, sizeof(pathbuf) - used, "%s%.*s",
                                 j ? "::" : "", (int)use->lens[j], use->segs[j]);
                if (n > 0) used += (size_t)n;
                if (used >= sizeof(pathbuf)) used = sizeof(pathbuf) - 1;
            }
            cf_micro_diag_error_at(use->line, use->col,
                                   "unresolved import '%s'", pathbuf);
        }
    }
    RsMgModule *root = s_mg.modules[s_mg.root_module];
    cf_micro_diag_set_source("rust", root->path, root->source);
}

static int mg_topo_crates(void) {
    int indegree[RS_MG_MAX_CRATES];
    int used[RS_MG_MAX_CRATES];
    memset(indegree, 0, sizeof(indegree));
    memset(used, 0, sizeof(used));
    /* Edge dep -> crate means dep must be parsed first. Compute in-degree of
     * each crate as its dependency count and emit crates with no pending deps. */
    for (int i = 0; i < s_mg.crate_count; i++) indegree[i] = 0;
    for (int i = 0; i < s_mg.crate_count; i++) {
        unsigned long mask = s_mg.crates[i].deps_mask;
        for (int j = 0; j < s_mg.crate_count; j++)
            if (mask & (1UL << j)) indegree[i]++;
    }
    int produced = 0;
    while (produced < s_mg.crate_count) {
        int pick = -1;
        for (int i = 0; i < s_mg.crate_count; i++) {
            if (!used[i] && indegree[i] == 0) {
                pick = i;
                break;
            }
        }
        if (pick < 0) return 0; /* cycle */
        used[pick] = 1;
        s_mg.order[produced++] = pick;
        for (int i = 0; i < s_mg.crate_count; i++) {
            if (!used[i] && (s_mg.crates[i].deps_mask & (1UL << pick)))
                indegree[i]--;
        }
    }
    return 1;
}

static void mg_resume_macros(RsModule *mod) {
    for (;;) {
        bool progress = false;
        RsMgModule *blocked = NULL;
        for (int id = 0; id < s_mg.module_count; id++) {
            RsMgModule *module = s_mg.modules[id];
            if (!module->pending) continue;
            bool imported = false;
            for (int i = 0; i < s_mg.use_count; i++) {
                RsMgUse *use = &s_mg.uses[i];
                if (use->module == id && !use->has_macro)
                    imported |= mg_import_macro(mod, use);
            }
            if (imported || module->retry_path) {
                const char *before = module->source;
                mg_scan_module(mod, id);
                if (module->pending && !strcmp(before, module->source)) {
                    module->retry_path = false;
                    if (!blocked) blocked = module;
                } else progress = true;
            } else if (!blocked) blocked = module;
        }
        if (progress) continue;
        if (blocked) {
            RsTok name = *mcur(blocked->pending);
            cf_micro_diag_set_source("rust", blocked->path, blocked->source);
            cf_micro_diag_error_at(name.span.line, name.span.col,
                                   "cannot expand item macro '%.*s!'",
                                   (int)name.text_len, name.text);
        }
        return;
    }
}

static void mg_finish_graph_scan(RsModule *mod) {
    int ok = mg_topo_crates();
    if (!ok)
        cf_micro_diag_error_at(1, 1, "dependency cycle between crates");
    (void)mod;
}

/* ------------------------------------------------------------------ */
/* Graph builders                                                      */
/* ------------------------------------------------------------------ */

static void mg_build_single(RsModule *mod, const char *source,
                            const char *path) {
    mg_reset();
    s_mg.crate_count = 1;
    RsMgCrate *crate = &s_mg.crates[0];
    crate->name = mg_arena_copy(&mod->arena, "main", 4);
    crate->name_len = 4;
    crate->deps_mask = 0;
    char *dir = mg_path_dirname(&mod->arena, path);
    int root = mg_new_module(mod, -1, 0, "main", 4, dir, path, source ? source : "", 1, 1);
    crate->root_module = root;
    s_mg.root_crate = 0;
    s_mg.root_module = root;
    s_mg.order[0] = 0;
    mg_scan_module(mod, root);
    mg_resume_macros(mod);
    mg_finish_graph_scan(mod);
}

static char *mg_trim_line(char *line) {
    size_t len = strlen(line);
    while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r' ||
                       line[len - 1] == ' ' || line[len - 1] == '\t'))
        line[--len] = '\0';
    return line;
}

static char *mg_next_word(char **cursor) {
    char *p = *cursor;
    while (*p == ' ' || *p == '\t') p++;
    if (!*p) {
        *cursor = p;
        return NULL;
    }
    char *start = p;
    while (*p && *p != ' ' && *p != '\t') p++;
    if (*p) *p++ = '\0';
    *cursor = p;
    return start;
}

typedef struct {
    char from[64];
    char to[64];
    int line;
} MgDepLine;

static void mg_build_graph(RsModule *mod, const char *graph_path,
                           const char *path_hint) {
    mg_reset();
    (void)path_hint;
    FILE *file = cf_safe_fopen(graph_path);
    if (!file)
        cf_micro_diag_error_at(1, 1, "cannot open crate graph '%s'", graph_path);
    char line[4096 + 128]; /* Full package path plus directive and crate name. */
    char root_name[64];
    root_name[0] = '\0';
    MgDepLine deps[128];
    int dep_count = 0;
    /* First pass: crate lines and dep lines are read in one go; crate lines
     * create root modules, then dep lines are resolved after all crates exist.
     * To keep it single-pass, store crate paths first. */
    typedef struct {
        char name[64];
        char *path;
        int root_module;
    } CrateLine;
    CrateLine crates[RS_MG_MAX_CRATES];
    int crate_lines = 0;
    while (fgets(line, sizeof(line), file)) {
        char *cursor = mg_trim_line(line);
        while (*cursor == ' ' || *cursor == '\t') cursor++;
        if (!*cursor || *cursor == '#') continue;
        char *keyword = mg_next_word(&cursor);
        if (!keyword) continue;
        if (!strcmp(keyword, "root")) {
            char *name = mg_next_word(&cursor);
            if (!name) continue;
            snprintf(root_name, sizeof(root_name), "%s", name);
            continue;
        }
        if (!strcmp(keyword, "crate")) {
            char *name = mg_next_word(&cursor);
            while (*cursor == ' ' || *cursor == '\t') cursor++;
            if (!name || !*cursor) continue;
            if (crate_lines >= RS_MG_MAX_CRATES) {
                fclose(file);
                cf_micro_diag_error_at(1, 1, "too many crates (max %d)",
                                       RS_MG_MAX_CRATES);
            }
            snprintf(crates[crate_lines].name,
                     sizeof(crates[crate_lines].name), "%s", name);
            crates[crate_lines].path = mg_arena_copy(&mod->arena, cursor, strlen(cursor));
            crates[crate_lines].root_module = -1;
            crate_lines++;
            continue;
        }
        if (!strcmp(keyword, "cfg")) {
            char *name = mg_next_word(&cursor);
            char *spec = mg_next_word(&cursor);
            int i = 0;
            while (name && i < crate_lines && strcmp(crates[i].name, name)) i++;
            if (!name || !spec || mg_next_word(&cursor) || i == crate_lines ||
                s_mg.crates[i].cfg_count >= RS_CFG_MAX_SPECS) {
                fclose(file);
                cf_micro_diag_error_at(1, 1, "invalid cfg line in crate graph");
            }
            RsMgCrate *crate = &s_mg.crates[i];
            crate->cfg[crate->cfg_count++] = mg_arena_copy(&mod->arena, spec, strlen(spec));
            continue;
        }
        if (!strcmp(keyword, "dep")) {
            char *from = mg_next_word(&cursor);
            char *to = mg_next_word(&cursor);
            if (!from || !to || dep_count >= 128) {
                fclose(file);
                cf_micro_diag_error_at(1, 1, "invalid dep line in crate graph");
            }
            memset(&deps[dep_count], 0, sizeof(deps[dep_count]));
            snprintf(deps[dep_count].from, sizeof(deps[dep_count].from), "%s", from);
            snprintf(deps[dep_count].to, sizeof(deps[dep_count].to), "%s", to);
            deps[dep_count].line = dep_count + 1;
            dep_count++;
            continue;
        }
        fclose(file);
        cf_micro_diag_error_at(1, 1, "unknown crate graph directive '%s'", keyword);
    }
    fclose(file);
    if (!crate_lines)
        cf_micro_diag_error_at(1, 1, "empty crate graph '%s'", graph_path);
    /* Validate crate names and create crate records + root modules. */
    s_mg.crate_count = crate_lines;
    for (int i = 0; i < crate_lines; i++) {
        const char *name = crates[i].name;
        if (!name[0] || !((name[0] >= 'a' && name[0] <= 'z') ||
                          (name[0] >= 'A' && name[0] <= 'Z') || name[0] == '_'))
            cf_micro_diag_error_at(1, 1, "invalid crate name '%s'", name);
        for (const char *p = name + 1; *p; p++) {
            if (!((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') ||
                  (*p >= '0' && *p <= '9') || *p == '_'))
                cf_micro_diag_error_at(1, 1, "invalid crate name '%s'", name);
        }
        for (int j = 0; j < i; j++)
            if (!strcmp(crates[j].name, name))
                cf_micro_diag_error_at(1, 1, "duplicate crate '%s'", name);
        RsMgCrate *crate = &s_mg.crates[i];
        crate->name = mg_arena_copy(&mod->arena, name, strlen(name));
        crate->name_len = strlen(name);
        crate->deps_mask = 0;
        crate->root_module = -1;
    }
    for (int i = 0; i < crate_lines; i++) {
        char *source = NULL;
        int ok = 0;
        source = mg_read_file(&mod->arena, crates[i].path, 1, 1, "crate source", &ok);
        if (!ok)
            cf_micro_diag_error_at(1, 1, "cannot open crate source '%s'",
                                   crates[i].path);
        char *dir = mg_path_dirname(&mod->arena, crates[i].path);
        int root = mg_new_module(mod, -1, i, crates[i].name,
                                 strlen(crates[i].name), dir, crates[i].path,
                                 source, 1, 1);
        s_mg.crates[i].root_module = root;
    }
    if (root_name[0]) {
        int rc = mg_find_crate(root_name, strlen(root_name));
        if (rc < 0)
            cf_micro_diag_error_at(1, 1, "root crate '%s' is not in the crate graph",
                                   root_name);
        s_mg.root_crate = rc;
    } else {
        /* Default to the last listed crate. */
        s_mg.root_crate = crate_lines - 1;
    }
    s_mg.root_module = s_mg.crates[s_mg.root_crate].root_module;
    for (int i = 0; i < dep_count; i++) {
        int from = -1, to = -1;
        for (int c = 0; c < crate_lines; c++) {
            if (!strcmp(crates[c].name, deps[i].from)) from = c;
            if (!strcmp(crates[c].name, deps[i].to)) to = c;
        }
        if (from < 0 || to < 0)
            cf_micro_diag_error_at(1, 1, "dep '%s %s' names an unknown crate",
                                   deps[i].from, deps[i].to);
        if (from == to)
            cf_micro_diag_error_at(1, 1, "crate '%s' cannot depend on itself",
                                   deps[i].from);
        s_mg.crates[from].deps_mask |= 1UL << to;
    }
    mg_finish_graph_scan(mod);
    for (int i = 0; i < crate_lines; i++)
        mg_scan_module(mod, s_mg.crates[s_mg.order[i]].root_module);
    mg_resume_macros(mod);
}
