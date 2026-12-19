/* Native dynamic Wren profile: closed-world semantic setup and name binding.
 * Included by micro_wren_native.c after wren_lexer.inc / wren_parser.inc. */

typedef struct WrnInfo {
    WProgram *program;
    char **symbols;
    int nsymbols, capsymbols;
    WLocal **globals;
    int nglobals, capglobals;
    int tostring_sym;
} WrnInfo;

typedef struct WrnScope {
    struct WrnScope *parent;
    WLocal **items;
    int n, cap;
    int native_saved_nlocals;
} WrnScope;

typedef struct WrnSema {
    WArena *arena;
    WrnInfo *info;
    WModule *current_module;
    WClass *current_class;
    WMethod *current_method;
    WClosure *current_closure;
    void *current_fn;       /* WMethod* / WClosure* owning current locals */
    WrnScope *scope;
    int loop_depth;
    int native_nlocals;
} WrnSema;

static char *wrns_fmt(WArena *a, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    va_list copy;
    va_copy(copy, ap);
    int n = vsnprintf(NULL, 0, fmt, copy);
    va_end(copy);
    if (n < 0) {
        va_end(ap);
        cf_die(0, "wren-native: internal format failure");
    }
    char *p = (char *)w_alloc(a, (size_t)n + 1);
    vsnprintf(p, (size_t)n + 1, fmt, ap);
    va_end(ap);
    return p;
}

static int wrn_intern_symbol(WArena *a, WrnInfo *info, char kind,
                             const char *name, int argc) {
    char *key = (kind == 'g') ? wrns_fmt(a, "g:%s", name)
                              : (kind == 's') ? wrns_fmt(a, "s:%s", name)
                                              : wrns_fmt(a, "m:%s/%d", name, argc);
    for (int i = 0; i < info->nsymbols; i++) {
        if (strcmp(info->symbols[i], key) == 0) return i;
    }
    if (info->nsymbols == info->capsymbols) {
        int ncap = info->capsymbols ? info->capsymbols * 2 : 32;
        info->symbols = (char **)w_array_grow(a, info->symbols,
                                              (size_t)info->nsymbols,
                                              (size_t)ncap, sizeof(char *));
        info->capsymbols = ncap;
    }
    info->symbols[info->nsymbols] = key;
    return info->nsymbols++;
}

static int wrn_method_symbol(WArena *a, WrnInfo *info, const char *name, int argc) {
    return wrn_intern_symbol(a, info, 'm', name, argc);
}

static int wrn_getter_symbol(WArena *a, WrnInfo *info, const char *name) {
    return wrn_intern_symbol(a, info, 'g', name, 0);
}

static int wrn_setter_symbol(WArena *a, WrnInfo *info, const char *name) {
    return wrn_intern_symbol(a, info, 's', name, 0);
}

static void wrns_push_global(WrnSema *s, WModule *mod, WLocal *l) {
    WrnInfo *info = s->info;
    if (mod->nglobals == mod->capglobals) {
        int ncap = mod->capglobals ? mod->capglobals * 2 : 8;
        mod->globals = (WLocal **)w_array_grow(s->arena, mod->globals,
                                               (size_t)mod->nglobals,
                                               (size_t)ncap, sizeof(WLocal *));
        mod->capglobals = ncap;
    }
    mod->globals[mod->nglobals++] = l;
    if (info->nglobals == info->capglobals) {
        int ncap = info->capglobals ? info->capglobals * 2 : 16;
        info->globals = (WLocal **)w_array_grow(s->arena, info->globals,
                                                (size_t)info->nglobals,
                                                (size_t)ncap, sizeof(WLocal *));
        info->capglobals = ncap;
    }
    l->is_global = true;
    info->globals[info->nglobals++] = l;
}

static void wrns_add_global(WrnSema *s, WModule *mod, WLocal *l) {
    for (int i = 0; i < mod->nglobals; i++) {
        if (strcmp(mod->globals[i]->name, l->name) == 0)
            w_error(l->line, l->col, "duplicate module variable '%s'", l->name);
    }
    wrns_push_global(s, mod, l);
}

static WLocal *wrns_new_module_local(WrnSema *s, const char *name,
                                     int line, int col) {
    WLocal *l = (WLocal *)w_alloc(s->arena, sizeof(*l));
    memset(l, 0, sizeof(*l));
    l->name = w_strdup(s->arena, name);
    l->id = s->info->program->next_local_id++;
    l->line = line;
    l->col = col;
    l->is_global = true;
    l->native_defined = true;
    return l;
}

static bool wrns_import_target(WModule *mod, const char *name,
                               WModule **dep, const char **source_name) {
    for (int i = 0; i < mod->nimports; i++) {
        WImport *imp = &mod->imports[i];
        if (imp->local_name && strcmp(imp->local_name, name) == 0) {
            *dep = imp->module;
            *source_name = imp->source_name;
            return true;
        }
    }
    return false;
}

static WLocal *wrns_find_global_in(WModule *mod, const char *name) {
    if (!mod) return NULL;
    for (int i = 0; i < mod->nglobals; i++) {
        if (strcmp(mod->globals[i]->name, name) == 0) return mod->globals[i];
    }
    return NULL;
}

static WLocal *wrns_scope_find(WrnSema *s, const char *name) {
    for (WrnScope *sc = s->scope; sc; sc = sc->parent) {
        for (int i = sc->n - 1; i >= 0; i--) {
            if (strcmp(sc->items[i]->name, name) == 0) return sc->items[i];
        }
    }
    return NULL;
}

static void wrns_scope_push(WrnSema *s) {
    WrnScope *sc = (WrnScope *)w_alloc(s->arena, sizeof(*sc));
    sc->parent = s->scope;
    sc->native_saved_nlocals = s->native_nlocals;
    s->scope = sc;
}

static void wrns_scope_pop(WrnSema *s) {
    if (s->scope) {
        s->native_nlocals = s->scope->native_saved_nlocals;
        s->scope = s->scope->parent;
    }
}

static void wrns_scope_declare(WrnSema *s, WLocal *l) {
    WrnScope *sc = s->scope;
    if (!sc) w_error(l->line, l->col, "internal error: no local scope");
    l->native_fn = s->current_fn;
    for (int i = 0; i < sc->n; i++) {
        if (strcmp(sc->items[i]->name, l->name) == 0)
            w_error(l->line, l->col, "'%s' is already declared in this scope", l->name);
    }
    if (s->native_nlocals >= 256)
        w_error(l->line, l->col,
                "Cannot declare more than 255 variables in one scope.");
    s->native_nlocals++;
    if (sc->n == sc->cap) {
        int ncap = sc->cap ? sc->cap * 2 : 8;
        sc->items = (WLocal **)w_array_grow(s->arena, sc->items,
                                            (size_t)sc->n, (size_t)ncap,
                                            sizeof(WLocal *));
        sc->cap = ncap;
    }
    sc->items[sc->n++] = l;
}

static WClass *wrns_find_class_in_depth(WModule *mod, const char *name, int depth) {
    if (!mod || depth > 32) return NULL;
    for (int i = 0; i < mod->nclasses; i++) {
        if (mod->classes[i]->native_nested) continue;
        if (strcmp(mod->classes[i]->name, name) == 0) return mod->classes[i];
    }
    WModule *dep = NULL;
    const char *source_name = NULL;
    if (wrns_import_target(mod, name, &dep, &source_name))
        return wrns_find_class_in_depth(dep, source_name, depth + 1);
    return NULL;
}

static WClass *wrns_find_class_in(WModule *mod, const char *name) {
    return wrns_find_class_in_depth(mod, name, 0);
}

static WField *wrns_find_field(WClass *c, const char *name) {
    for (int i = 0; i < c->nfields; i++) {
        if (strcmp(c->fields[i].name, name) == 0) return &c->fields[i];
    }
    return NULL;
}

static WMethod *wrns_find_method_of_kind(WClass *c, const char *name, int argc,
                                         WMethodKind kind, bool want_static,
                                         bool filter_static) {
    for (int i = 0; i < c->nmethods; i++) {
        WMethod *m = &c->methods[i];
        if (m->kind != kind || strcmp(m->name, name) != 0) continue;
        if (kind != WM_GETTER && m->nparams != argc) continue;
        if (filter_static && kind == WM_METHOD && m->is_static != want_static)
            continue;
        if (filter_static && kind == WM_GETTER && m->is_static != want_static)
            continue;
        return m;
    }
    return NULL;
}

/* --------------------------------------------------------- field collector */

static int wrns_add_sfield(WrnSema *s, WClass *c, const char *name,
                           int line, int col) {
    (void)line; (void)col;
    for (int i = 0; i < c->nsfields; i++) {
        if (strcmp(c->sfields[i], name) == 0) return i;
    }
    if (c->nsfields == c->capsfields) {
        int ncap = c->capsfields ? c->capsfields * 2 : 4;
        c->sfields = (char **)w_array_grow(s->arena, c->sfields,
                                            (size_t)c->nsfields, (size_t)ncap,
                                            sizeof(char *));
        c->capsfields = ncap;
    }
    c->sfields[c->nsfields] = w_strdup(s->arena, name);
    return c->nsfields++;
}

static void wrns_add_field(WrnSema *s, WClass *c, const char *name,
                           int line, int col) {
    if (wrns_find_field(c, name)) return;
    if (c->nfields >= 255) {
        w_error_collect(line, col, "A class can only have 255 fields.");
        return;
    }
    if (c->nfields == c->capfields) {
        int ncap = c->capfields ? c->capfields * 2 : 8;
        c->fields = (WField *)w_array_grow(s->arena, c->fields,
                                           (size_t)c->nfields, (size_t)ncap,
                                           sizeof(*c->fields));
        c->capfields = ncap;
    }
    WField *f = &c->fields[c->nfields];
    memset(f, 0, sizeof(*f));
    f->name = w_strdup(s->arena, name);
    f->line = line;
    f->col = col;
    f->slot = c->nfields;
    c->nfields++;
}

static void wrns_collect_expr(WrnSema *s, WClass *c, WExpr *e);
static void wrns_collect_stmt(WrnSema *s, WClass *c, WStmt *st);

static void wrns_collect_expr(WrnSema *s, WClass *c, WExpr *e) {
    if (!e) return;
    switch (e->kind) {
        case WE_FIELD:
            if (e->as.name[0] == '_' && e->as.name[1] == '_')
                (void)wrns_add_sfield(s, c, e->as.name, e->line, e->col);
            else
                wrns_add_field(s, c, e->as.name, e->line, e->col);
            break;
        case WE_ASSIGN:
        case WE_COMPOUND:
            wrns_collect_expr(s, c, e->as.assign.target);
            wrns_collect_expr(s, c, e->as.assign.value);
            break;
        case WE_BINARY:
            wrns_collect_expr(s, c, e->as.binary.left);
            wrns_collect_expr(s, c, e->as.binary.right);
            break;
        case WE_UNARY:
            wrns_collect_expr(s, c, e->as.unary.operand);
            break;
        case WE_TERNARY:
            wrns_collect_expr(s, c, e->as.ternary.cond);
            wrns_collect_expr(s, c, e->as.ternary.then_e);
            wrns_collect_expr(s, c, e->as.ternary.else_e);
            break;
        case WE_MEMBER:
            wrns_collect_expr(s, c, e->as.member.obj);
            break;
        case WE_CALL:
            wrns_collect_expr(s, c, e->as.call.callee);
            for (int i = 0; i < e->as.call.nargs; i++)
                wrns_collect_expr(s, c, e->as.call.args[i]);
            break;
        case WE_LIST:
            for (int i = 0; i < e->as.list.count; i++)
                wrns_collect_expr(s, c, e->as.list.items[i]);
            break;
        case WE_MAP:
            for (int i = 0; i < e->as.map.count; i++) {
                wrns_collect_expr(s, c, e->as.map.keys[i]);
                wrns_collect_expr(s, c, e->as.map.vals[i]);
            }
            break;
        case WE_INDEX:
            wrns_collect_expr(s, c, e->as.index.obj);
            for (int i = 0; i < e->as.index.nindices; i++)
                wrns_collect_expr(s, c, e->as.index.indices[i]);
            break;
        case WE_FN:
            if (e->as.fn) wrns_collect_stmt(s, c, e->as.fn->body);
            break;
        case WE_SUPER:
            break;
        default:
            break;
    }
}

static void wrns_collect_stmt(WrnSema *s, WClass *c, WStmt *st) {
    if (!st) return;
    switch (st->kind) {
        case WS_BLOCK:
            for (int i = 0; i < st->as.block.n; i++)
                wrns_collect_stmt(s, c, st->as.block.items[i]);
            break;
        case WS_VAR:
            wrns_collect_expr(s, c, st->as.var.init);
            break;
        case WS_EXPR:
            wrns_collect_expr(s, c, st->as.expr.expr);
            break;
        case WS_IF:
            wrns_collect_expr(s, c, st->as.ifs.cond);
            wrns_collect_stmt(s, c, st->as.ifs.then_s);
            wrns_collect_stmt(s, c, st->as.ifs.else_s);
            break;
        case WS_WHILE:
            wrns_collect_expr(s, c, st->as.whiles.cond);
            wrns_collect_stmt(s, c, st->as.whiles.body);
            break;
        case WS_FOR:
            if (st->as.fors.collection) {
                wrns_collect_expr(s, c, st->as.fors.iterable);
            } else {
                wrns_collect_expr(s, c, st->as.fors.start);
                wrns_collect_expr(s, c, st->as.fors.end);
            }
            wrns_collect_stmt(s, c, st->as.fors.body);
            break;
        case WS_RETURN:
            wrns_collect_expr(s, c, st->as.ret);
            break;
        default:
            break;
    }
}

/* ------------------------------------------------------------- name resolve */

static void wrns_resolve_expr(WrnSema *s, WExpr *e);
static void wrns_resolve_stmt(WrnSema *s, WStmt *st);

static int wrns_add_upval(WrnSema *s, WClosure *cl, WLocal *local,
                          int parent_index) {
    for (int i = 0; i < cl->nupvals; i++) {
        WUpval *u = &cl->upvals[i];
        if (local && u->local == local) return i;
        if (!local && !u->local && u->parent_index == parent_index) return i;
    }
    if (cl->nupvals == cl->capupvals) {
        int ncap = cl->capupvals ? cl->capupvals * 2 : 4;
        cl->upvals = (WUpval *)w_array_grow(s->arena, cl->upvals,
                                            (size_t)cl->nupvals, (size_t)ncap,
                                            sizeof(WUpval));
        cl->capupvals = ncap;
    }
    int idx = cl->nupvals++;
    cl->upvals[idx].local = local;
    cl->upvals[idx].parent_index = parent_index;
    return idx;
}

static int wrns_capture_local(WrnSema *s, WClosure *cl, WLocal *l,
                              int line, int col) {
    if (!cl)
        w_error(line, col, "variable '%s' is not accessible in this function",
                l->name);
    if (l->native_fn == cl->native_parent_fn) {
        l->native_captured = true;
        return wrns_add_upval(s, cl, l, -1);
    }
    if (!cl->parent)
        w_error(line, col, "variable '%s' is not accessible from an enclosing function",
                l->name);
    int pi = wrns_capture_local(s, cl->parent, l, line, col);
    return wrns_add_upval(s, cl, NULL, pi);
}

static void wrns_bind_local(WrnSema *s, WExpr *e, WLocal *l) {
    if (l->is_global || l->native_fn == s->current_fn) {
        e->local = l;
        e->upval_ref = false;
        return;
    }
    if (!s->current_closure)
        w_error(e->line, e->col, "variable '%s' is not accessible here", l->name);
    int idx = wrns_capture_local(s, s->current_closure, l, e->line, e->col);
    e->local = NULL;
    e->upval_ref = true;
    e->upval_index = idx;
}

static bool wrns_is_local_name(const char *name) {
    return name && name[0] >= 'a' && name[0] <= 'z';
}

static WType wrns_resolve_lvalue(WrnSema *s, WExpr *e) {
    if (e->kind == WE_VAR) {
        WLocal *l = wrns_scope_find(s, e->as.name);
        if (!l && (!s->current_method || !wrns_is_local_name(e->as.name)))
            l = wrns_find_global_in(s->current_module, e->as.name);
        if (!l) w_error(e->line, e->col, "unknown variable '%s'", e->as.name);
        wrns_bind_local(s, e, l);
        return w_type_unknown();
    }
    if (e->kind == WE_FIELD) {
        if (e->as.name[0] == '_' && e->as.name[1] == '_') {
            if (!s->current_class)
                w_error(e->line, e->col,
                        "Cannot use a static field outside of a class definition.");
            int slot = wrns_add_sfield(s, s->current_class, e->as.name,
                                       e->line, e->col);
            e->static_field_owner = s->current_class;
            e->static_field_slot = slot;
            return w_type_unknown();
        }
        if (!s->current_class)
            w_error(e->line, e->col, "field '%s' is only available inside a class method", e->as.name);
        if (s->current_class->is_foreign) {
            w_error_collect(e->line, e->col,
                            "Cannot define fields in a foreign class.");
            return w_type_unknown();
        }
        if (s->current_method && s->current_method->is_static)
            w_error(e->line, e->col, "fields cannot be used in static methods");
        WField *f = wrns_find_field(s->current_class, e->as.name);
        if (!f) w_error(e->line, e->col, "unknown field '%s'", e->as.name);
        e->field = f;
        return w_type_unknown();
    }
    if (e->kind == WE_MEMBER)
        w_error(e->line, e->col,
                "assignment to properties is outside the native vertical slice; assign through a method");
    w_error(e->line, e->col, "left side of assignment is not assignable");
}

static bool wrns_shadowed(WrnSema *s, const char *name) {
    return wrns_scope_find(s, name) != NULL ||
           (!s->current_method &&
            wrns_find_global_in(s->current_module, name) != NULL) ||
           wrns_find_class_in(s->current_module, name) != NULL;
}

static WMethod *wrns_visible_bare_method(WrnSema *s, const char *name, int argc,
                                         WMethodKind kind) {
    if (!s->current_class || !s->current_method) return NULL;
    bool is_static = s->current_method->is_static;
    for (WClass *c = s->current_class; c; c = c->parent) {
        WMethod *m = wrns_find_method_of_kind(c, name, argc, kind, is_static, true);
        if (m) return m;
        if (is_static) break; /* static members are not inherited */
    }
    return NULL;
}

static WMethod *wrns_visible_super_method(WrnSema *s, const char *name, int argc,
                                          WMethodKind kind, bool want_static) {
    if (!s->current_class) return NULL;
    for (WClass *c = s->current_class->parent; c; c = c->parent) {
        WMethod *m = wrns_find_method_of_kind(c, name, argc, kind, want_static, true);
        if (m) return m;
    }
    return NULL;
}

static int wrns_builtin_class_id(const char *name) {
    static const char *names[] = {
        NULL, "Object", "Class", "Sequence", "Num", "String", "Bool",
        "Null", "List", "Map", "Range", "Fn", "Fiber", "System",
        "MapSequence", "SkipSequence", "TakeSequence", "WhereSequence",
        "MapKeySequence", "MapValueSequence", "MapEntry",
        "StringByteSequence", "StringCodePointSequence"
    };
    for (int i = 1; i < (int)(sizeof(names) / sizeof(names[0])); i++) {
        if (strcmp(name, names[i]) == 0) return i;
    }
    return 0;
}

static void wrns_resolve_bare_ident(WrnSema *s, WExpr *e) {
    WLocal *l = wrns_scope_find(s, e->as.name);
    if (l) {
        wrns_bind_local(s, e, l);
        return;
    }
    /* Module variables (including classes and import copies) are visible in
     * methods only for non-lowercase names; lowercase names resolve to implicit
     * getters on this, matching upstream Wren. */
    if (!s->current_method || !wrns_is_local_name(e->as.name)) {
        l = wrns_find_global_in(s->current_module, e->as.name);
        if (l) {
            if (!l->native_defined && wrns_is_local_name(e->as.name) &&
                !s->current_method && l->native_first_use_line == 0)
                l->native_first_use_line = e->line;
            e->local = l;
            return;
        }
    }
    int bc = wrns_builtin_class_id(e->as.name);
    if (bc) {
        e->builtin_class = bc;
        return;
    }
    WMethod *g = wrns_visible_bare_method(s, e->as.name, 0, WM_GETTER);
    if (g) {
        e->native_sym = wrn_getter_symbol(s->arena, s->info, e->as.name);
        e->call_kind = WCALL_INSTANCE;
        e->receiver = NULL;
        e->method = g->is_static ? g : NULL; /* instance getters stay virtual */
        return;
    }
    w_error_collect(e->line, e->col, "unknown variable '%s'", e->as.name);
}

static void wrns_resolve_args(WrnSema *s, WExpr *call) {
    for (int i = 0; i < call->as.call.nargs; i++)
        wrns_resolve_expr(s, call->as.call.args[i]);
}

static void wrns_resolve_call(WrnSema *s, WExpr *e) {
    WExpr *callee = e->as.call.callee;
    int argc = e->as.call.nargs;
    if (callee->kind == WE_SUPER) {
        if (!s->current_class || !s->current_class->parent || !s->current_method) {
            w_error_collect(callee->line, callee->col,
                            "'super' requires a superclass method context");
            wrns_resolve_args(s, e);
            return;
        }
        if (s->current_method->is_static)
            w_error(e->line, e->col, "'super' is not available in a static method");
        WMethod *target = NULL;
        if (s->current_method->kind == WM_CTOR) {
            target = wrns_find_method_of_kind(s->current_class->parent,
                                              s->current_method->name, argc,
                                              WM_CTOR, false, false);
        } else {
            target = wrns_visible_super_method(s, s->current_method->name, argc,
                                               WM_METHOD, false);
        }
        if (!target)
            w_error(e->line, e->col, "superclass has no matching '%s' constructor or method",
                    s->current_method->name);
        e->method = target;
        e->call_kind = WCALL_SUPER;
        e->receiver = NULL;
        e->native_sym = target->native_sym;
        wrns_resolve_args(s, e);
        return;
    }
    if (callee->kind == WE_VAR) {
        if (wrns_scope_find(s, callee->as.name) ||
            (!s->current_method &&
             wrns_find_global_in(s->current_module, callee->as.name)) ||
            wrns_find_class_in(s->current_module, callee->as.name))
            w_error(e->line, e->col,
                    "'%s' is not callable in the native vertical slice (no function values)",
                    callee->as.name);
        if (!s->current_class || !s->current_method)
            w_error(e->line, e->col, "unknown function '%s'", callee->as.name);
        WMethod *m = wrns_visible_bare_method(s, callee->as.name, argc, WM_METHOD);
        if (!m)
            w_error(e->line, e->col,
                    "class '%s' has no method '%s' taking %d argument%s",
                    s->current_class->name, callee->as.name, argc,
                    argc == 1 ? "" : "s");
        e->call_kind = WCALL_INSTANCE;
        e->receiver = NULL; /* implicit self */
        e->native_sym = wrn_method_symbol(s->arena, s->info, callee->as.name, argc);
        e->method = m->is_static ? m : NULL; /* instance calls stay virtual */
        wrns_resolve_args(s, e);
        return;
    }
    if (callee->kind != WE_MEMBER)
        w_error(e->line, e->col, "only named methods and constructors can be called");
    WExpr *obj = callee->as.member.obj;
    const char *name = callee->as.member.name;
    if (name[0] == '_')
        w_error(e->line, e->col, "field '%s' is private to its class", name);

    if (obj->kind == WE_VAR && strcmp(obj->as.name, "Fiber") == 0 &&
        !wrns_shadowed(s, obj->as.name)) {
        if (strcmp(name, "new") == 0) {
            if (argc != 1)
                w_error(e->line, e->col,
                        "Fiber.new takes exactly one function argument");
            wrns_resolve_expr(s, e->as.call.args[0]);
            e->call_kind = WCALL_FIBER_NEW;
            e->receiver = NULL;
            e->native_sym = 0;
            e->method = NULL;
            return;
        }
        if (strcmp(name, "yield") == 0) {
            if (argc > 1)
                w_error(e->line, e->col, "Fiber.yield takes at most one argument");
            wrns_resolve_args(s, e);
            e->call_kind = WCALL_FIBER_YIELD;
            e->receiver = NULL;
            e->native_sym = 0;
            e->method = NULL;
            return;
        }
        if (strcmp(name, "abort") == 0) {
            if (argc != 1)
                w_error(e->line, e->col, "Fiber.abort takes exactly one argument");
            wrns_resolve_args(s, e);
            e->call_kind = WCALL_FIBER_ABORT;
            e->receiver = NULL;
            e->native_sym = 0;
            e->method = NULL;
            return;
        }
        if (strcmp(name, "current") == 0 || strcmp(name, "suspend") == 0) {
            if (argc != 0)
                w_error(e->line, e->col, "Fiber.%s takes no arguments", name);
            /* Fall through to normal dispatch on the built-in Fiber class. */
        } else {
            w_error(e->line, e->col, "Fiber.%s is outside the native slice", name);
        }
    }

    if (obj->kind == WE_VAR && strcmp(obj->as.name, "Fn") == 0 &&
        strcmp(name, "new") == 0 && !wrns_shadowed(s, obj->as.name)) {
        if (argc != 1)
            w_error(e->line, e->col, "Fn.new takes exactly one function argument");
        wrns_resolve_expr(s, e->as.call.args[0]);
        e->call_kind = WCALL_FN_NEW;
        e->receiver = NULL;
        e->native_sym = 0;
        e->method = NULL;
        return;
    }

    if (obj->kind == WE_VAR && strcmp(obj->as.name, "System") == 0 &&
        !wrns_shadowed(s, obj->as.name)) {
        bool is_print = strcmp(name, "print") == 0;
        bool is_write = strcmp(name, "write") == 0;
        bool is_print_all = strcmp(name, "printAll") == 0;
        bool is_write_all = strcmp(name, "writeAll") == 0;
        bool is_gc = strcmp(name, "gc") == 0;
        if (!is_print && !is_write && !is_print_all && !is_write_all && !is_gc)
            w_error(e->line, e->col, "System.%s is outside the native vertical slice", name);
        if (is_gc && argc != 0)
            w_error(e->line, e->col, "System.gc takes no arguments");
        if ((is_print_all || is_write_all) && argc != 1)
            w_error(e->line, e->col, "System.%s takes one argument", name);
        if ((is_print || is_write) && argc > 1)
            w_error(e->line, e->col, "System.%s takes at most one argument", name);
        wrns_resolve_args(s, e);
        e->call_kind = is_gc ? WCALL_GC :
                       (is_print ? WCALL_PRINT :
                        (is_write ? WCALL_WRITE :
                         (is_print_all ? WCALL_PRINTALL : WCALL_WRITEALL)));
        e->receiver = obj;
        e->native_sym = 0;
        return;
    }

    if (obj->kind == WE_SUPER) {
        if (!s->current_method) {
            w_error_collect(e->line, e->col,
                            "'super' is only available in an instance method");
            wrns_resolve_args(s, e);
            return;
        }
        if (s->current_method->is_static)
            w_error(e->line, e->col, "'super' is only available in an instance method");
        WMethod *target = wrns_visible_super_method(s, name, argc, WM_METHOD, false);
        e->call_kind = WCALL_SUPER;
        e->receiver = obj;
        e->native_sym = wrn_method_symbol(s->arena, s->info, name, argc);
        e->method = target; /* missing methods fail at runtime with Wren's message */
        wrns_resolve_args(s, e);
        return;
    }
    wrns_resolve_expr(s, obj);
    e->call_kind = WCALL_INSTANCE;
    e->receiver = obj;
    e->native_sym = wrn_method_symbol(s->arena, s->info, name, argc);
    if (obj->kind == WE_VAR && obj->class_ref) {
        WMethod *target = wrns_find_method_of_kind(obj->class_ref, name, argc,
                                                   WM_CTOR, false, false);
        if (!target)
            target = wrns_find_method_of_kind(obj->class_ref, name, argc,
                                              WM_METHOD, true, true);
        e->method = target;
    }
    wrns_resolve_args(s, e);
}

static void wrns_resolve_body(WrnSema *s, WStmt *body);

static void wrns_resolve_closure(WrnSema *s, WClosure *cl) {
    cl->owner_class = s->current_class;
    cl->owner_method = s->current_method;
    cl->parent = s->current_closure;
    cl->native_parent_fn = s->current_fn;
    cl->native_module = s->current_module;
    void *saved_fn = s->current_fn;
    WClosure *saved_closure = s->current_closure;
    int saved_loop = s->loop_depth;
    int saved_nlocals = s->native_nlocals;
    s->current_fn = cl;
    s->current_closure = cl;
    s->loop_depth = 0;
    s->native_nlocals = 1;
    wrns_scope_push(s);
    for (int i = 0; i < cl->nparams; i++)
        wrns_scope_declare(s, cl->params[i].local);
    wrns_resolve_body(s, cl->body);
    wrns_scope_pop(s);
    s->current_fn = saved_fn;
    s->current_closure = saved_closure;
    s->loop_depth = saved_loop;
    s->native_nlocals = saved_nlocals;
}

static void wrns_resolve_expr(WrnSema *s, WExpr *e) {
    if (!e) return;
    switch (e->kind) {
        case WE_INT:
        case WE_FLOAT:
        case WE_BOOL:
        case WE_STRING:
        case WE_NULL:
            return;
        case WE_THIS:
            if (!s->current_class || !s->current_method)
                w_error(e->line, e->col, "'this' is only available inside a method");
            /* In a static method `self` is the class value, matching Wren's
             * `this` being the class object there. */
            return;
        case WE_VAR:
            wrns_resolve_bare_ident(s, e);
            return;
        case WE_FIELD: {
            (void)wrns_resolve_lvalue(s, e);
            return;
        }
        case WE_SUPER: {
            if (!s->current_class || !s->current_method) {
                w_error_collect(e->line, e->col,
                                "'super' requires a superclass method context");
                return;
            }
            if (s->current_method->is_static) {
                /* Bare super in a static method resolves to the class value. */
                return;
            }
            if (!s->current_class->parent) {
                w_error_collect(e->line, e->col,
                                "'super' requires a superclass method context");
                return;
            }
            WMethod *target = wrns_visible_super_method(s, s->current_method->name,
                                                       0, WM_GETTER, false);
            if (!target) {
                w_error_collect(e->line, e->col,
                                "superclass has no matching 'super' member for '%s'",
                                s->current_method->name);
                return;
            }
            e->method = target;
            e->call_kind = WCALL_INSTANCE;
            e->native_sym = target->native_sym;
            return;
        }
        case WE_ASSIGN:
        case WE_COMPOUND:
            if (e->kind == WE_ASSIGN &&
                e->as.assign.target->kind == WE_VAR &&
                s->current_class && s->current_method &&
                !wrns_scope_find(s, e->as.assign.target->as.name) &&
                wrns_is_local_name(e->as.assign.target->as.name)) {
                WExpr *target = e->as.assign.target;
                WMethod *m = wrns_visible_bare_method(s, target->as.name, 1,
                                                      WM_SETTER);
                if (m) {
                    char *name = target->as.name;
                    target->kind = WE_MEMBER;
                    target->as.member.name = name;
                    target->as.member.obj = NULL;
                    target->call_kind = WCALL_INSTANCE;
                    target->receiver = NULL;
                    target->native_sym = wrn_setter_symbol(s->arena, s->info, name);
                    target->method = m->is_static ? m : NULL;
                    wrns_resolve_expr(s, e->as.assign.value);
                    return;
                }
            }
            if (e->as.assign.target->kind == WE_INDEX) {
                if (e->kind == WE_COMPOUND)
                    w_error(e->line, e->col, "compound indexed assignment is outside the native slice");
                WExpr *target = e->as.assign.target;
                wrns_resolve_expr(s, target->as.index.obj);
                for (int i = 0; i < target->as.index.nindices; i++)
                    wrns_resolve_expr(s, target->as.index.indices[i]);
                target->native_sym = wrn_method_symbol(s->arena, s->info, "[]=",
                                                       target->as.index.nindices + 1);
                wrns_resolve_expr(s, e->as.assign.value);
                return;
            }
            if (e->as.assign.target->kind == WE_MEMBER) {
                if (e->kind == WE_COMPOUND)
                    w_error(e->line, e->col, "compound property assignment is outside the native slice");
                WExpr *target = e->as.assign.target;
                if (target->as.member.name[0] == '_')
                    w_error(e->line, e->col, "field '%s' is private to its class",
                            target->as.member.name);
                wrns_resolve_expr(s, target->as.member.obj);
                target->call_kind = WCALL_INSTANCE;
                target->receiver = target->as.member.obj;
                target->native_sym = wrn_setter_symbol(s->arena, s->info,
                                                       target->as.member.name);
                wrns_resolve_expr(s, e->as.assign.value);
                return;
            }
            (void)wrns_resolve_lvalue(s, e->as.assign.target);
            wrns_resolve_expr(s, e->as.assign.value);
            return;
        case WE_BINARY:
            wrns_resolve_expr(s, e->as.binary.left);
            wrns_resolve_expr(s, e->as.binary.right);
            return;
        case WE_UNARY:
            wrns_resolve_expr(s, e->as.unary.operand);
            return;
        case WE_TERNARY:
            wrns_resolve_expr(s, e->as.ternary.cond);
            wrns_resolve_expr(s, e->as.ternary.then_e);
            wrns_resolve_expr(s, e->as.ternary.else_e);
            return;
        case WE_LIST:
            for (int i = 0; i < e->as.list.count; i++)
                wrns_resolve_expr(s, e->as.list.items[i]);
            return;
        case WE_MAP:
            for (int i = 0; i < e->as.map.count; i++) {
                wrns_resolve_expr(s, e->as.map.keys[i]);
                wrns_resolve_expr(s, e->as.map.vals[i]);
            }
            return;
        case WE_INDEX:
            wrns_resolve_expr(s, e->as.index.obj);
            for (int i = 0; i < e->as.index.nindices; i++)
                wrns_resolve_expr(s, e->as.index.indices[i]);
            e->native_sym = wrn_method_symbol(s->arena, s->info, "[]",
                                              e->as.index.nindices);
            return;
        case WE_MEMBER:
            if (e->as.member.name[0] == '_')
                w_error(e->line, e->col, "field '%s' is private to its class",
                        e->as.member.name);
            if (e->as.member.obj->kind == WE_SUPER) {
                if (!s->current_method) {
                    w_error_collect(e->line, e->col,
                                    "'super' is only available in an instance method");
                    return;
                }
                if (s->current_method->is_static)
                    w_error(e->line, e->col, "'super' is only available in an instance method");
                WMethod *target = wrns_visible_super_method(s, e->as.member.name, 0,
                                                            WM_GETTER, false);
                if (!target && strcmp(e->as.member.name, "toString") == 0) {
                    e->call_kind = WCALL_SUPER;
                    e->receiver = e->as.member.obj;
                    e->native_sym = wrn_getter_symbol(s->arena, s->info, "toString");
                    e->method = NULL;
                    return;
                }
                e->call_kind = WCALL_SUPER;
                e->receiver = e->as.member.obj;
                e->native_sym = wrn_getter_symbol(s->arena, s->info,
                                                  e->as.member.name);
                e->method = target; /* missing getters fail at runtime */
                return;
            }
            wrns_resolve_expr(s, e->as.member.obj);
            e->call_kind = WCALL_INSTANCE;
            e->receiver = e->as.member.obj;
            e->native_sym = wrn_getter_symbol(s->arena, s->info, e->as.member.name);
            if (e->as.member.obj->kind == WE_VAR && e->as.member.obj->class_ref) {
                e->method = wrns_find_method_of_kind(e->as.member.obj->class_ref,
                                                     e->as.member.name, 0,
                                                     WM_GETTER, true, true);
            }
            return;
        case WE_CALL:
            wrns_resolve_call(s, e);
            return;
        case WE_FN:
            wrns_resolve_closure(s, e->as.fn);
            return;
    }
}

static void wrns_resolve_stmt(WrnSema *s, WStmt *st);
static void wrns_resolve_body(WrnSema *s, WStmt *body) {
    if (!body) return;
    if (body->kind == WS_BLOCK) {
        for (int i = 0; i < body->as.block.n; i++)
            wrns_resolve_stmt(s, body->as.block.items[i]);
        return;
    }
    wrns_resolve_stmt(s, body);
}

static void wrns_resolve_stmt(WrnSema *s, WStmt *st) {
    if (!st) return;
    switch (st->kind) {
        case WS_CLASS:
            if (st->as.cls && st->as.cls->native_nested &&
                st->as.cls->native_local)
                wrns_scope_declare(s, st->as.cls->native_local);
            return;
        case WS_BLOCK:
            wrns_scope_push(s);
            for (int i = 0; i < st->as.block.n; i++)
                wrns_resolve_stmt(s, st->as.block.items[i]);
            wrns_scope_pop(s);
            return;
        case WS_VAR: {
            WLocal *l = st->as.var.local;
            wrns_resolve_expr(s, st->as.var.init);
            if (l->is_global) {
                if (l->native_first_use_line)
                    w_error(l->line, l->col,
                            "Variable '%s' referenced before this definition (first use at line %d).",
                            l->name, l->native_first_use_line);
                l->native_defined = true;
            } else {
                wrns_scope_declare(s, l);
            }
            return;
        }
        case WS_EXPR:
            wrns_resolve_expr(s, st->as.expr.expr);
            return;
        case WS_IF:
            wrns_resolve_expr(s, st->as.ifs.cond);
            wrns_resolve_stmt(s, st->as.ifs.then_s);
            wrns_resolve_stmt(s, st->as.ifs.else_s);
            return;
        case WS_WHILE:
            wrns_resolve_expr(s, st->as.whiles.cond);
            s->loop_depth++;
            wrns_resolve_stmt(s, st->as.whiles.body);
            s->loop_depth--;
            return;
        case WS_FOR:
            if (st->as.fors.collection) {
                wrns_resolve_expr(s, st->as.fors.iterable);
            } else {
                wrns_resolve_expr(s, st->as.fors.start);
                wrns_resolve_expr(s, st->as.fors.end);
            }
            wrns_scope_push(s);
            if (s->native_nlocals + 2 > 256)
                w_error(st->line, st->col,
                        "Cannot declare more than 255 variables in one scope. "
                        "(Not enough space for for-loops internal variables)");
            s->native_nlocals += 2;
            wrns_scope_push(s);
            wrns_scope_declare(s, st->as.fors.local);
            s->loop_depth++;
            wrns_resolve_stmt(s, st->as.fors.body);
            s->loop_depth--;
            wrns_scope_pop(s);
            wrns_scope_pop(s);
            return;
        case WS_BREAK:
        case WS_CONTINUE:
            if (s->loop_depth == 0)
                w_error(st->line, st->col, "'%s' outside a loop",
                        st->kind == WS_BREAK ? "break" : "continue");
            return;
        case WS_RETURN:
            if (!s->current_method && !s->current_closure && !s->current_module)
                w_error(st->line, st->col, "'return' outside a method");
            if (st->as.ret && !s->current_closure && s->current_method &&
                s->current_method->kind == WM_CTOR)
                w_error(st->line, st->col, "constructors cannot return a value");
            wrns_resolve_expr(s, st->as.ret);
            return;
        case WS_IMPORT:
            if (st->as.import.nested) {
                for (int k = 0; k < st->as.import.nnames; k++) {
                    WImportName *nm = &st->as.import.names[k];
                    if (nm->local) wrns_scope_declare(s, nm->local);
                }
            }
            return;
    }
}

static int wrns_class_depth(WClass *c) {
    int d = 0;
    for (WClass *p = c->parent; p; p = p->parent) d++;
    return d;
}

static void wrns_resolve_nested_import_sources_stmt(WModule *mod, WStmt *st);

static void wrns_resolve_nested_import_sources_expr(WModule *mod, WExpr *e) {
    if (!e) return;
    switch (e->kind) {
        case WE_FN:
            if (e->as.fn)
                wrns_resolve_nested_import_sources_stmt(mod, e->as.fn->body);
            break;
        case WE_ASSIGN:
        case WE_COMPOUND:
            wrns_resolve_nested_import_sources_expr(mod, e->as.assign.target);
            wrns_resolve_nested_import_sources_expr(mod, e->as.assign.value);
            break;
        case WE_BINARY:
            wrns_resolve_nested_import_sources_expr(mod, e->as.binary.left);
            wrns_resolve_nested_import_sources_expr(mod, e->as.binary.right);
            break;
        case WE_UNARY:
            wrns_resolve_nested_import_sources_expr(mod, e->as.unary.operand);
            break;
        case WE_TERNARY:
            wrns_resolve_nested_import_sources_expr(mod, e->as.ternary.cond);
            wrns_resolve_nested_import_sources_expr(mod, e->as.ternary.then_e);
            wrns_resolve_nested_import_sources_expr(mod, e->as.ternary.else_e);
            break;
        case WE_MEMBER:
            wrns_resolve_nested_import_sources_expr(mod, e->as.member.obj);
            break;
        case WE_CALL:
            wrns_resolve_nested_import_sources_expr(mod, e->as.call.callee);
            for (int i = 0; i < e->as.call.nargs; i++)
                wrns_resolve_nested_import_sources_expr(mod, e->as.call.args[i]);
            break;
        case WE_LIST:
            for (int i = 0; i < e->as.list.count; i++)
                wrns_resolve_nested_import_sources_expr(mod, e->as.list.items[i]);
            break;
        case WE_MAP:
            for (int i = 0; i < e->as.map.count; i++) {
                wrns_resolve_nested_import_sources_expr(mod, e->as.map.keys[i]);
                wrns_resolve_nested_import_sources_expr(mod, e->as.map.vals[i]);
            }
            break;
        case WE_INDEX:
            wrns_resolve_nested_import_sources_expr(mod, e->as.index.obj);
            for (int i = 0; i < e->as.index.nindices; i++)
                wrns_resolve_nested_import_sources_expr(mod, e->as.index.indices[i]);
            break;
        default:
            break;
    }
}

static void wrns_resolve_nested_import_sources_stmt(WModule *mod, WStmt *st) {
    if (!st) return;
    switch (st->kind) {
        case WS_IMPORT: {
            if (!st->as.import.nested) return;
            WModule *dep = st->as.import.native_dep;
            for (int k = 0; k < st->as.import.nnames; k++) {
                WImportName *nm = &st->as.import.names[k];
                WLocal *src = NULL;
                if (dep && !dep->native_load_failed && !dep->native_compile_failed) {
                    for (int q = 0; q < dep->nglobals; q++) {
                        if (strcmp(dep->globals[q]->name, nm->source_name) == 0) {
                            src = dep->globals[q];
                            break;
                        }
                    }
                }
                nm->source_local = src;
            }
            return;
        }
        case WS_BLOCK:
            for (int i = 0; i < st->as.block.n; i++)
                wrns_resolve_nested_import_sources_stmt(mod, st->as.block.items[i]);
            return;
        case WS_VAR:
            wrns_resolve_nested_import_sources_expr(mod, st->as.var.init);
            return;
        case WS_EXPR:
            wrns_resolve_nested_import_sources_expr(mod, st->as.expr.expr);
            return;
        case WS_IF:
            wrns_resolve_nested_import_sources_expr(mod, st->as.ifs.cond);
            wrns_resolve_nested_import_sources_stmt(mod, st->as.ifs.then_s);
            wrns_resolve_nested_import_sources_stmt(mod, st->as.ifs.else_s);
            return;
        case WS_WHILE:
            wrns_resolve_nested_import_sources_expr(mod, st->as.whiles.cond);
            wrns_resolve_nested_import_sources_stmt(mod, st->as.whiles.body);
            return;
        case WS_FOR:
            if (st->as.fors.collection)
                wrns_resolve_nested_import_sources_expr(mod, st->as.fors.iterable);
            else {
                wrns_resolve_nested_import_sources_expr(mod, st->as.fors.start);
                wrns_resolve_nested_import_sources_expr(mod, st->as.fors.end);
            }
            wrns_resolve_nested_import_sources_stmt(mod, st->as.fors.body);
            return;
        case WS_RETURN:
            wrns_resolve_nested_import_sources_expr(mod, st->as.ret);
            return;
        case WS_CLASS: {
            WClass *c = st->as.cls;
            if (!c) return;
            for (int i = 0; i < c->nmethods; i++) {
                wrns_resolve_nested_import_sources_expr(mod, c->methods[i].getter_expr);
                wrns_resolve_nested_import_sources_stmt(mod, c->methods[i].body);
            }
            return;
        }
        default:
            return;
    }
}

static void wrns_resolve_nested_import_sources(WModule *mod, WStmt *st) {
    wrns_resolve_nested_import_sources_stmt(mod, st);
}


/* --------------------------------------------- Wren source limits */
/* Wren's bytecode compiler enforces per-function constant and jump limits.
 * The native backend compiles directly to C, but the language front-end still
 * reports the same diagnostics at the same source lines. */

typedef struct WrnLimitConst {
    int used;
    int kind;
    uint64_t bits;
    const char *s;
    size_t len;
} WrnLimitConst;

typedef struct WrnLimitCtx {
    WrnLimitConst *slots;
    size_t cap;
    size_t count;
    int overflow;
} WrnLimitCtx;

static uint64_t wrns_limit_hash(int kind, uint64_t bits, const char *s, size_t len) {
    uint64_t h = bits ^ (uint64_t)kind * 0x9e3779b97f4a7c15ULL;
    if (kind == 2) {
        h = 1469598103934665603ULL;
        for (size_t i = 0; i < len; i++) {
            h ^= (unsigned char)s[i];
            h *= 1099511628211ULL;
        }
    }
    h ^= h >> 33;
    h *= 0xff51afd7ed558ccdULL;
    h ^= h >> 33;
    return h;
}

static int wrns_limit_const_insert(WrnLimitCtx *ctx, int kind, uint64_t bits,
                                   const char *s, size_t len) {
    if (ctx->count == 65536) return 0;
    if (ctx->cap == 0) {
        ctx->cap = 256;
        ctx->slots = (WrnLimitConst *)calloc(ctx->cap, sizeof(WrnLimitConst));
        if (!ctx->slots) cf_die(0, "wren-native: out of memory checking constants");
    }
    if ((ctx->count + 1) * 10 >= ctx->cap * 7) {
        size_t ncap = ctx->cap * 2;
        WrnLimitConst *ns = (WrnLimitConst *)calloc(ncap, sizeof(WrnLimitConst));
        if (!ns) cf_die(0, "wren-native: out of memory checking constants");
        for (size_t i = 0; i < ctx->cap; i++) {
            if (!ctx->slots[i].used) continue;
            WrnLimitConst *e = &ctx->slots[i];
            uint64_t h = wrns_limit_hash(e->kind, e->bits, e->s, e->len);
            size_t at = (size_t)h & (ncap - 1);
            while (ns[at].used) at = (at + 1) & (ncap - 1);
            ns[at] = *e;
        }
        free(ctx->slots);
        ctx->slots = ns;
        ctx->cap = ncap;
    }
    uint64_t h = wrns_limit_hash(kind, bits, s, len);
    size_t at = (size_t)h & (ctx->cap - 1);
    while (ctx->slots[at].used) {
        WrnLimitConst *e = &ctx->slots[at];
        if (e->kind == kind && e->bits == bits &&
            (kind != 2 || (e->len == len && memcmp(e->s, s, len) == 0)))
            return 1; /* already present */
        at = (at + 1) & (ctx->cap - 1);
    }
    WrnLimitConst *e = &ctx->slots[at];
    e->used = 1;
    e->kind = kind;
    e->bits = bits;
    e->s = s;
    e->len = len;
    ctx->count++;
    return 2; /* added */
}

static void wrns_limit_const_expr(WrnLimitCtx *ctx, WExpr *e);

static void wrns_limit_const_add(WrnLimitCtx *ctx, WExpr *e, int kind,
                                 uint64_t bits, const char *s, size_t len) {
    if (ctx->overflow) return;
    int r = wrns_limit_const_insert(ctx, kind, bits, s, len);
    if (r == 0) {
        w_error_collect(e->line, e->col,
                        "A function may only contain 65536 unique constants.");
        ctx->overflow = 1;
    }
}

static void wrns_limit_const_expr(WrnLimitCtx *ctx, WExpr *e) {
    if (!e || ctx->overflow) return;
    switch (e->kind) {
        case WE_INT: {
            double d = (double)e->as.ival;
            uint64_t bits = 0;
            if (d != 0.0) memcpy(&bits, &d, sizeof(bits));
            wrns_limit_const_add(ctx, e, 1, bits, NULL, 0);
            break;
        }
        case WE_FLOAT: {
            double d = e->as.fval;
            uint64_t bits = 0;
            if (d != 0.0) memcpy(&bits, &d, sizeof(bits));
            wrns_limit_const_add(ctx, e, 1, bits, NULL, 0);
            break;
        }
        case WE_STRING:
            wrns_limit_const_add(ctx, e, 2, 0, e->as.sval ? e->as.sval : "",
                                 e->slen);
            break;
        case WE_FN:
            break; /* nested closures are checked as their own functions */
        case WE_ASSIGN:
        case WE_COMPOUND:
            wrns_limit_const_expr(ctx, e->as.assign.target);
            wrns_limit_const_expr(ctx, e->as.assign.value);
            break;
        case WE_BINARY:
            wrns_limit_const_expr(ctx, e->as.binary.left);
            wrns_limit_const_expr(ctx, e->as.binary.right);
            break;
        case WE_UNARY:
            wrns_limit_const_expr(ctx, e->as.unary.operand);
            break;
        case WE_TERNARY:
            wrns_limit_const_expr(ctx, e->as.ternary.cond);
            wrns_limit_const_expr(ctx, e->as.ternary.then_e);
            wrns_limit_const_expr(ctx, e->as.ternary.else_e);
            break;
        case WE_MEMBER:
            wrns_limit_const_expr(ctx, e->as.member.obj);
            break;
        case WE_CALL:
            wrns_limit_const_expr(ctx, e->as.call.callee);
            for (int i = 0; i < e->as.call.nargs; i++)
                wrns_limit_const_expr(ctx, e->as.call.args[i]);
            break;
        case WE_LIST:
            for (int i = 0; i < e->as.list.count; i++)
                wrns_limit_const_expr(ctx, e->as.list.items[i]);
            break;
        case WE_MAP:
            for (int i = 0; i < e->as.map.count; i++) {
                wrns_limit_const_expr(ctx, e->as.map.keys[i]);
                wrns_limit_const_expr(ctx, e->as.map.vals[i]);
            }
            break;
        case WE_INDEX:
            wrns_limit_const_expr(ctx, e->as.index.obj);
            for (int i = 0; i < e->as.index.nindices; i++)
                wrns_limit_const_expr(ctx, e->as.index.indices[i]);
            break;
        default:
            break;
    }
}

static int64_t wrns_wren_size_expr(WExpr *e);
static int64_t wrns_wren_size_stmt(WStmt *st);

static int64_t wrns_wren_size_expr(WExpr *e) {
    if (!e) return 0;
    switch (e->kind) {
        case WE_INT:
        case WE_FLOAT:
        case WE_STRING:
            return 3;
        case WE_BOOL:
        case WE_NULL:
        case WE_THIS:
            return 1;
        case WE_VAR:
            return 3;
        case WE_FIELD:
            return 2;
        case WE_SUPER:
            return 4;
        case WE_ASSIGN:
        case WE_COMPOUND:
            return wrns_wren_size_expr(e->as.assign.target) +
                   wrns_wren_size_expr(e->as.assign.value) + 2;
        case WE_BINARY:
            return wrns_wren_size_expr(e->as.binary.left) +
                   wrns_wren_size_expr(e->as.binary.right) + 3;
        case WE_UNARY:
            return wrns_wren_size_expr(e->as.unary.operand) + 3;
        case WE_TERNARY:
            return wrns_wren_size_expr(e->as.ternary.cond) +
                   wrns_wren_size_expr(e->as.ternary.then_e) +
                   wrns_wren_size_expr(e->as.ternary.else_e) + 6;
        case WE_MEMBER:
            return wrns_wren_size_expr(e->as.member.obj) + 3;
        case WE_CALL: {
            int64_t n = wrns_wren_size_expr(e->as.call.callee) + 3;
            for (int i = 0; i < e->as.call.nargs; i++)
                n += wrns_wren_size_expr(e->as.call.args[i]);
            return n;
        }
        case WE_LIST: {
            int64_t n = 3;
            for (int i = 0; i < e->as.list.count; i++)
                n += wrns_wren_size_expr(e->as.list.items[i]);
            return n;
        }
        case WE_MAP: {
            int64_t n = 3;
            for (int i = 0; i < e->as.map.count; i++)
                n += wrns_wren_size_expr(e->as.map.keys[i]) +
                     wrns_wren_size_expr(e->as.map.vals[i]);
            return n;
        }
        case WE_INDEX: {
            int64_t n = wrns_wren_size_expr(e->as.index.obj);
            for (int i = 0; i < e->as.index.nindices; i++)
                n += wrns_wren_size_expr(e->as.index.indices[i]);
            return n + 3;
        }
        case WE_FN:
            return 3;
        default:
            return 1;
    }
}

static int wrns_limit_end_line(WStmt *s) {
    if (s && s->kind == WS_BLOCK && s->native_end_line > 0)
        return s->native_end_line;
    return s ? s->line : 0;
}

static int64_t wrns_wren_size_stmt(WStmt *st) {
    if (!st) return 0;
    switch (st->kind) {
        case WS_BLOCK: {
            int64_t n = 0;
            for (int i = 0; i < st->as.block.n; i++)
                n += wrns_wren_size_stmt(st->as.block.items[i]);
            return n;
        }
        case WS_VAR:
            return wrns_wren_size_expr(st->as.var.init) + 3;
        case WS_EXPR:
            return wrns_wren_size_expr(st->as.expr.expr) + 1;
        case WS_IF:
            return wrns_wren_size_expr(st->as.ifs.cond) + 3 +
                   wrns_wren_size_stmt(st->as.ifs.then_s) +
                   (st->as.ifs.else_s ? wrns_wren_size_stmt(st->as.ifs.else_s) + 3 : 0);
        case WS_WHILE:
            return wrns_wren_size_expr(st->as.whiles.cond) + 3 +
                   wrns_wren_size_stmt(st->as.whiles.body) + 3;
        case WS_FOR: {
            int64_t e = st->as.fors.collection
                ? wrns_wren_size_expr(st->as.fors.iterable)
                : wrns_wren_size_expr(st->as.fors.start) +
                  wrns_wren_size_expr(st->as.fors.end);
            return e + wrns_wren_size_stmt(st->as.fors.body) + 12;
        }
        case WS_RETURN:
            return wrns_wren_size_expr(st->as.ret) + 1;
        case WS_CLASS:
            return 0;
        case WS_IMPORT:
            return 0;
        default:
            return 3;
    }
}

static void wrns_limit_stmt(WrnLimitCtx *ctx, WStmt *st) {
    if (!st || ctx->overflow) return;
    switch (st->kind) {
        case WS_BLOCK:
            for (int i = 0; i < st->as.block.n; i++)
                wrns_limit_stmt(ctx, st->as.block.items[i]);
            break;
        case WS_VAR:
            break;
        case WS_EXPR:
            break;
        case WS_IF: {
            int64_t t = wrns_wren_size_stmt(st->as.ifs.then_s);
            if (t + (st->as.ifs.else_s ? 3 : 0) > 65536)
                w_error_collect(wrns_limit_end_line(st->as.ifs.then_s), 1,
                                "Too much code to jump over.");
            wrns_limit_stmt(ctx, st->as.ifs.then_s);
            wrns_limit_stmt(ctx, st->as.ifs.else_s);
            break;
        }
        case WS_WHILE: {
            int64_t b = wrns_wren_size_stmt(st->as.whiles.body);
            if (b + 3 > 65536)
                w_error_collect(wrns_limit_end_line(st->as.whiles.body), 1,
                                "Too much code to jump over.");
            wrns_limit_stmt(ctx, st->as.whiles.body);
            break;
        }
        case WS_FOR: {
            int64_t b = wrns_wren_size_stmt(st->as.fors.body);
            if (b + 16 > 65536)
                w_error_collect(wrns_limit_end_line(st->as.fors.body), 1,
                                "Too much code to jump over.");
            wrns_limit_stmt(ctx, st->as.fors.body);
            break;
        }
        case WS_RETURN:
            break;
        default:
            break;
    }
}

static void wrns_limit_stmt_consts(WrnLimitCtx *ctx, WStmt *st) {
    if (!st || ctx->overflow) return;
    switch (st->kind) {
        case WS_BLOCK:
            for (int i = 0; i < st->as.block.n; i++)
                wrns_limit_stmt_consts(ctx, st->as.block.items[i]);
            break;
        case WS_VAR: wrns_limit_const_expr(ctx, st->as.var.init); break;
        case WS_EXPR: wrns_limit_const_expr(ctx, st->as.expr.expr); break;
        case WS_IF:
            wrns_limit_const_expr(ctx, st->as.ifs.cond);
            wrns_limit_stmt_consts(ctx, st->as.ifs.then_s);
            wrns_limit_stmt_consts(ctx, st->as.ifs.else_s);
            break;
        case WS_WHILE:
            wrns_limit_const_expr(ctx, st->as.whiles.cond);
            wrns_limit_stmt_consts(ctx, st->as.whiles.body);
            break;
        case WS_FOR:
            if (st->as.fors.collection)
                wrns_limit_const_expr(ctx, st->as.fors.iterable);
            else {
                wrns_limit_const_expr(ctx, st->as.fors.start);
                wrns_limit_const_expr(ctx, st->as.fors.end);
            }
            wrns_limit_stmt_consts(ctx, st->as.fors.body);
            break;
        case WS_RETURN: wrns_limit_const_expr(ctx, st->as.ret); break;
        default: break;
    }
}

static void wrns_check_limits(WProgram *p) {
    for (int mi = 0; mi < p->nmodules; mi++) {
        WModule *mod = p->modules[mi];
        if (mod->native_load_failed || mod->native_compile_failed) continue;
        WrnLimitCtx ctx;
        memset(&ctx, 0, sizeof(ctx));
        for (int i = 0; i < mod->ntop; i++) {
            wrns_limit_stmt_consts(&ctx, mod->top[i]);
            if (ctx.overflow) break;
        }
        if (!ctx.overflow) {
            for (int i = 0; i < mod->ntop && !ctx.overflow; i++)
                wrns_limit_stmt(&ctx, mod->top[i]);
        }
        free(ctx.slots);
    }
    for (int ci = 0; ci < p->nclasses; ci++) {
        WClass *c = p->classes[ci];
        if (c->module && (c->module->native_load_failed ||
                          c->module->native_compile_failed)) continue;
        for (int j = 0; j < c->nmethods; j++) {
            WMethod *m = &c->methods[j];
            if (m->is_foreign) continue;
            WrnLimitCtx ctx;
            memset(&ctx, 0, sizeof(ctx));
            if (m->kind == WM_GETTER && m->getter_expr)
                wrns_limit_const_expr(&ctx, m->getter_expr);
            else
                wrns_limit_stmt_consts(&ctx, m->body);
            if (!ctx.overflow && m->body) wrns_limit_stmt(&ctx, m->body);
            free(ctx.slots);
        }
    }
    for (int i = 0; i < p->nclosures; i++) {
        WClosure *cl = p->closures[i];
        WrnLimitCtx ctx;
        memset(&ctx, 0, sizeof(ctx));
        wrns_limit_stmt_consts(&ctx, cl->body);
        if (!ctx.overflow && cl->body) wrns_limit_stmt(&ctx, cl->body);
        free(ctx.slots);
    }
}

static void wrns_prepare(WrnSema *s) {
    WProgram *p = s->info->program;
    for (int i = 0; i < p->nclasses; i++) {
        WClass *c = p->classes[i];
        if (!c->module)
            w_error(c->line, c->col, "internal error: class has no module");
        if (c->native_nested) continue;
        if (strcmp(c->name, "System") == 0)
            w_error(c->line, c->col, "class name 'System' is reserved");
        for (int j = 0; j < i; j++) {
            if (p->classes[j]->module == c->module &&
                !p->classes[j]->native_nested &&
                strcmp(p->classes[j]->name, c->name) == 0)
                w_error(c->line, c->col, "duplicate class '%s'", c->name);
        }
    }
    for (int i = 0; i < p->nclasses; i++) {
        WClass *c = p->classes[i];
        if (c->native_parent_nonclass || !c->parent_name) continue;
        WClass *parent = wrns_find_class_in(c->module, c->parent_name);
        if (parent) {
            if (parent == c)
                w_error(c->line, c->col, "class '%s' cannot inherit from itself", c->name);
            c->parent = parent;
            continue;
        }
        if (strcmp(c->parent_name, "Sequence") == 0) {
            c->native_parent_sequence = true;
            continue;
        }
        if (wrns_builtin_class_id(c->parent_name)) {
            c->native_parent_builtin = true;
            continue;
        }
        bool module_var = false;
        if (c->module) {
            for (int t = 0; t < c->module->ntop; t++) {
                WStmt *ms = c->module->top[t];
                if (ms->kind == WS_VAR && ms->as.var.local &&
                    strcmp(ms->as.var.local->name, c->parent_name) == 0) {
                    module_var = true;
                    break;
                }
            }
        }
        if (module_var) {
            c->native_parent_dynamic = true;
            continue;
        }
        w_error(c->line, c->col, "unknown superclass '%s'", c->parent_name);
    }
    for (int i = 0; i < p->nclasses; i++) {
        WClass *c = p->classes[i];
        int steps = 0;
        for (WClass *k = c; k; k = k->parent) {
            if (++steps > p->nclasses)
                w_error(c->line, c->col, "inheritance cycle involving '%s'", c->name);
        }
    }
    for (int i = 0; i < p->nclasses; i++) {
        WClass *c = p->classes[i];
        for (int j = 0; j < c->nmethods; j++) {
            WMethod *m = &c->methods[j];
            if (m->kind == WM_GETTER) {
                m->native_sym = wrn_getter_symbol(s->arena, s->info, m->name);
            } else if (m->kind == WM_SETTER) {
                m->native_sym = wrn_setter_symbol(s->arena, s->info, m->name);
            } else {
                m->native_sym = wrn_method_symbol(s->arena, s->info, m->name, m->nparams);
            }
            for (int k = 0; k < j; k++) {
                WMethod *o = &c->methods[k];
                if (o->native_sym == m->native_sym &&
                    o->is_static == m->is_static) {
                    w_error_collect(m->line, m->col,
                                    "duplicate method signature '%s' in class '%s' (native profile overloads by arity only)",
                                    m->name, c->name);
                }
            }
            if (m->kind == WM_GETTER && m->getter_expr)
                wrns_collect_expr(s, c, m->getter_expr);
            else
                wrns_collect_stmt(s, c, m->body);
        }
    }
    /* Field offsets place subclass fields after the full inherited prefix. */
    int max_depth = 0;
    for (int i = 0; i < p->nclasses; i++) {
        int d = wrns_class_depth(p->classes[i]);
        if (d > max_depth) max_depth = d;
    }
    for (int depth = 0; depth <= max_depth; depth++) {
        for (int i = 0; i < p->nclasses; i++) {
            WClass *c = p->classes[i];
            if (wrns_class_depth(c) != depth) continue;
            int base = c->parent ? c->parent->native_total_fields : 0;
            for (int f = 0; f < c->nfields; f++) c->fields[f].slot = base + f;
            c->native_total_fields = base + c->nfields;
        }
    }
    for (int i = 0; i < p->nclasses; i++) {
        WClass *c = p->classes[i];
        if (c->native_kind == WRN_CLASS_NATIVE_RANDOM) {
            /* Foreign Random stores 16 WELL512a words plus its current index. */
            c->native_total_fields = 17;
        }
    }
    /* Every module-level name (own vars, own classes, and imported names) has
     * a static module variable slot. Imports are copied into their slot when
     * the import statement executes, matching Wren's runtime module model. */
    for (int mi = 0; mi < p->nmodules; mi++) {
        WModule *mod = p->modules[mi];
        mod->native_id = mi;
        for (int i = 0; i < mod->ntop; i++) {
            WStmt *st = mod->top[i];
            if (st->kind != WS_VAR) continue;
            WLocal *l = st->as.var.local;
            if (wrns_find_class_in(mod, l->name))
                w_error(l->line, l->col, "module variable '%s' conflicts with a class name", l->name);
            l->native_defined = false;
            l->native_first_use_line = 0;
            wrns_add_global(s, mod, l);
        }
        for (int k = 0; k < mod->nclasses; k++) {
            WClass *c = mod->classes[k];
            if (c->native_nested) continue;
            c->native_export = wrns_new_module_local(s, c->name, c->line, c->col);
            wrns_push_global(s, mod, c->native_export);
        }
        for (int i = 0; i < mod->nimports; i++) {
            WImport *imp = &mod->imports[i];
            if (!imp->local_name) continue;
            int iline = imp->line > 0 ? imp->line : 1;
            int icol = imp->col > 0 ? imp->col : 1;
            for (int k = 0; k < mod->nclasses; k++) {
                if (strcmp(mod->classes[k]->name, imp->local_name) == 0)
                    w_error(iline, icol,
                            "module variable '%s' is already defined", imp->local_name);
            }
            for (int k = 0; k < mod->nglobals; k++) {
                if (strcmp(mod->globals[k]->name, imp->local_name) == 0)
                    w_error(iline, icol,
                            "module variable '%s' is already defined", imp->local_name);
            }
            imp->local = wrns_new_module_local(s, imp->local_name, 1, 1);
            wrns_push_global(s, mod, imp->local);
        }
    }
    /* Resolve imported variable copy sources after all module slots exist so
     * cyclic and transitive imports can be linked in either order. */
    for (int mi = 0; mi < p->nmodules; mi++) {
        WModule *mod = p->modules[mi];
        for (int i = 0; i < mod->nimports; i++) {
            WImport *imp = &mod->imports[i];
            if (!imp->module || !imp->source_name) continue;
            WLocal *src = NULL;
            for (int k = 0; k < imp->module->nglobals; k++) {
                if (strcmp(imp->module->globals[k]->name, imp->source_name) == 0) {
                    src = imp->module->globals[k];
                    break;
                }
            }
            imp->source_local = src;
        }
    }
    for (int mi = 0; mi < p->nmodules; mi++) {
        WModule *mod = p->modules[mi];
        for (int i = 0; i < mod->ntop; i++)
            wrns_resolve_nested_import_sources(mod, mod->top[i]);
    }
    for (int i = 0; i < p->nclasses; i++) {
        WClass *c = p->classes[i];
        if ((c->parent || c->native_parent_dynamic) && c->parent_name &&
            !c->native_parent_slot)
            c->native_parent_slot = wrns_find_global_in(c->module,
                                                        c->parent_name);
        if (c->native_attrs_self || c->native_attrs_methods) {
            WLocal *al = wrns_new_module_local(s, "attrs", c->line, c->col);
            if (s->info->nglobals == s->info->capglobals) {
                int ncap = s->info->capglobals ? s->info->capglobals * 2 : 16;
                s->info->globals = (WLocal **)w_array_grow(s->arena,
                                                           s->info->globals,
                                                           (size_t)s->info->nglobals,
                                                           (size_t)ncap,
                                                           sizeof(WLocal *));
                s->info->capglobals = ncap;
            }
            s->info->globals[s->info->nglobals++] = al;
            c->native_attrs_local = al;
        }
    }
    wrns_check_limits(p);
}

/* ------------------------------------------- numeric fast-path analysis */

static int wrns_num_expr_type(WExpr *e) {
    if (!e) return 0;
    int t = 0;
    switch (e->kind) {
        case WE_INT:
        case WE_FLOAT:
            t = 1;
            break;
        case WE_BOOL:
            t = 2;
            break;
        case WE_VAR:
            if (e->upval_ref) {
                t = 1;
                break;
            }
            if (!e->local || e->local->native_ty == 0) return 0;
            t = e->local->native_ty;
            break;
        case WE_FIELD:
            if (!e->field || e->static_field_owner) return 0;
            t = 1;
            break;
        case WE_BINARY: {
            int lt = wrns_num_expr_type(e->as.binary.left);
            int rt = wrns_num_expr_type(e->as.binary.right);
            if (!lt || !rt) return 0;
            WBinOp op = e->as.binary.op;
            if (op == WB_ADD || op == WB_SUB || op == WB_MUL ||
                op == WB_DIV || op == WB_MOD) {
                if (lt != 1 || rt != 1) return 0;
                t = 1;
            } else if (op == WB_EQ || op == WB_NE || op == WB_LT ||
                       op == WB_LE || op == WB_GT || op == WB_GE) {
                if (lt != 1 || rt != 1) return 0;
                t = 2;
            } else if (op == WB_AND || op == WB_OR) {
                if (lt != 2 || rt != 2) return 0;
                t = 2;
            } else if (op == WB_BITAND || op == WB_BITOR ||
                       op == WB_BITXOR || op == WB_SHL || op == WB_SHR) {
                if (lt != 1 || rt != 1) return 0;
                t = 1;
            } else {
                return 0;
            }
            break;
        }
        case WE_UNARY: {
            int ot = wrns_num_expr_type(e->as.unary.operand);
            if (e->as.unary.op == WU_NEG || e->as.unary.op == WU_BITNOT) {
                if (ot != 1) return 0;
                t = 1;
            } else if (e->as.unary.op == WU_NOT) {
                if (ot != 2) return 0;
                t = 2;
            } else {
                return 0;
            }
            break;
        }
        case WE_TERNARY: {
            int ct = wrns_num_expr_type(e->as.ternary.cond);
            int at = wrns_num_expr_type(e->as.ternary.then_e);
            int bt = wrns_num_expr_type(e->as.ternary.else_e);
            if (ct != 2 || at == 0 || at != bt) return 0;
            t = at;
            break;
        }
        case WE_ASSIGN: {
            WExpr *target = e->as.assign.target;
            int rt = wrns_num_expr_type(e->as.assign.value);
            if (rt == 0) return 0;
            if (target->kind == WE_VAR && target->upval_ref) {
                if (rt != 1) return 0;
                t = 1;
                break;
            }
            if (target->kind == WE_VAR && target->local &&
                target->local->native_ty != 0 &&
                rt == target->local->native_ty) {
                t = target->local->native_ty;
                break;
            }
            if (target->kind == WE_FIELD && target->field &&
                !target->static_field_owner) {
                if (rt != 1) return 0;
                t = 1;
                break;
            }
            return 0;
        }
        case WE_COMPOUND: {
            WExpr *target = e->as.assign.target;
            if (e->as.assign.op != WB_ADD && e->as.assign.op != WB_SUB &&
                e->as.assign.op != WB_MUL && e->as.assign.op != WB_DIV &&
                e->as.assign.op != WB_MOD)
                return 0;
            bool ok_target = false;
            if (target->kind == WE_VAR && target->upval_ref) ok_target = true;
            if (target->kind == WE_VAR && target->local &&
                target->local->native_ty == 1) ok_target = true;
            if (target->kind == WE_FIELD && target->field &&
                !target->static_field_owner) ok_target = true;
            if (!ok_target) return 0;
            if (wrns_num_expr_type(e->as.assign.value) != 1) return 0;
            t = 1;
            break;
        }
        case WE_CALL: {
            if (e->call_kind == WCALL_PRINT || e->call_kind == WCALL_WRITE ||
                e->call_kind == WCALL_PRINTALL || e->call_kind == WCALL_WRITEALL ||
                !e->method)
                return 0;
            WMethod *m = e->method;
            if (m->kind != WM_METHOD || !m->is_static || !m->native_numeric_fast)
                return 0;
            if (e->as.call.nargs != m->nparams) return 0;
            for (int i = 0; i < e->as.call.nargs; i++) {
                if (wrns_num_expr_type(e->as.call.args[i]) != 1) return 0;
            }
            t = 1;
            break;
        }
        default:
            return 0;
    }
    e->native_ty = t;
    return t;
}

static bool wrns_num_check_stmt(WStmt *st);

static bool wrns_num_check_stmt(WStmt *st) {
    if (!st) return true;
    switch (st->kind) {
        case WS_CLASS:
            return true;
        case WS_BLOCK:
            for (int i = 0; i < st->as.block.n; i++)
                if (!wrns_num_check_stmt(st->as.block.items[i])) return false;
            return true;
        case WS_VAR: {
            WLocal *l = st->as.var.local;
            if (l->is_global) return false;
            int t = wrns_num_expr_type(st->as.var.init);
            if (t == 0) return false;
            l->native_ty = t;
            return true;
        }
        case WS_EXPR:
            return wrns_num_expr_type(st->as.expr.expr) != 0;
        case WS_IF:
            if (wrns_num_expr_type(st->as.ifs.cond) != 2) return false;
            if (!wrns_num_check_stmt(st->as.ifs.then_s)) return false;
            return !st->as.ifs.else_s || wrns_num_check_stmt(st->as.ifs.else_s);
        case WS_WHILE:
            if (wrns_num_expr_type(st->as.whiles.cond) != 2) return false;
            return wrns_num_check_stmt(st->as.whiles.body);
        case WS_FOR:
            if (st->as.fors.collection) return false;
            if (wrns_num_expr_type(st->as.fors.start) != 1 ||
                wrns_num_expr_type(st->as.fors.end) != 1)
                return false;
            st->as.fors.local->native_ty = 1;
            return wrns_num_check_stmt(st->as.fors.body);
        case WS_BREAK:
        case WS_CONTINUE:
            return true;
        case WS_RETURN:
            return st->as.ret && wrns_num_expr_type(st->as.ret) == 1;
        case WS_IMPORT:
            return false;
    }
    return false;
}

static bool wrns_num_all_returns(WStmt *st) {
    if (!st) return false;
    switch (st->kind) {
        case WS_RETURN:
            return true;
        case WS_BLOCK:
            for (int i = 0; i < st->as.block.n; i++)
                if (wrns_num_all_returns(st->as.block.items[i])) return true;
            return false;
        case WS_IF:
            return st->as.ifs.else_s &&
                   wrns_num_all_returns(st->as.ifs.then_s) &&
                   wrns_num_all_returns(st->as.ifs.else_s);
        default:
            return false;
    }
}

static bool wrns_num_ctor_expr_ok(WExpr *e) {
    if (!e) return true;
    switch (e->kind) {
        case WE_FIELD:
            return false;
        case WE_ASSIGN:
            if (e->as.assign.target->kind == WE_FIELD) {
                if (!e->as.assign.target->field ||
                    e->as.assign.target->static_field_owner) return false;
                return wrns_num_ctor_expr_ok(e->as.assign.value);
            }
            return wrns_num_ctor_expr_ok(e->as.assign.target) &&
                   wrns_num_ctor_expr_ok(e->as.assign.value);
        case WE_COMPOUND:
            if (e->as.assign.target->kind == WE_FIELD) return false;
            return wrns_num_ctor_expr_ok(e->as.assign.target) &&
                   wrns_num_ctor_expr_ok(e->as.assign.value);
        case WE_BINARY:
            return wrns_num_ctor_expr_ok(e->as.binary.left) &&
                   wrns_num_ctor_expr_ok(e->as.binary.right);
        case WE_UNARY:
            return wrns_num_ctor_expr_ok(e->as.unary.operand);
        case WE_TERNARY:
            return wrns_num_ctor_expr_ok(e->as.ternary.cond) &&
                   wrns_num_ctor_expr_ok(e->as.ternary.then_e) &&
                   wrns_num_ctor_expr_ok(e->as.ternary.else_e);
        case WE_CALL:
            for (int i = 0; i < e->as.call.nargs; i++)
                if (!wrns_num_ctor_expr_ok(e->as.call.args[i])) return false;
            return true;
        default:
            return true;
    }
}

static bool wrns_num_ctor_stmt_ok(WStmt *st) {
    if (!st) return true;
    switch (st->kind) {
        case WS_BLOCK:
            for (int i = 0; i < st->as.block.n; i++)
                if (!wrns_num_ctor_stmt_ok(st->as.block.items[i])) return false;
            return true;
        case WS_VAR:
            return wrns_num_ctor_expr_ok(st->as.var.init);
        case WS_EXPR:
            return wrns_num_ctor_expr_ok(st->as.expr.expr);
        case WS_IF:
            return wrns_num_ctor_expr_ok(st->as.ifs.cond) &&
                   wrns_num_ctor_stmt_ok(st->as.ifs.then_s) &&
                   wrns_num_ctor_stmt_ok(st->as.ifs.else_s);
        case WS_WHILE:
            return wrns_num_ctor_expr_ok(st->as.whiles.cond) &&
                   wrns_num_ctor_stmt_ok(st->as.whiles.body);
        case WS_FOR:
            return wrns_num_ctor_expr_ok(st->as.fors.start) &&
                   wrns_num_ctor_expr_ok(st->as.fors.end) &&
                   wrns_num_ctor_stmt_ok(st->as.fors.body);
        case WS_BREAK:
        case WS_CONTINUE:
            return true;
        case WS_RETURN:
            return false;
        default:
            return false;
    }
}

static void wrns_compute_numeric_fast(WProgram *program) {
    for (int i = 0; i < program->nclasses; i++) {
        WClass *c = program->classes[i];
        for (int j = 0; j < c->nmethods; j++) {
            WMethod *m = &c->methods[j];
            m->native_numeric_fast =
                (m->kind == WM_METHOD || m->kind == WM_GETTER ||
                 m->kind == WM_SETTER || m->kind == WM_CTOR) &&
                !m->is_foreign && c->native_kind == 0;
            if (m->kind == WM_GETTER && m->getter_expr &&
                (m->getter_expr->kind == WE_INT ||
                 m->getter_expr->kind == WE_FLOAT ||
                 m->getter_expr->kind == WE_BOOL ||
                 m->getter_expr->kind == WE_NULL))
                m->native_numeric_fast = false;
            if (m->kind == WM_CTOR && m->body &&
                m->body->kind == WS_BLOCK && m->body->as.block.n == 0)
                m->native_numeric_fast = false;
        }
    }
    bool changed = true;
    while (changed) {
        changed = false;
        for (int i = 0; i < program->nclasses; i++) {
            WClass *c = program->classes[i];
            for (int j = 0; j < c->nmethods; j++) {
                WMethod *m = &c->methods[j];
                if (!m->native_numeric_fast) continue;
                for (int k = 0; k < m->nparams; k++)
                    m->params[k].local->native_ty = 1;
                bool ok;
                if (m->kind == WM_GETTER && m->getter_expr)
                    ok = wrns_num_expr_type(m->getter_expr) == 1;
                else if (m->kind == WM_CTOR)
                    ok = wrns_num_ctor_stmt_ok(m->body) &&
                         wrns_num_check_stmt(m->body);
                else if (m->kind == WM_SETTER)
                    ok = wrns_num_check_stmt(m->body) &&
                         wrns_num_all_returns(m->body);
                else
                    ok = wrns_num_check_stmt(m->body) &&
                         wrns_num_all_returns(m->body);
                if (!ok) {
                    m->native_numeric_fast = false;
                    changed = true;
                }
            }
        }
    }
    for (int i = 0; i < program->nclosures; i++) {
        WClosure *cl = program->closures[i];
        cl->native_numeric_fast = false;
        for (int k = 0; k < cl->nparams; k++)
            cl->params[k].local->native_ty = 1;
        bool ok = cl->body && wrns_num_check_stmt(cl->body) &&
                  wrns_num_all_returns(cl->body);
        if (ok) cl->native_numeric_fast = true;
    }
}

static void wrns_intern_builtins(WArena *arena, WrnInfo *info) {
    static const char *getters[] = {
        "abs", "floor", "ceil", "round", "truncate", "sign",
        "isInteger", "isInfinity", "isNan", "count", "toString", "arity",
        "isDone", "from", "to", "min", "max", "isInclusive",
        "toList", "isEmpty", "keys", "values", "key", "value",
        "bytes", "codePoints", "type", "attributes", "self", "methods",
        "acos", "asin", "atan", "cbrt", "cos", "exp", "fraction",
        "log", "log2", "sin", "sqrt", "tan", "pi", "largest", "smallest",
        "minSafeInteger", "maxSafeInteger", "name", "supertype",
        "current", "error"
    };
    static const char *methods[][2] = {
        {"contains", "1"}, {"startsWith", "1"}, {"endsWith", "1"},
        {"add", "1"}, {"containsKey", "1"},
        {"all", "1"}, {"any", "1"}, {"count", "1"}, {"each", "1"},
        {"map", "1"}, {"where", "1"}, {"take", "1"}, {"skip", "1"},
        {"reduce", "1"}, {"reduce", "2"}, {"join", "0"}, {"join", "1"},
        {"addAll", "1"}, {"clear", "0"}, {"insert", "2"}, {"removeAt", "1"},
        {"remove", "1"}, {"indexOf", "1"}, {"indexOf", "2"}, {"swap", "2"},
        {"sort", "0"}, {"sort", "1"}, {"iterate", "1"}, {"iteratorValue", "1"},
        {"split", "1"}, {"replace", "2"},
        {"trim", "0"}, {"trim", "1"},
        {"trimStart", "0"}, {"trimStart", "1"},
        {"trimEnd", "0"}, {"trimEnd", "1"},
        {"fromCodePoint", "1"}, {"fromByte", "1"},
        {"new", "0"}, {"new", "1"}, {"filled", "2"},
        {"print", "0"}, {"print", "1"}, {"write", "0"}, {"write", "1"},
        {"yield", "0"}, {"yield", "1"}, {"abort", "1"},
        {"eval", "1"}, {"compile", "1"}, {"compileExpression", "1"},
        {"getModuleVariables", "1"},
        {"atan", "1"}, {"clamp", "2"}, {"max", "1"}, {"min", "1"},
        {"pow", "1"}, {"same", "2"}, {"fromString", "1"},
        {"printAll", "1"}, {"writeAll", "1"}, {"new", "2"},
        {"suspend", "0"}, {"try", "0"}, {"try", "1"},
        {"transfer", "0"}, {"transfer", "1"}, {"transferError", "1"}
    };
    static const char *binops[] = {
        "+", "-", "*", "/", "%", "<", ">", "<=", ">=", "==", "!=",
        "&", "|", "^", "<<", ">>", "is"
    };
    static const char *unops[] = {"-", "!", "~"};
    for (size_t i = 0; i < sizeof(getters) / sizeof(getters[0]); i++)
        (void)wrn_getter_symbol(arena, info, getters[i]);
    for (size_t i = 0; i < sizeof(methods) / sizeof(methods[0]); i++)
        (void)wrn_method_symbol(arena, info, methods[i][0], atoi(methods[i][1]));
    for (size_t i = 0; i < sizeof(binops) / sizeof(binops[0]); i++)
        (void)wrn_method_symbol(arena, info, binops[i], 1);
    for (size_t i = 0; i < sizeof(unops) / sizeof(unops[0]); i++)
        (void)wrn_method_symbol(arena, info, unops[i], 0);
    for (int n = 0; n <= 16; n++)
        (void)wrn_method_symbol(arena, info, "call", n);
}

static WrnInfo *wren_native_analyze(WProgram *program, WArena *arena) {
    WrnInfo *info = (WrnInfo *)w_alloc(arena, sizeof(*info));
    info->program = program;
    WrnSema s;
    memset(&s, 0, sizeof(s));
    s.arena = arena;
    s.info = info;
    info->tostring_sym = wrn_getter_symbol(arena, info, "toString");
    wrns_intern_builtins(arena, info);
    wrns_prepare(&s);
    if (w_native_diag_errors) exit(65);

    for (int mi = 0; mi < program->nmodules; mi++) {
        WModule *mod = program->modules[mi];
        s.current_module = mod;
        s.current_class = NULL;
        s.current_method = NULL;
        s.current_closure = NULL;
        s.current_fn = NULL;
        s.native_nlocals = 1;
        wrns_scope_push(&s);
        if (!mod->native_load_failed) {
            w_native_diag_errors = 0;
            for (int i = 0; i < mod->ntop; i++)
                wrns_resolve_stmt(&s, mod->top[i]);
        }
        wrns_scope_pop(&s);
        if (w_native_diag_errors) {
            if (!program->root || mod == program->root) exit(65);
            mod->native_compile_failed = true;
            w_native_diag_errors = 0;
        }
    }
    for (int mi = 0; mi < program->nmodules; mi++) {
        WModule *mod = program->modules[mi];
        for (int k = 0; k < mod->nglobals; k++)
            mod->globals[k]->native_defined = true;
    }

    for (int i = 0; i < program->nclasses; i++) {
        WClass *c = program->classes[i];
        if (c->module && (c->module->native_load_failed ||
                          c->module->native_compile_failed))
            continue;
        for (int j = 0; j < c->nmethods; j++) {
            WMethod *m = &c->methods[j];
            if (m->is_foreign) continue;
            s.current_module = c->module;
            s.current_class = c;
            s.current_method = m;
            s.current_closure = NULL;
            s.current_fn = m;
            s.loop_depth = 0;
            int saved_nlocals = s.native_nlocals;
            s.native_nlocals = 1;
            wrns_scope_push(&s);
            for (int k = 0; k < m->nparams; k++)
                wrns_scope_declare(&s, m->params[k].local);
            if (m->kind == WM_GETTER && m->getter_expr)
                wrns_resolve_expr(&s, m->getter_expr);
            else
                wrns_resolve_body(&s, m->body);
            wrns_scope_pop(&s);
            s.native_nlocals = saved_nlocals;
        }
    }
    s.current_module = NULL;
    s.current_class = NULL;
    s.current_method = NULL;
    s.current_closure = NULL;
    s.current_fn = NULL;
    if (w_native_diag_errors) exit(65);
    wrns_compute_numeric_fast(program);
    return info;
}
