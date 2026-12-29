/* A GPU forall may own several independent output elements per iteration.
 * Every thread still owns one loop index, so writes stay disjoint and
 * consecutive stores keep their source order. */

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

static bool grid_multi_loop(Stmt *loop) {
    Symbol *outputs[MAX_GRID_OUTPUTS];
    int count = 0, stores = 0;
    for (Stmt *s = loop->body; s; s = s->next) {
        if (grid_local(s)) continue;
        if (!grid_multi_target(s, loop)) return false;
        if (!grid_listed(s->symbol, outputs, count)) {
            if (count == MAX_GRID_OUTPUTS) return false;
            outputs[count++] = s->symbol;
        }
        stores++;
    }
    if (stores < 2) return false;
    bool inplace = g_cf.target_arch == ARCH_CUDA;
    for (Stmt *s = loop->body; s; s = s->next)
        if (s->value && !grid_multi_expr(s->value, outputs, count, loop->symbol, inplace))
            return false;
    return true;
}
