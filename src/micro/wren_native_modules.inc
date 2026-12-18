/* Native dynamic Wren compile-time module loader.
 * Included by micro_wren_native.c after the shared parser.  Each module is
 * parsed into the shared arena, its classes/closures are merged into one
 * closed-world program, and modules are ordered dependencies-first for
 * one-time initialization in main(). */

typedef struct WrnModuleLoader {
    WArena *arena;
    WProgram *program;
    WModule **registry;
    int nregistry, capregistry;
} WrnModuleLoader;

static char *wrn_mod_strdup(const char *s) {
    size_t n = strlen(s);
    char *p = (char *)malloc(n + 1);
    if (!p) cf_die(0, "wren-native: out of memory loading modules");
    memcpy(p, s, n + 1);
    return p;
}

static char *wrn_mod_normalize_path(const char *path) {
    size_t len = strlen(path);
    bool absolute = len > 0 && path[0] == '/';
    char *copy = wrn_mod_strdup(path);
    char **parts = (char **)malloc((len / 2 + 2) * sizeof(char *));
    if (!parts) cf_die(0, "wren-native: out of memory loading modules");
    int nparts = 0;
    char *p = copy;
    while (*p) {
        while (*p == '/') p++;
        if (!*p) break;
        char *start = p;
        while (*p && *p != '/') p++;
        if (*p) *p++ = '\0';
        if (strcmp(start, ".") == 0) continue;
        if (strcmp(start, "..") == 0) {
            if (nparts > 0 && strcmp(parts[nparts - 1], "..") != 0) {
                nparts--;
                continue;
            }
            if (absolute) continue;
        }
        parts[nparts++] = start;
    }
    size_t outlen = absolute ? 1u : 0u;
    for (int i = 0; i < nparts; i++) outlen += strlen(parts[i]) + (i ? 1u : 0u);
    if (outlen == 0) outlen = 1;
    char *out = (char *)malloc(outlen + 1);
    if (!out) cf_die(0, "wren-native: out of memory loading modules");
    char *w = out;
    if (absolute) *w++ = '/';
    for (int i = 0; i < nparts; i++) {
        if (i) *w++ = '/';
        size_t n = strlen(parts[i]);
        memcpy(w, parts[i], n);
        w += n;
    }
    if (w == out) *w++ = '.';
    *w = '\0';
    free(parts);
    free(copy);
    return out;
}

static char *wrn_mod_join(const char *importer, const char *module) {
    size_t mlen = strlen(module);
    const char *slash = NULL;
    for (const char *p = importer; *p; p++) {
        if (*p == '/') slash = p;
    }
    size_t dlen = slash ? (size_t)(slash - importer) : 0u;
    if (dlen == 0) dlen = 1;
    char *joined = (char *)malloc(dlen + 1 + mlen + 1);
    if (!joined) cf_die(0, "wren-native: out of memory loading modules");
    if (slash) memcpy(joined, importer, dlen);
    else joined[0] = '.';
    joined[dlen] = '/';
    memcpy(joined + dlen + 1, module, mlen + 1);
    char *normalized = wrn_mod_normalize_path(joined);
    free(joined);
    return normalized;
}

static char *wrn_mod_relative_path(char *path) {
    if (!path || path[0] == '/' || path[0] == '.') return path;
    size_t n = strlen(path);
    char *prefixed = (char *)malloc(n + 3);
    if (!prefixed) cf_die(0, "wren-native: out of memory loading modules");
    prefixed[0] = '.';
    prefixed[1] = '/';
    memcpy(prefixed + 2, path, n + 1);
    free(path);
    return prefixed;
}

static char *wrn_mod_resolve(const char *importer, const char *module,
                             int line, int col) {
    if (strcmp(module, "random") == 0 || strcmp(module, "meta") == 0)
        w_error(line, col,
                "built-in module '%s' is not available in the native profile",
                module);
    if (module[0] == '/') return wrn_mod_normalize_path(module);
    bool relative = module[0] == '.' &&
                    (module[1] == '/' || ((module[1] == '.') && (module[2] == '/')));
    if (!relative) {
        if (!importer || !strchr(importer, '/')) return wrn_mod_strdup(module);
    }
    return wrn_mod_relative_path(wrn_mod_join(importer, module));
}

static char *wrn_mod_name_from_path(const char *path) {
    const char *raw = path ? path : "main";
    size_t rawlen = strlen(raw);
    if (rawlen >= 5 && strcmp(raw + rawlen - 5, ".wren") == 0) rawlen -= 5;
    bool already_relative = rawlen >= 2 && raw[0] == '.' &&
                            (raw[1] == '/' ||
                             (raw[1] == '.' && rawlen >= 3 && raw[2] == '/'));
    bool absolute = rawlen > 0 && raw[0] == '/';
    size_t prefix = (!absolute && !already_relative) ? 2u : 0u;
    char *name = (char *)malloc(prefix + rawlen + 1);
    if (!name) cf_die(0, "wren-native: out of memory loading modules");
    if (prefix) {
        name[0] = '.';
        name[1] = '/';
    }
    memcpy(name + prefix, raw, rawlen);
    name[prefix + rawlen] = '\0';
    return name;
}

static char *wrn_mod_read_file(const char *module_name, size_t *out_len,
                               int line, int col) {
    size_t n = strlen(module_name);
    bool has_ext = n >= 5 && strcmp(module_name + n - 5, ".wren") == 0;
    char *path = (char *)malloc(n + 6);
    if (!path) cf_die(0, "wren-native: out of memory loading modules");
    memcpy(path, module_name, n);
    if (!has_ext) memcpy(path + n, ".wren", 6);
    else path[n] = '\0';
    FILE *f = fopen(path, "rb");
    if (!f) {
        w_error(line, col, "cannot import module '%s': cannot open '%s'",
                module_name, path);
    }
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        w_error(line, col, "cannot read module file '%s'", path);
    }
    long size = ftell(f);
    if (size < 0 || fseek(f, 0, SEEK_SET) != 0) {
        fclose(f);
        w_error(line, col, "cannot read module file '%s'", path);
    }
    char *buf = (char *)malloc((size_t)size + 1);
    if (!buf) cf_die(0, "wren-native: out of memory loading modules");
    size_t got = fread(buf, 1, (size_t)size, f);
    fclose(f);
    if (got != (size_t)size) {
        free(buf);
        w_error(line, col, "cannot read module file '%s'", path);
    }
    buf[got] = '\0';
    if (out_len) *out_len = got;
    free(path);
    return buf;
}

static void wrn_mod_add_class(WModule *m, WArena *a, WClass *c) {
    if (m->nclasses == m->capclasses) {
        int ncap = m->capclasses ? m->capclasses * 2 : 8;
        m->classes = (WClass **)w_array_grow(a, m->classes,
                                             (size_t)m->nclasses,
                                             (size_t)ncap, sizeof(WClass *));
        m->capclasses = ncap;
    }
    m->classes[m->nclasses++] = c;
}

static void wrn_mod_add_top(WModule *m, WArena *a, WStmt *st) {
    if (m->ntop == m->captop) {
        int ncap = m->captop ? m->captop * 2 : 8;
        m->top = (WStmt **)w_array_grow(a, m->top, (size_t)m->ntop,
                                        (size_t)ncap, sizeof(WStmt *));
        m->captop = ncap;
    }
    m->top[m->ntop++] = st;
}

static void wrn_mod_add_import(WModule *m, WArena *a, WImport imp) {
    if (m->nimports == m->capimports) {
        int ncap = m->capimports ? m->capimports * 2 : 8;
        m->imports = (WImport *)w_array_grow(a, m->imports,
                                             (size_t)m->nimports,
                                             (size_t)ncap, sizeof(WImport));
        m->capimports = ncap;
    }
    m->imports[m->nimports++] = imp;
}

static void wrn_program_add_module(WProgram *p, WArena *a, WModule *m) {
    if (p->nmodules == p->capmodules) {
        int ncap = p->capmodules ? p->capmodules * 2 : 4;
        p->modules = (WModule **)w_array_grow(a, p->modules,
                                              (size_t)p->nmodules,
                                              (size_t)ncap, sizeof(WModule *));
        p->capmodules = ncap;
    }
    p->modules[p->nmodules++] = m;
}

static WModule *wrn_mod_registry_find(WrnModuleLoader *l, const char *name) {
    for (int i = 0; i < l->nregistry; i++) {
        if (strcmp(l->registry[i]->name, name) == 0) return l->registry[i];
    }
    return NULL;
}

static WModule *wrn_load_module(WrnModuleLoader *l, const char *module_name,
                                const char *source, bool is_root,
                                int line, int col) {
    WModule *existing = wrn_mod_registry_find(l, module_name);
    if (existing) {
        if (existing->state == 0)
            w_error(line, col, "cyclic import involving module '%s'", module_name);
        return existing;
    }
    WModule *mod = (WModule *)w_alloc(l->arena, sizeof(*mod));
    mod->name = wrn_mod_strdup(module_name);
    mod->path = mod->name;
    mod->state = 0;
    if (l->nregistry == l->capregistry) {
        int ncap = l->capregistry ? l->capregistry * 2 : 8;
        l->registry = (WModule **)w_array_grow(l->arena, l->registry,
                                               (size_t)l->nregistry,
                                               (size_t)ncap, sizeof(WModule *));
        l->capregistry = ncap;
    }
    l->registry[l->nregistry++] = mod;

    char *owned_source = NULL;
    if (!is_root) {
        owned_source = wrn_mod_read_file(module_name, NULL, line, col);
        source = owned_source;
    }
    int next_local = l->program->next_local_id;
    int next_method = l->program->next_method_id;
    int next_closure = l->program->next_closure_id;
    int next_class = l->program->next_class_id;
    WProgram *tp = w_parse_seeded(source, l->arena, true,
                                  &next_local, &next_method,
                                  &next_closure, &next_class);
    l->program->next_local_id = next_local;
    l->program->next_method_id = next_method;
    l->program->next_closure_id = next_closure;
    l->program->next_class_id = next_class;
    if (owned_source) free(owned_source);

    for (int i = 0; i < tp->nclasses; i++) {
        WClass *c = tp->classes[i];
        c->module = mod;
        wrn_mod_add_class(mod, l->arena, c);
        if (l->program->nclasses == l->program->capclasses) {
            int ncap = l->program->capclasses ? l->program->capclasses * 2 : 8;
            l->program->classes = (WClass **)w_array_grow(l->arena,
                                                          l->program->classes,
                                                          (size_t)l->program->nclasses,
                                                          (size_t)ncap,
                                                          sizeof(WClass *));
            l->program->capclasses = ncap;
        }
        l->program->classes[l->program->nclasses++] = c;
    }
    for (int i = 0; i < tp->nclosures; i++) {
        WClosure *cl = tp->closures[i];
        if (l->program->nclosures == l->program->capclosures) {
            int ncap = l->program->capclosures ? l->program->capclosures * 2 : 8;
            l->program->closures = (WClosure **)w_array_grow(l->arena,
                                                             l->program->closures,
                                                             (size_t)l->program->nclosures,
                                                             (size_t)ncap,
                                                             sizeof(WClosure *));
            l->program->capclosures = ncap;
        }
        l->program->closures[l->program->nclosures++] = cl;
    }

    for (int i = 0; i < tp->ntop; i++) {
        WStmt *st = tp->top[i];
        if (st->kind == WS_CLASS) continue;
        if (st->kind != WS_IMPORT) {
            wrn_mod_add_top(mod, l->arena, st);
            continue;
        }
        char *dep_name = wrn_mod_resolve(mod->name, st->as.import.module,
                                         st->line, st->col);
        WModule *dep = wrn_load_module(l, dep_name, NULL, false, st->line, st->col);
        free(dep_name);
        for (int k = 0; k < st->as.import.nnames; k++) {
            const char *local_name = st->as.import.names[k].local_name;
            for (int q = 0; q < mod->nimports; q++) {
                if (mod->imports[q].local_name &&
                    strcmp(mod->imports[q].local_name, local_name) == 0)
                    w_error(st->line, st->col,
                            "module variable '%s' is already defined", local_name);
            }
            WImport imp;
            imp.module = dep;
            imp.module_spec = st->as.import.module;
            imp.source_name = st->as.import.names[k].source_name;
            imp.local_name = st->as.import.names[k].local_name;
            wrn_mod_add_import(mod, l->arena, imp);
        }
    }
    mod->state = 1;
    wrn_program_add_module(l->program, l->arena, mod);
    return mod;
}

static WModule *wrn_load_modules(WProgram *program, WArena *arena,
                                 const char *source, const char *path) {
    WrnModuleLoader loader;
    memset(&loader, 0, sizeof(loader));
    loader.arena = arena;
    loader.program = program;
    char *root_name = wrn_mod_name_from_path(path);
    WModule *root = wrn_load_module(&loader, root_name, source, true, 1, 1);
    free(root_name);
    return root;
}
