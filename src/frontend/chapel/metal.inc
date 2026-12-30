/* Keep the forall and reductions structured so Metal sees converged SIMD
 * operations, ordinary pointer accesses and a loop it can unroll. Leave
 * binary64 and other unsupported expressions on the netlist path. */
static bool metal_expr(Expr *e) {
    if (!e) return true;
    if (e->kind == CAST && e->type == F32 && e->left->kind == LITERAL) return true;
    return e->type != F64 && e->type != BOOL && e->type != STRING &&
           metal_expr(e->left) && metal_expr(e->right);
}

/* Aligned tiles can split two words into four BF16 weights. Restore
 * column order before sharing the vector across the active inputs. */
static void metal_tile_weight(Parser *p, Expr *weight, const char *vector) {
    if (weight->kind == PACKED_LOAD && !strcmp(weight->token.text, "__builtin_cfabric_bf16")) {
        emit(p, "uint2 ch_bits = as_type<uint2>(%s);\n"
                "float4 w = as_type<float4>(uint4(ch_bits << 16, ch_bits & 0xffff0000u)).xzyw;\n", vector);
    } else {
        emit(p, "float4 w = ");
        metal_vector_load(p, weight, vector);
        emit(p, ";\n");
    }
}

/* Override only the row count. The inner load width and token block
 * remain four. Launchers overriding the count must size the grid too. */
static void metal_row_count(Parser *p) {
    emit(p, "#ifdef CFABRIC_ROW_TILE\n"
            "#if CFABRIC_ROW_TILE != 2 && CFABRIC_ROW_TILE != 4 && CFABRIC_ROW_TILE != 8 && CFABRIC_ROW_TILE != 16\n"
            "#error invalid CFABRIC_ROW_TILE\n#endif\n"
            "constexpr int ch_tile = CFABRIC_ROW_TILE;\n#else\n"
            "constexpr int ch_tile = 4;\n#endif\n");
}

/* Reuse each input vector across adjacent rows. Preserve the
 * per-row SIMD reduction order and the original scalar epilogue. */
static void metal_row_tile(Parser *p, Stmt *loop, Stmt *store) {
    Stmt *base = loop->body, *dot = base->next;
    if (base->kind != DECL || !base->symbol->immutable || !base->value || !dot ||
        (dot != store && (dot->next != store || dot->kind != DECL || !dot->symbol->immutable)) ||
        !dot->value || dot->value->kind != REDUCE ||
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
    metal_row_count(p);
    emit(p, "if (ch_width == 32 && ch_end > 0 && (ch_end & (ch_tile-1)) == 0 && "
            "v%d > 0 && (v%d & 3) == 0 && "
            "(uint64_t(v%d) & %d) == 0 && (uint64_t(v%d) & %d) == 0) {\n",
            cols->id, cols->id, x->symbol->id, x->type == U16 ? 7 : 15,
            w->symbol->id, w->type == U16 ? 7 : 15);
    emit(p, "uint ch_cols = uint(v%d) / 4;\n", cols->id);
    emit(p, "for (long tile = v%d; tile < ch_end / ch_tile; tile += ch_step) {\n", row);
    emit(p, "v%d = tile * ch_tile;\nlong v%d = v%d * v%d;\n", row, base->symbol->id, row, cols->id);
    metal_vectors(p, sum, true);
    emit(p, "float ch_acc[ch_tile] = {0};\n"
            "for (uint k = uint(ch_lane); k < ch_cols; k += 32) {\n"
            "float4 ch_input = ");
    metal_vector_load(p, sum->left->left, "ch_x[k]");
    emit(p, ";\n#pragma unroll\nfor (uint r = 0; r < ch_tile; r++) {\n"
            "ulong j = k + ulong(r) * ch_cols;\n");
    metal_tile_weight(p, sum->left->right, "ch_w[j]");
    emit(p, "ch_acc[r] += dot(ch_input, w);\n}\n}\n");
    emit(p, "#pragma unroll\nfor (uint r = 0; r < ch_tile; r++) {\n"
            "v%d = tile * ch_tile + r;\nfloat ch_sum = simd_sum(ch_acc[r]);\n", row);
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

static const char *metal_matrix_type(Expr *operand) {
    if (operand->kind != PACKED_LOAD) return "float";
    return !strcmp(operand->token.text, "__builtin_cfabric_fp16") ? "half" : "bfloat";
}

/* Emit named fragments so the Metal compiler sees a fixed register block.
 * Each extra fragment along one axis reuses the other operand. */
static void metal_mma_block(Parser *p, Stmt *rows, Stmt *store, int height, int width) {
    Expr *mul = store->value->left;
    emit(p, "long ch_tiles = ch_end / %d;\n"
            "for (long tile = v%d; tile < ch_tiles * (v%d / %d); tile += ch_step) {\n"
            "long t = (tile / ch_tiles) * %d, r = (tile %% ch_tiles) * %d;\n",
            8*width, rows->symbol->id, rows->body->high->symbol->id, 8*height, 8*height, 8*width);
    for (int i = 0; i < height; i++)
        for (int j = 0; j < width; j++)
            emit(p, "simdgroup_float8x8 c%d%d = make_filled_simdgroup_matrix<float, 8, 8>(0.f);\n", i, j);
    emit(p, "for (long k = 0; k < ch_cols; k += 8) {\n");
    for (int i = 0; i < height; i++)
        emit(p, "simdgroup_%s8x8 a%d;\n"
                "simdgroup_load(a%d, ch_x + (t + %d) * ch_cols + k, ch_cols);\n",
                metal_matrix_type(mul->left), i, i, 8*i);
    for (int j = 0; j < width; j++)
        emit(p, "simdgroup_%s8x8 b%d;\n"
                "simdgroup_load(b%d, ch_w + (r + %d) * ch_cols + k, ch_cols, ulong2(0), true);\n",
                metal_matrix_type(mul->right), j, j, 8*j);
    for (int i = 0; i < height; i++)
        for (int j = 0; j < width; j++)
            emit(p, "simdgroup_multiply_accumulate(c%d%d, a%d, b%d, c%d%d);\n", i, j, i, j, i, j);
    emit(p, "}\ndevice float *out = v%d + t * ch_end + r;\n", store->symbol->id);
    for (int i = 0; i < height; i++)
        for (int j = 0; j < width; j++)
            emit(p, "simdgroup_store(c%d%d, out + %d * ch_end + %d, ch_end);\n", i, j, 8*i, 8*j);
    emit(p, "}\n");
}

/* Each SIMD group computes a block of 8x8 output fragments.
 * Keep the original argument slots and grid stride, even for wrappers
 * that launch fewer groups than there are output tiles. The host opts
 * in after checking device support and accepting a different sum tree. */
static void metal_matrix_mma(Parser *p, Stmt *rows, Stmt *store, Symbol *xs, Symbol *ws) {
    Expr *sum = store->value;
    const char *xt = metal_matrix_type(sum->left->left);
    const char *wt = metal_matrix_type(sum->left->right);
    int version = !strcmp(xt, "bfloat") || !strcmp(wt, "bfloat") ? 310 : 230;
    int batch = rows->body->high->symbol->id, cols = sum->right->symbol->id;
    emit(p, "long ch_start = 0;\n// cf_simdgroup_matrix 8 8 8\n"
            "#if defined(CFABRIC_SIMDGROUP_MATRIX) && __METAL_VERSION__ >= %d\n"
            "if (ch_width == 32 && ch_end > 0 && (ch_end & 7) == 0 && "
            "v%d >= 8 && v%d > 0 && (v%d & 7) == 0 && "
            "((uint64_t(v%d) | uint64_t(v%d) | uint64_t(v%d)) & 15) == 0) {\n",
            version, batch, cols, cols, xs->id, ws->id, store->symbol->id);
    emit(p, "long ch_cols = v%d;\n"
            "device const %s *ch_x = (device const %s *)v%d;\n"
            "device const %s *ch_w = (device const %s *)v%d;\n",
            cols, xt, xt, xs->id, wt, wt, ws->id);
    /* Prefer the 16x16 fragment block only when it already fills the GPU;
     * narrower shapes use 8x16 or 8x8 tiles so more SIMD groups are active.
     * The launchers mirror this choice when sizing the grid. */
    emit(p, "if ((ch_end & 15) == 0 && (v%d & 15) == 0 && "
            "(ch_end >> 4) * (v%d >> 4) >= 64) {\n", batch, batch);
    metal_mma_block(p, rows, store, 2, 2);
    emit(p, "} else if ((ch_end & 15) == 0 && (v%d & 15) == 0 && "
            "(ch_end >> 4) * (v%d >> 3) >= 64) {\n", batch, batch);
    metal_mma_block(p, rows, store, 1, 2);
    emit(p, "} else {\n");
    metal_mma_block(p, rows, store, 1, 1);
    emit(p, "}\nch_start = (v%d / 8) * 8;\n}\n#endif\n", batch);
}

/* Keep each inner loop statically bounded, including for a short batch.
 * Each input vector feeds a row tile and each weight feeds width inputs. */
static void metal_matrix_tile(Parser *p, Stmt *rows, const MatrixPlan *plan) {
    Stmt *dot = plan->dot, *store = plan->store;
    Expr *x = plan->x, *w = plan->w;
    Symbol *xs = plan->features, *ws = plan->weights;
    Symbol *cols = plan->cols, *batch = plan->batch->high->symbol;
    emit(p, "// cf_matrix %s %s %s %s\n// cf_row_tile 4 %s\n",
         xs->name.text, ws->name.text, batch->name.text, cols->name.text, cols->name.text);
    /* Matrix fragment stores bypass the scalar expression. Use the
     * vector grid whenever an epilogue needs the reduced value. */
    if (dot == store) metal_matrix_mma(p, rows, store, xs, ws);
    else emit(p, "long ch_start = 0;\n");
    metal_row_count(p);
    emit(p, "if (ch_width == 32 && ch_end > 0 && (ch_end & (ch_tile-1)) == 0 && "
            "v%d > 0 && (v%d & 3) == 0 && "
            "(uint64_t(v%d) & %d) == 0 && (uint64_t(v%d) & %d) == 0) {\n",
            cols->id, cols->id, xs->id, xs->type == U16 ? 7 : 15,
            ws->id, ws->type == U16 ? 7 : 15);
    int iv = rows->symbol->id;
    /* Preserve arbitrary grid strides for native callers. A full grid can
     * schedule all token blocks independently, even for narrow projections. */
    emit(p, "long ch_rows = ch_end / ch_tile;\n"
            "long ch_first = v%d, ch_stride = 4;\n"
            "if (ch_step > ch_rows && ch_step %% ch_rows == 0) {\n"
            "uint ch_blocks = uint(ch_step) / uint(ch_rows);\n"
            /* Four neighboring SIMD groups cover four weight tiles.
             * Run all input blocks on these rows before moving to the
             * next strip. Only permute complete strips. Grid IDs fit in
             * uint, while input and output offsets stay 64-bit. */
            "if ((ch_rows & 3) == 0) {\n"
            "uint ch_strip = uint(ch_first) / 4;\n"
            "ch_start += (ch_strip %% ch_blocks) * 4;\n"
            "ch_first = (ch_strip / ch_blocks) * 4 + (uint(ch_first) %% 4);\n"
            "} else {\n"
            "ch_start += (ch_first / ch_rows) * 4;\n"
            "ch_first %%= ch_rows;\n"
            "}\n"
            "ch_stride = ch_blocks * 4;\n"
            "}\n"
            "for (long ch_t = ch_start; ch_t < v%d; ch_t += ch_stride) {\n"
            "long ch_live = min(4L, long(v%d) - ch_t);\n", iv, batch->id, batch->id);
    for (int width = 1; width <= 4; width++) {
        emit(p, "if (ch_live == %d) {\n"
                "uint ch_cols = uint(v%d) / 4;\n"
                "for (long tile = ch_first; tile < ch_rows; tile += ch_step) {\n"
                "long base = tile * ch_tile;\n"
                "device const auto *ch_x = (device const %s *)v%d + ch_t * ch_cols;\n"
                "device const auto *ch_w = (device const %s *)v%d + base * ch_cols;\n"
                "float ch_acc[ch_tile][%d] = {{0}};\n"
                "for (uint k = uint(ch_lane); k < ch_cols; k += 32) {\n"
                "float4 x[%d];\n#pragma unroll\nfor (uint t = 0; t < %d; t++) x[t] = ",
                width, cols->id, xs->type == U16 ? "ushort4" : "float4", xs->id,
                ws->type == U16 ? "ushort4" : "float4", ws->id, width, width, width);
        metal_vector_load(p, x, "ch_x[t * ch_cols + k]");
        emit(p, ";\n#pragma unroll\nfor (uint r = 0; r < ch_tile; r++) {\n");
        metal_tile_weight(p, w, "ch_w[ulong(r) * ch_cols + k]");
        emit(p, "#pragma unroll\nfor (uint t = 0; t < %d; t++) ch_acc[r][t] += dot(x[t], w);\n"
                "}\n}\n#pragma unroll\nfor (uint t = 0; t < %d; t++) {\n"
                "#pragma unroll\nfor (uint r = 0; r < ch_tile; r++) {\n"
                "float value = simd_sum(ch_acc[r][t]);\n", width, width);
        if (dot == store) {
            emit(p, "if (!ch_lane) v%d[(ch_t + t) * ch_end + base + r] = value;\n",
                 store->symbol->id);
        } else {
            emit(p, "if (!ch_lane) {\nlong v%d = base + r, v%d = ch_t + t;\n"
                    "float v%d = value;\n", iv, rows->body->symbol->id, dot->symbol->id);
            lower_statements(p, dot->next, NULL);
            emit(p, "}\n");
        }
        emit(p, "}\n}\n}\n}\n");
    }
    emit(p, "}\nreturn;\n}\n");
}

static void metal_grid(Parser *p, Stmt *entry) {
    Stmt *loop = entry->body, *store = simd_store(loop);
    MatrixPlan plan;
    bool matrix = matrix_plan(loop, &plan);
    if (matrix) store = plan.store;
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
    /* A fused Metal kernel can run a rank-one helper over lane-local
     * arrays. Keep the standalone kernel and matrix ABI device-backed. */
    emit(p, "#if defined(CFABRIC_MLX) && defined(CFABRIC_MLX_THREAD_ARGS)\n");
    if (matrix) emit(p, "#error thread arguments require a rank-one grid\n");
    else emit(p, "#define CF_CH_THREAD_ARGS 1\n");
    emit(p, "#endif\n");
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
            const char *local = a->immutable ? "thread const" : "thread";
            if (!matrix) emit(p, "#ifdef CF_CH_THREAD_ARGS\n%s %s *v%d = (%s %s *)cf_args[%d];\n#else\n",
                 local, type, a->id, local, type, slot);
            const char *qual = a->immutable ? "device const" : "device";
            emit(p, "%s %s *v%d = (%s %s *)cf_args[%d];\n", qual, type, a->id, qual, type, slot++);
            if (!matrix) emit(p, "#endif\n");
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
    if (matrix) metal_matrix_tile(p, loop, &plan);
    else if (store) metal_row_tile(p, loop, store);
    emit(p, "while (v%d < ch_end) {\n", iv);
    if (matrix) {
        Stmt *batch = loop->body;
        int t = batch->symbol->id;
        emit(p, "for (long v%d = 0; v%d < v%d; ++v%d) {\n", t, t, batch->high->symbol->id, t);
        lower_statements(p, batch->body, store);
        emit(p, "}\n");
    } else lower_statements(p, loop->body, store);
    emit(p, "if (ch_step >= ch_end - v%d) break;\nv%d += ch_step;\n}\n#undef CF_CH_THREAD_ARGS\n", iv, iv);
}
