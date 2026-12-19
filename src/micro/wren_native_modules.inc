/* Native dynamic Wren compile-time module loader.
 * Included by micro_wren_native.c after the shared parser.  Each module is
 * parsed into the shared arena and merged into one closed-world program.
 * Module bodies keep their top-level statement order; imports initialize
 * dependencies lazily once at runtime and copy imported values into per-module
 * slots, so cycles and re-exports follow upstream Wren semantics. */

#include "../../third_party/wren/src/optional/wren_opt_random.wren.inc"
#include "../../third_party/wren/src/optional/wren_opt_meta.wren.inc"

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

static char *wrn_mod_resolve(const char *importer, const char *module,
                             int line, int col) {
    (void)line;
    (void)col;
    if (strcmp(module, "random") == 0)
        return wrn_mod_strdup("random");
    if (strcmp(module, "meta") == 0)
        return wrn_mod_strdup("meta");
    char *resolved = cf_module_resolve(importer, module);
    if (!resolved) cf_die(0, "wren-native: out of memory loading modules");
    return resolved;
}

static char *wrn_mod_name_from_path(const char *path) {
    char *name = cf_module_name_from_path(path);
    if (!name) cf_die(0, "wren-native: out of memory loading modules");
    return name;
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

static void wrn_program_add_class(WProgram *p, WArena *a, WClass *c) {
    if (p->nclasses == p->capclasses) {
        int ncap = p->capclasses ? p->capclasses * 2 : 8;
        p->classes = (WClass **)w_array_grow(a, p->classes,
                                             (size_t)p->nclasses,
                                             (size_t)ncap, sizeof(WClass *));
        p->capclasses = ncap;
    }
    p->classes[p->nclasses++] = c;
}

static WModule *wrn_load_module(WrnModuleLoader *l, const char *module_name,
                                const char *source, bool is_root,
                                int line, int col);

static void wrn_mod_load_nested_imports_stmt(WrnModuleLoader *l, WModule *mod,
                                            WStmt *st);

static void wrn_mod_load_nested_imports_expr(WrnModuleLoader *l, WModule *mod,
                                             WExpr *e) {
    if (!e) return;
    switch (e->kind) {
        case WE_FN:
            if (e->as.fn)
                wrn_mod_load_nested_imports_stmt(l, mod, e->as.fn->body);
            break;
        case WE_ASSIGN:
        case WE_COMPOUND:
            wrn_mod_load_nested_imports_expr(l, mod, e->as.assign.target);
            wrn_mod_load_nested_imports_expr(l, mod, e->as.assign.value);
            break;
        case WE_BINARY:
            wrn_mod_load_nested_imports_expr(l, mod, e->as.binary.left);
            wrn_mod_load_nested_imports_expr(l, mod, e->as.binary.right);
            break;
        case WE_UNARY:
            wrn_mod_load_nested_imports_expr(l, mod, e->as.unary.operand);
            break;
        case WE_TERNARY:
            wrn_mod_load_nested_imports_expr(l, mod, e->as.ternary.cond);
            wrn_mod_load_nested_imports_expr(l, mod, e->as.ternary.then_e);
            wrn_mod_load_nested_imports_expr(l, mod, e->as.ternary.else_e);
            break;
        case WE_MEMBER:
            wrn_mod_load_nested_imports_expr(l, mod, e->as.member.obj);
            break;
        case WE_CALL:
            wrn_mod_load_nested_imports_expr(l, mod, e->as.call.callee);
            for (int i = 0; i < e->as.call.nargs; i++)
                wrn_mod_load_nested_imports_expr(l, mod, e->as.call.args[i]);
            break;
        case WE_LIST:
            for (int i = 0; i < e->as.list.count; i++)
                wrn_mod_load_nested_imports_expr(l, mod, e->as.list.items[i]);
            break;
        case WE_MAP:
            for (int i = 0; i < e->as.map.count; i++) {
                wrn_mod_load_nested_imports_expr(l, mod, e->as.map.keys[i]);
                wrn_mod_load_nested_imports_expr(l, mod, e->as.map.vals[i]);
            }
            break;
        case WE_INDEX:
            wrn_mod_load_nested_imports_expr(l, mod, e->as.index.obj);
            for (int i = 0; i < e->as.index.nindices; i++)
                wrn_mod_load_nested_imports_expr(l, mod, e->as.index.indices[i]);
            break;
        default:
            break;
    }
}

static void wrn_mod_load_nested_imports_stmt(WrnModuleLoader *l, WModule *mod,
                                            WStmt *st) {
    if (!st) return;
    switch (st->kind) {
        case WS_IMPORT: {
            if (!st->as.import.nested) return;
            char *dep_name = wrn_mod_resolve(mod->name, st->as.import.module,
                                             st->line, st->col);
            WModule *dep = wrn_load_module(l, dep_name, NULL, false,
                                           st->line, st->col);
            free(dep_name);
            st->as.import.native_dep = dep;
            return;
        }
        case WS_BLOCK:
            for (int i = 0; i < st->as.block.n; i++)
                wrn_mod_load_nested_imports_stmt(l, mod, st->as.block.items[i]);
            return;
        case WS_VAR:
            wrn_mod_load_nested_imports_expr(l, mod, st->as.var.init);
            return;
        case WS_EXPR:
            wrn_mod_load_nested_imports_expr(l, mod, st->as.expr.expr);
            return;
        case WS_IF:
            wrn_mod_load_nested_imports_expr(l, mod, st->as.ifs.cond);
            wrn_mod_load_nested_imports_stmt(l, mod, st->as.ifs.then_s);
            wrn_mod_load_nested_imports_stmt(l, mod, st->as.ifs.else_s);
            return;
        case WS_WHILE:
            wrn_mod_load_nested_imports_expr(l, mod, st->as.whiles.cond);
            wrn_mod_load_nested_imports_stmt(l, mod, st->as.whiles.body);
            return;
        case WS_FOR:
            if (st->as.fors.collection)
                wrn_mod_load_nested_imports_expr(l, mod, st->as.fors.iterable);
            else {
                wrn_mod_load_nested_imports_expr(l, mod, st->as.fors.start);
                wrn_mod_load_nested_imports_expr(l, mod, st->as.fors.end);
            }
            wrn_mod_load_nested_imports_stmt(l, mod, st->as.fors.body);
            return;
        case WS_RETURN:
            wrn_mod_load_nested_imports_expr(l, mod, st->as.ret);
            return;
        case WS_CLASS: {
            WClass *c = st->as.cls;
            if (!c) return;
            for (int i = 0; i < c->nmethods; i++) {
                wrn_mod_load_nested_imports_expr(l, mod, c->methods[i].getter_expr);
                wrn_mod_load_nested_imports_stmt(l, mod, c->methods[i].body);
            }
            return;
        }
        default:
            return;
    }
}

static void wrn_mod_load_nested_imports(WrnModuleLoader *l, WModule *mod,
                                        WStmt *st) {
    wrn_mod_load_nested_imports_stmt(l, mod, st);
}

static WModule *wrn_load_module(WrnModuleLoader *l, const char *module_name,
                                const char *source, bool is_root,
                                int line, int col) {
    WModule *existing = wrn_mod_registry_find(l, module_name);
    if (existing) return existing; /* cyclic imports reuse the loaded module */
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
        if (strcmp(module_name, "random") == 0) {
            source = randomModuleSource;
        } else if (strcmp(module_name, "meta") == 0) {
            source = metaModuleSource;
        } else {
            owned_source = cf_module_read_file(module_name, NULL);
            if (!owned_source) {
                mod->native_load_failed = true;
                mod->state = 1;
                wrn_program_add_module(l->program, l->arena, mod);
                return mod;
            }
            source = owned_source;
        }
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
        if (!is_root && strcmp(module_name, "random") == 0 &&
            strcmp(c->name, "Random") == 0)
            c->native_kind = WRN_CLASS_NATIVE_RANDOM;
        if (!is_root && strcmp(module_name, "meta") == 0 &&
            strcmp(c->name, "Meta") == 0)
            c->native_kind = WRN_CLASS_NATIVE_META;
        wrn_mod_add_class(mod, l->arena, c);
        wrn_program_add_class(l->program, l->arena, c);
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
        wrn_mod_add_top(mod, l->arena, st);
        if (st->kind != WS_IMPORT) continue;
        char *dep_name = wrn_mod_resolve(mod->name, st->as.import.module,
                                         st->line, st->col);
        WModule *dep = wrn_load_module(l, dep_name, NULL, false, st->line, st->col);
        free(dep_name);
        st->as.import.native_dep = dep;
        for (int k = 0; k < st->as.import.nnames; k++) {
            const char *local_name = st->as.import.names[k].local_name;
            for (int q = 0; q < mod->nimports; q++) {
                if (mod->imports[q].local_name &&
                    strcmp(mod->imports[q].local_name, local_name) == 0)
                    w_error(st->line, st->col,
                            "module variable '%s' is already defined", local_name);
            }
            WImport imp;
            memset(&imp, 0, sizeof(imp));
            imp.module = dep;
            imp.module_spec = st->as.import.module;
            imp.source_name = st->as.import.names[k].source_name;
            imp.local_name = st->as.import.names[k].local_name;
            imp.line = st->line;
            imp.col = st->col;
            st->as.import.names[k].native_import_index = mod->nimports;
            wrn_mod_add_import(mod, l->arena, imp);
        }
    }
    for (int i = 0; i < tp->ntop; i++)
        wrn_mod_load_nested_imports(l, mod, tp->top[i]);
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
    program->root = root;
    free(root_name);
    return root;
}
