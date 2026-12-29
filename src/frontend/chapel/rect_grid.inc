/* Each rectangular iteration owns its unique row-major output slot. Use
 * wide arithmetic for the product and leave the physical grid one-dimensional. */
static bool rectangular_store(Stmt *store, Stmt *loop, Domain *d) {
    if (store->kind != ASSIGN || strcmp(store->token.text, "=") ||
        !store->symbol->pointer || store->symbol->shared ||
        !store->target || store->target->kind != INDEX) return false;
    Expr *index = store->target->left;
    Domain *view = store->symbol->view;
    if (view) {
        if (view->rank != 2 || !output_axis(index, loop->indices[0], view->hi[0], d->hi[0]) ||
            !output_axis(store->target->right, loop->indices[1], view->hi[1], d->hi[1])) return false;
    } else {
        if (index->kind != BINARY || strcmp(index->token.text, "+") ||
            index->right->kind != VARIABLE || index->right->symbol != loop->indices[1]) return false;
        Expr *base = index->left;
        if (base->kind != BINARY || strcmp(base->token.text, "*") || base->left->kind != VARIABLE ||
            base->left->symbol != loop->indices[0]) return false;
        Expr *stride = base->right, *cols = d->hi[1];
        if (stride->kind != cols->kind || (cols->kind == VARIABLE ? stride->symbol != cols->symbol :
                                         strcmp(stride->token.text, cols->token.text))) return false;
    }
    return true;
}

static bool rectangular_collect(Stmt *body, Stmt *loop, Domain *d, int *stores) {
    for (Stmt *s = body; s; s = s->next) {
        if (grid_local(s)) continue;
        if (s->kind == IF_STMT) {
            if (!rectangular_collect(s->body, loop, d, stores) ||
                !rectangular_collect(s->other, loop, d, stores)) return false;
            continue;
        }
        if (!rectangular_store(s, loop, d)) return false;
        (*stores)++;
    }
    return true;
}

static bool rectangular_check(Stmt *body, Stmt *loop) {
    for (Stmt *s = body; s; s = s->next) {
        if (s->value && !grid_expr(s->value, NULL, loop->symbol)) return false;
        if (s->kind == IF_STMT &&
            (!rectangular_check(s->body, loop) || !rectangular_check(s->other, loop)))
            return false;
    }
    return true;
}

static bool rectangular_grid(Stmt *loop) {
    Domain *d = loop->domain;
    if (!d || d->rank != 2 || !loop->indices[1] || !strcmp(loop->token.text, "for")) return false;
    for (int i = 0; i < 2; i++) {
        Expr *n = d->hi[i];
        if (d->inclusive[i] || d->lo[i]->kind != LITERAL || strcmp(d->lo[i]->token.text, "0") ||
            !((n->kind == VARIABLE && n->type == I32 && n->symbol->immutable && !n->symbol->pointer) ||
              (n->kind == LITERAL && strtoll(n->token.text, NULL, 10) <= INT32_MAX))) return false;
    }
    int stores = 0;
    if (!rectangular_collect(loop->body, loop, d, &stores) || !stores) return false;
    return rectangular_check(loop->body, loop);
}

static void rectangular_loop(Parser *p, Stmt *loop) {
    Domain *d = loop->domain;
    int row = loop->indices[0]->id, col = loop->indices[1]->id;
    emit(p, "long long ch_rows = ");
    expr(p, d->hi[0]);
    emit(p, ", ch_cols = ");
    expr(p, d->hi[1]);
    emit(p, ";\nif (ch_rows <= 0 || ch_cols <= 0) return;\n"
            "long long lo%d_0 = 0, lo%d_1 = 0;\n"
            "long long ch_end = ch_rows * ch_cols;\n"
            "for (long long ch_pos = __cf_tid(); ch_pos < ch_end; ch_pos += __cf_grid_threads()) {\n"
            "long long v%d = ch_pos / ch_cols, v%d = ch_pos - v%d * ch_cols;\n",
         d->id, d->id, row, col, row);
    statements(p, loop->body);
    emit(p, "}\n");
}
