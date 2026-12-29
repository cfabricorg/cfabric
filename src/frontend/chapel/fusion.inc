/* Eliminate a round trip through the output when consecutive parallel
 * loops own exactly the same elements. Keep a typed local at every stage,
 * including when an activation reads the previous value more than once. */
static bool parallel_axis(Stmt *loop) {
    return loop && loop->kind == FOR_STMT && !loop->domain && !loop->inclusive &&
           (!strcmp(loop->token.text, "forall") || !strcmp(loop->token.text, "foreach")) &&
           loop->value->kind == LITERAL && !strcmp(loop->value->token.text, "0") &&
           loop->high->kind == VARIABLE;
}

static bool same_axis(Stmt *a, Stmt *b) {
    return parallel_axis(b) && a->high->symbol == b->high->symbol &&
           a->block_size == b->block_size && a->iterations == b->iterations;
}

static bool owns_element(Expr *e, Stmt *rows, bool matrix) {
    if (!e || e->kind != INDEX || e->symbol->view) return false;
    if (matrix) return matrix_output(e, rows);
    return e->left->kind == VARIABLE && e->left->symbol == rows->symbol;
}

typedef struct {
    Stmt *first, *next;
    Symbol *output, *local;
    bool matrix;
} GridStage;

/* Only rewrite scalar expressions. Neither a gather from the old output
 * nor another reduction can move across the original loop boundary. */
static void rebind_stage(Parser *p, GridStage *stage, Expr *e) {
    if (!e) return;
    if (e->kind == INDEX && e->symbol == stage->output) {
        if (!owns_element(e, stage->next, stage->matrix))
            ch_error(p, e->token, "fused forall must read the same output element");
        e->kind = VARIABLE;
        e->symbol = stage->local;
        e->left = e->right = NULL;
        return;
    }
    if (e->kind == VARIABLE) {
        if (e->symbol == stage->next->symbol) e->symbol = stage->first->symbol;
        else if (stage->matrix && e->symbol == stage->next->body->symbol)
            e->symbol = stage->first->body->symbol;
    }
    if (e->kind == REDUCE || e->kind == CALL || e->kind == ARRAY_ARG)
        ch_error(p, e->token, "fused forall requires a pointwise expression");
    rebind_stage(p, stage, e->left);
    rebind_stage(p, stage, e->right);
}

static void fuse_grid_stages(Parser *p, Stmt *rows) {
    if (!parallel_axis(rows) || !rows->next || !rows->body) return;
    bool matrix = grid_matrix(rows);
    Stmt *store = matrix ? rows->body->body : rows->body;
    while (store && grid_local(store)) store = store->next;
    if (!store || store->next || store->kind != ASSIGN || strcmp(store->token.text, "=") ||
        !store->symbol->pointer || store->symbol->type != F32 ||
        !owns_element(store->target, rows, matrix)) return;
    while (rows->next) {
        Stmt *next = rows->next;
        if (!same_axis(rows, next)) return;
        if (matrix && (!same_axis(rows->body, next->body) || next->body->next)) return;
        Stmt *out = matrix ? next->body->body : next->body;
        if (!out || out->next || out->kind != ASSIGN || strcmp(out->token.text, "=") ||
            out->symbol != store->symbol || !owns_element(out->target, next, matrix) ||
            !uses_symbol(out->value, store->symbol)) return;

        Symbol *local = ch_alloc(p, sizeof(*local));
        local->id = ++p->next_id;
        local->type = F32;
        local->immutable = true;
        GridStage stage = {rows, next, store->symbol, local, matrix};
        rebind_stage(p, &stage, out->value);
        out->target = store->target;
        store->kind = DECL;
        store->symbol = local;
        store->target = NULL;
        store->next = out;
        store = out;
        rows->next = next->next;
    }
}
