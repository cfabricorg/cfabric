/* A dense, unstrided matrix with an optional pointwise epilogue. Use the resolved operands,
 * not parameter names or declaration order. Leave other grids on the IR path. */
static void hip_matrix(Parser *p, Stmt *entry) {
    Stmt *rows = entry->body, *batch = rows->body;
    MatrixPlan plan;
    if (!matrix_plan(rows, &plan)) return;
    Stmt *out = plan.store;
    Expr *x = plan.x, *w = plan.w;
    if (x->kind != INDEX || out->symbol->view || out->symbol->domain) return;
    bool packed = w->kind == PACKED_LOAD;
    bool half = packed && !strcmp(w->token.text, "__builtin_cfabric_fp16");
    Symbol *args[] = {plan.features, plan.weights, out->symbol, rows->high->symbol,
                      plan.cols, batch->high->symbol};
    int slots[6] = {-1,-1,-1,-1,-1,-1}, slot = 0;
    for (Symbol *a = entry->symbol->params; a; a = a->next_param, slot++) {
        if (a->domain || a->view) return;
        for (int i = 0; i < 6; i++)
            if (args[i] == a) slots[i] = slot;
    }
    for (int i = 0; i < 6; i++) if (slots[i] < 0) return;

    if (g_cf.gpu_gfx1030) {
        if (!packed || half || slot != 6 || plan.dot != out) return;
        for (int i = 0; i < 6; i++) if (slots[i] != i) return;
        /* The native backend consumes this resolved grid shape directly. */
        g_cf.gpu_bf16_batch = true;
        return;
    }

    emit(p, "const float *x = (const float *)args[%d];\n"
            "const %s *w = (const %s *)args[%d];\n"
            "float *y = (float *)args[%d];\n"
            "int rows = (int)args[%d], cols = (int)args[%d], batch = (int)args[%d];\n",
            slots[0], packed ? "unsigned short" : "float", packed ? "unsigned short" : "float",
            slots[1], slots[2], slots[3], slots[4], slots[5]);
    if (plan.dot != out) {
        /* Reuse the checked scalar expression, including Chapel's ordered
         * comparison for extrema and the original argument slot order. */
        emit(p, "auto ch_max%d = [](float a, float b) { return a > b ? a : b; };\n"
                "auto ch_min%d = [](float a, float b) { return a < b ? a : b; };\n", F32, F32);
        slot = 0;
        for (Symbol *a = entry->symbol->params; a; a = a->next_param, slot++) {
            const char *type = ctype(p, a->type), *ptr = a->pointer ? " *" : "";
            emit(p, "%s%s v%d = (%s%s)args[%d];\n", type, ptr, a->id, type, ptr, slot);
        }
    }
    unsigned tile = p->options->token_tile ? p->options->token_tile : 4;
    unsigned lanes = p->options->row_lanes ? p->options->row_lanes : 32;
    if (p->options->schedule == CH_SCHEDULE_THREAD) emit(p, "int width = 1;\n");
    else if (p->options->schedule == CH_SCHEDULE_AUTO)
        emit(p, "int width = (blockDim.x & 31) || cols <= 4 ? 1 : cols <= 8 ? 8 : cols <= 16 ? 16 : 32;\n");
    else emit(p, "int width = (blockDim.x & 31) ? 1 : %u;\n", lanes);
    emit(p, "int lane = threadIdx.x & (width - 1);\n"
            "long long step = (long long)gridDim.x * blockDim.x / width;\n"
            "for (long long r = ((long long)cf_block * blockDim.x + threadIdx.x) / width; "
            "r < rows; r += step) {\n"
            "for (long long t = 0; t < batch; t += %u) {\n"
            "float acc[%u] = {};\n"
            "#pragma unroll 4\n"
            "for (long long k = lane; k < cols; k += width) {\n"
            "float weight = %s;\n"
            "#pragma unroll\nfor (int j = 0; j < %u; j++) if (t+j < batch)\n"
            "  acc[j] += weight * x[(t+j)*cols+k];\n}\n"
            "#pragma unroll\nfor (int j = 0; j < %u; j++) if (t+j < batch) {\n",
            tile, tile, half ? "(float)__builtin_bit_cast(_Float16, w[r*cols+k])" :
            packed ? "__uint_as_float((unsigned)w[r*cols+k] << 16)" : "w[r*cols+k]", tile, tile);
    if (p->options->schedule != CH_SCHEDULE_THREAD) {
        for (unsigned n = p->options->schedule == CH_SCHEDULE_AUTO ? 8 : lanes; n <= 32; n *= 2) {
            emit(p, "if (width == %u) {\n#pragma unroll\n"
                    "for (int d = %u; d; d >>= 1) acc[j] += __shfl_down(acc[j], d, %u);\n}\n",
                    n, n/2, n);
            if (p->options->schedule != CH_SCHEDULE_AUTO) break;
        }
    }
    if (plan.dot == out) emit(p, "if (!lane) y[(t+j)*rows+r] = acc[j];\n");
    else {
        emit(p, "if (!lane) {\nlong long v%d = r, v%d = t+j;\nfloat v%d = acc[j];\n",
             rows->symbol->id, batch->symbol->id, plan.dot->symbol->id);
        lower_statements(p, plan.dot->next, NULL);
        emit(p, "}\n");
    }
    emit(p, "}\n}\n}\n");
}
