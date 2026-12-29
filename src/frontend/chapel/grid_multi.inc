/* A GPU forall may own several independent output elements per iteration.
 * Every thread still owns one loop index, so writes stay disjoint and
 * consecutive stores keep their source order. Conditional statements keep
 * their predicates inside that same per-index ownership. */

enum { MAX_GRID_OUTPUTS = 8 };

static bool grid_listed(Symbol *s, Symbol **outputs, int count) {
    for (int i = 0; i < count; i++)
        if (outputs[i] == s) return true;
    return false;
}

static bool grid_multi_expr(Expr *e, Symbol **outputs, int count, Symbol *iv,
                            bool inplace) {
    if (!e) return true;
    switch (e->kind) {
    case LITERAL: return true;
    case VARIABLE: return !e->symbol->domain && !e->symbol->pointer;
    case INDEX:
        if (inplace && grid_listed(e->symbol, outputs, count))
            return e->left->kind == VARIABLE && e->left->symbol == iv && !e->right;
        return e->symbol->pointer && (e->symbol->immutable || e->symbol->shared) &&
               grid_multi_expr(e->left, outputs, count, iv, inplace) &&
               grid_multi_expr(e->right, outputs, count, iv, inplace);
    case REDUCE:
        return e->right &&
               grid_multi_expr(e->left, outputs, count, iv, inplace) &&
               grid_multi_expr(e->right, outputs, count, iv, inplace);
    case UNARY: case CAST: case PACKED_LOAD: case MATH_CALL: case BINARY:
    case MINIMUM: case MAXIMUM:
        return grid_multi_expr(e->left, outputs, count, iv, inplace) &&
               grid_multi_expr(e->right, outputs, count, iv, inplace);
    default: return false;
    }
}

static bool grid_multi_target(Stmt *s, Stmt *loop) {
    if (s->kind != ASSIGN || strcmp(s->token.text, "=") || !s->symbol->pointer ||
        s->symbol->shared || !s->target || s->target->kind != INDEX ||
        s->target->left->kind != VARIABLE || s->target->left->symbol != loop->symbol)
        return false;
    Domain *view = s->symbol->view;
    if (view) return view->rank == 1 &&
                         output_axis(s->target->left, loop->symbol, view->hi[0], loop->high);
    return !s->target->right;
}

static bool grid_multi_collect(Stmt *body, Stmt *loop, Symbol **outputs,
                               int *count, int *stores, bool *conditional) {
    for (Stmt *s = body; s; s = s->next) {
        if (grid_local(s)) continue;
        if (s->kind == IF_STMT) {
            *conditional = true;
            if (!grid_multi_collect(s->body, loop, outputs, count, stores, conditional) ||
                !grid_multi_collect(s->other, loop, outputs, count, stores, conditional))
                return false;
            continue;
        }
        if (!grid_multi_target(s, loop)) return false;
        if (!grid_listed(s->symbol, outputs, *count)) {
            if (*count == MAX_GRID_OUTPUTS) return false;
            outputs[(*count)++] = s->symbol;
        }
        (*stores)++;
    }
    return true;
}

static bool grid_multi_check(Stmt *body, Symbol **outputs, int count, Symbol *iv,
                             bool inplace) {
    for (Stmt *s = body; s; s = s->next) {
        if (s->value && !grid_multi_expr(s->value, outputs, count, iv, inplace))
            return false;
        if (s->kind == IF_STMT &&
            (!grid_multi_check(s->body, outputs, count, iv, inplace) ||
             !grid_multi_check(s->other, outputs, count, iv, inplace)))
            return false;
    }
    return true;
}

/* Leave the existing single-store path unchanged so its reduction and
 * in-place handling stay specialized. Claim multi-store bodies, branches
 * and statements the old path rejects after the first store. */
static bool grid_multi_simple(Stmt *body) {
    Stmt *s = body;
    while (s && grid_local(s)) s = s->next;
    return s && s->kind == ASSIGN && !s->next;
}

static bool grid_multi_loop(Stmt *loop) {
    Symbol *outputs[MAX_GRID_OUTPUTS];
    int count = 0, stores = 0;
    bool conditional = false;
    if (!grid_multi_collect(loop->body, loop, outputs, &count, &stores, &conditional))
        return false;
    if (!stores || (!conditional && grid_multi_simple(loop->body) && stores == 1))
        return false;
    bool inplace = g_cf.target_arch == ARCH_CUDA;
    return grid_multi_check(loop->body, outputs, count, loop->symbol, inplace);
}
