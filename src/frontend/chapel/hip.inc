/* A dense, unstrided matrix with no epilogue. Use the resolved operands,
 * not parameter names or declaration order. Leave other grids on the IR path. */
static void hip_matrix(Parser *p, Stmt *entry) {
    Stmt *rows = entry->body, *batch = rows->body;
    if (!grid_matrix(rows) || batch->body->kind != ASSIGN ||
        p->options->schedule == CH_SCHEDULE_THREAD) return;
    Stmt *out = batch->body;
    Expr *sum = out->value, *x = sum->left->left, *w = sum->left->right;
    if (x->kind != INDEX || out->symbol->view || out->symbol->domain) return;
    bool packed = w->kind == PACKED_LOAD;
    if (packed) {
        if (strcmp(w->token.text, "__builtin_cfabric_bf16")) return;
        w = w->left;
    }
    Symbol *args[] = {x->symbol, w->symbol, out->symbol, rows->high->symbol,
                      sum->right->symbol, batch->high->symbol};
    int slots[6] = {-1,-1,-1,-1,-1,-1}, slot = 0;
    for (Symbol *a = entry->symbol->params; a; a = a->next_param, slot++) {
        if (a->domain || a->view) return;
        for (int i = 0; i < 6; i++)
            if (args[i] == a) slots[i] = slot;
    }
    for (int i = 0; i < 6; i++) if (slots[i] < 0) return;

    if (g_cf.gpu_gfx1030) {
        if (!packed || slot != 6) return;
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
    /* Full logical waves only. A partial block uses independent scalar
     * threads throughout, so no shuffle can read an inactive lane. */
    emit(p, "int width = (blockDim.x & 31) ? 1 : 32;\n"
            "int lane = threadIdx.x & (width - 1);\n"
            "long long step = (long long)gridDim.x * blockDim.x / width;\n"
            "for (long long r = ((long long)cf_block * blockDim.x + threadIdx.x) / width; "
            "r < rows; r += step) {\n"
            "for (long long t = 0; t < batch; t += 4) {\n"
            "float acc[4] = {};\n"
            /* Expose independent load pairs to AMDGPU scheduling without
             * reassociating the lane sum. Clang emits a remainder loop. */
            "#pragma unroll 4\n"
            "for (long long k = lane; k < cols; k += width) {\n"
            "float weight = %s;\n"
            "#pragma unroll\nfor (int j = 0; j < 4; j++) if (t+j < batch)\n"
            "  acc[j] += weight * x[(t+j)*cols+k];\n}\n"
            "#pragma unroll\nfor (int j = 0; j < 4; j++) if (t+j < batch) {\n"
            "if (width == 32) {\n#pragma unroll\n"
            "for (int d = 16; d; d >>= 1) acc[j] += __shfl_down(acc[j], d, 32);\n}\n"
            "if (!lane) y[(t+j)*rows+r] = acc[j];\n}\n}\n}\n",
            packed ? "__uint_as_float((unsigned)w[r*cols+k] << 16)" : "w[r*cols+k]");
}
