/* Keep the forall and reductions structured so Metal sees converged SIMD
 * operations, ordinary pointer accesses and a loop it can unroll. Leave
 * binary64 and other unsupported expressions on the netlist path. */
static bool metal_expr(Expr *e) {
    if (!e) return true;
    if (e->kind == CAST && e->type == F32 && e->left->kind == LITERAL) return true;
    return e->type != F64 && e->type != BOOL &&
           metal_expr(e->left) && metal_expr(e->right);
}

/* Reuse each input vector across four adjacent rows. Preserve the
 * per-row SIMD reduction order and the original scalar epilogue. */
static void metal_row_tile(Parser *p, Stmt *loop, Stmt *store) {
    Stmt *base = loop->body, *dot = base->next;
    if (!dot || (dot != store && dot->next != store) || dot->value->kind != REDUCE ||
        !metal_dot_shape(dot->value) || dot->value->right->kind != VARIABLE) return;
    Expr *sum = dot->value, *mul = base->value, *w = sum->left->right;
    if (w->kind == PACKED_LOAD) w = w->left;
    Symbol *cols = sum->right->symbol;
    if (mul->kind != BINARY || strcmp(mul->token.text, "*") ||
        mul->left->kind != VARIABLE || mul->left->symbol != loop->symbol ||
        mul->right->kind != VARIABLE || mul->right->symbol != cols ||
        w->left->left->symbol != base->symbol ||
        (dot != store && (store->value->kind == REDUCE || uses_symbol(store->value, base->symbol))))
        return;

    emit(p, "// cf_row_tile 4 %s\n", cols->name.text);
    /* A four-element row stride preserves vector alignment. A sliced
     * buffer may be unaligned: leave it on the packed grid loop. */
    Expr *x = sum->left->left;
    if (x->kind == PACKED_LOAD) x = x->left;
    int row = loop->symbol->id;
    emit(p, "if (ch_width == 32 && ch_end > 0 && (ch_end & 3) == 0 && "
            "v%d > 0 && (v%d & 3) == 0 && "
            "(uint64_t(v%d) & %d) == 0 && (uint64_t(v%d) & %d) == 0) {\n",
            cols->id, cols->id, x->symbol->id, x->type == U16 ? 7 : 15,
            w->symbol->id, w->type == U16 ? 7 : 15);
    emit(p, "uint ch_cols = uint(v%d) / 4;\n", cols->id);
    emit(p, "for (long tile = v%d; tile < ch_end / 4; tile += ch_step) {\n", row);
    emit(p, "v%d = tile * 4;\nlong v%d = v%d * v%d;\n", row, base->symbol->id, row, cols->id);
    metal_vectors(p, sum, true);
    emit(p, "float ch_acc[4] = {0};\n"
            "for (uint k = uint(ch_lane); k < ch_cols; k += 32) {\n"
            "float4 ch_input = ");
    metal_vector_load(p, sum->left->left, "ch_x[k]");
    emit(p, ";\n#pragma unroll\nfor (uint r = 0; r < 4; r++) {\n"
            "uint j = k + r * ch_cols;\n"
            "ch_acc[r] += dot(ch_input, ");
    metal_vector_load(p, sum->left->right, "ch_w[j]");
    emit(p, ");\n}\n}\n");
    emit(p, "#pragma unroll\nfor (uint r = 0; r < 4; r++) {\n"
            "v%d = tile * 4 + r;\nfloat ch_sum = simd_sum(ch_acc[r]);\n", row);
    if (dot == store) {
        emit(p, "if (ch_lane == 0) ");
        expr(p, store->target);
        emit(p, " = ch_sum;\n");
    } else {
        emit(p, "float v%d = ch_sum;\n", dot->symbol->id);
        lower_statements(p, store, store);
    }
    emit(p, "}\n}\nreturn;\n}\n");
}

/* Keep each inner loop statically bounded, including for a short batch.
 * Each input vector feeds four rows and each weight feeds width inputs. */
static void metal_matrix_tile(Parser *p, Stmt *rows, Stmt *store) {
    Expr *sum = store->value, *x = sum->left->left, *w = sum->left->right;
    Symbol *xs = (x->kind == PACKED_LOAD ? x->left : x)->symbol;
    Symbol *ws = (w->kind == PACKED_LOAD ? w->left : w)->symbol;
    Symbol *cols = sum->right->symbol, *batch = rows->body->high->symbol;
    emit(p, "// cf_matrix %s %s %s %s\n// cf_row_tile 4 %s\n",
         xs->name.text, ws->name.text, batch->name.text, cols->name.text, cols->name.text);
    emit(p, "if (ch_width == 32 && ch_end > 0 && (ch_end & 3) == 0 && "
            "v%d > 0 && (v%d & 3) == 0 && "
            "(uint64_t(v%d) & %d) == 0 && (uint64_t(v%d) & %d) == 0) {\n",
            cols->id, cols->id, xs->id, xs->type == U16 ? 7 : 15,
            ws->id, ws->type == U16 ? 7 : 15);
    int iv = rows->symbol->id;
    for (int width = 1; width <= 4; width++) {
        emit(p, "if (v%d == %d) {\n"
                "uint ch_cols = uint(v%d) / 4;\n"
                "for (long tile = v%d; tile < ch_end / 4; tile += ch_step) {\n"
                "long base = tile * 4;\n"
                "device const auto *ch_x = (device const %s *)v%d;\n"
                "device const auto *ch_w = (device const %s *)v%d + base * ch_cols;\n"
                "float ch_acc[4][%d] = {{0}};\n"
                "for (uint k = uint(ch_lane); k < ch_cols; k += 32) {\n"
                "float4 x[%d];\n#pragma unroll\nfor (uint t = 0; t < %d; t++) x[t] = ",
                batch->id, width, cols->id, iv, xs->type == U16 ? "ushort4" : "float4", xs->id,
                ws->type == U16 ? "ushort4" : "float4", ws->id, width, width, width);
        metal_vector_load(p, x, "ch_x[t * ch_cols + k]");
        emit(p, ";\n#pragma unroll\nfor (uint r = 0; r < 4; r++) {\nfloat4 w = ");
        metal_vector_load(p, w, "ch_w[r * ch_cols + k]");
        emit(p, ";\n#pragma unroll\nfor (uint t = 0; t < %d; t++) ch_acc[r][t] += dot(x[t], w);\n"
                "}\n}\n#pragma unroll\nfor (uint t = 0; t < %d; t++) {\n"
                "#pragma unroll\nfor (uint r = 0; r < 4; r++) {\n"
                "float value = simd_sum(ch_acc[r][t]);\n"
                "if (!ch_lane) v%d[t * ch_end + base + r] = value;\n"
                "}\n}\n}\nreturn;\n}\n", width, width, store->symbol->id);
    }
    emit(p, "}\n");
}

static void metal_grid(Parser *p, Stmt *entry) {
    Stmt *loop = entry->body, *store = simd_store(loop);
    bool matrix = grid_matrix(loop);
    if (matrix) store = loop->body->body;
    Symbol *params = entry->symbol->params;
    for (Symbol *a = params; a; a = a->next_param) {
        if (a->domain || a->type == BOOL || a->type == F64 ||
            (!a->pointer && a->type != I32 && a->type != I64)) return;
    }
    for (Stmt *s = loop->body; s; s = s->next)
        if (!metal_expr(s->value) || s->symbol->type == F64 || s->symbol->type == BOOL) return;

    /* Expose the flattened ABI alongside the helper. Dimension names tie
     * views together without requiring a second parser in the MLX adapter. */
    /* A rank-one-only host must reject a matrix grid before allocation. */
    emit(p, "// cf_grid %s %d%s\n", loop->high->token.text, store ? 32 : 1, matrix ? " matrix" : "");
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
    if (matrix) metal_matrix_tile(p, loop, store);
    else if (store) metal_row_tile(p, loop, store);
    emit(p, "while (v%d < ch_end) {\n", iv);
    if (matrix) {
        Stmt *batch = loop->body;
        int t = batch->symbol->id;
        emit(p, "for (long v%d = 0; v%d < v%d; ++v%d) {\n", t, t, batch->high->symbol->id, t);
        lower_statements(p, store, store);
        emit(p, "}\n");
    } else lower_statements(p, loop->body, store);
    emit(p, "if (ch_step >= ch_end - v%d) break;\nv%d += ch_step;\n}\n", iv, iv);
}
