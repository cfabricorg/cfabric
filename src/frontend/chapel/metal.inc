/* Keep the forall and reductions structured so Metal sees converged SIMD
 * operations, ordinary pointer accesses and a loop it can unroll. Leave
 * binary64 and other unsupported expressions on the netlist path. */
static bool metal_expr(Expr *e) {
    if (!e) return true;
    if (e->kind == CAST && e->type == F32 && e->left->kind == LITERAL) return true;
    return e->type != F64 && e->type != BOOL &&
           metal_expr(e->left) && metal_expr(e->right);
}

static void metal_grid(Parser *p, Stmt *entry) {
    Stmt *loop = entry->body, *store = simd_store(loop);
    Symbol *params = entry->symbol->params;
    for (Symbol *a = params; a; a = a->next_param) {
        if (a->domain || a->type == BOOL || a->type == F64 ||
            (!a->pointer && a->type != I32 && a->type != I64)) return;
    }
    for (Stmt *s = loop->body; s; s = s->next)
        if (!metal_expr(s->value) || s->symbol->type == F64 || s->symbol->type == BOOL) return;

    /* Expose the flattened ABI alongside the helper. Dimension names tie
     * views together without requiring a second parser in the MLX adapter. */
    emit(p, "// cf_grid %s %d\n", loop->high->token.text, store ? 32 : 1);
    int slot = 0;
    for (Symbol *a = params; a; a = a->next_param) {
        const char *type = ctype(p, a->type);
        const char *kind = !a->pointer ? "dim" : a->immutable ? "in" : "out";
        emit(p, "// cf_arg %s %s %s", kind, a->name.text,
             a->conversion ? (!strcmp(a->conversion->name.text, "__builtin_cfabric_fp16") ? "f16" : "bf16") :
             a->type == U16 ? "u16" : a->type == F32 ? "f32" : a->type == I32 ? "i32" : "i64");
        if (a->view)
            for (int i = 0; i < a->view->rank; i++)
                emit(p, " %s", a->view->hi[i]->symbol->name.text);
        emit(p, "\n");
        if (a->pointer) {
            const char *qual = a->immutable ? "device const" : "device";
            emit(p, "%s %s *v%d = (%s %s *)cf_args[%d];\n", qual, type, a->id, qual, type, slot++);
        } else emit(p, "%s v%d = (%s)cf_args[%d];\n", type, a->id, type, slot++);
        if (a->view) {
            emit(p, "long off%d = (long)cf_args[%d];\n", a->id, slot++);
            for (int i = 0; i < a->view->rank; i++)
                emit(p, "long stride%d_%d = (long)cf_args[%d];\n", a->id, i, slot++);
        }
    }
    int iv = loop->symbol->id;
    emit(p, "long ch_end = ");
    expr(p, loop->high);
    emit(p, ";\nlong ch_step = cf_grid_threads, v%d = (uint64_t)cf_tid;\n", iv);
    if (store) {
        emit(p, "long ch_lane = 0, ch_width = 1;\n"
                "if (cf_simd == 32 && ((cf_group | cf_grid_threads) & 31) == 0) {\n"
                "ch_width = 32; ch_lane = cf_tid & 31; ch_step >>= 5; v%d >>= 5;\n}\n", iv);
    }
    emit(p, "while (v%d < ch_end) {\n", iv);
    lower_statements(p, loop->body, store);
    emit(p, "if (ch_step >= ch_end - v%d) break;\nv%d += ch_step;\n}\n", iv, iv);
}
