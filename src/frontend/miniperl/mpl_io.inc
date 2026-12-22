/* POSIX streams. Each readline site reuses a getline buffer across loop
 * iterations. Its capacity is separate from the signed result (EOF = -1). */
static const CType mpl_file = {.base = TY_VOID, .ptr_depth = 1};
static const CType mpl_string = {.base = TY_I8, .ptr_depth = 1};

static void mpl_require_stdio(int line) {
    if ((g_cf.cli_flags & CLI_BARE_METAL) || cf_target_windows() ||
        g_cf.target_arch == ARCH_JVM || g_cf.target_arch == ARCH_WASM)
        mpl_die(line, "filehandles require a hosted POSIX target");
}

static uint16_t mpl_stream(MplLower *l, CfStr name, int line) {
    mpl_require_stdio(line);
    const char *symbol = MPL_IS(name, "STDIN") ? "stdin" :
                         MPL_IS(name, "STDOUT") ? "stdout" :
                         MPL_IS(name, "STDERR") ? "stderr" : NULL;
    if (!symbol) {
        MplVar *v = mpl_lookup(l, name);
        if (!v || !v->is_handle) mpl_die(line, "unknown filehandle '%.*s'", CF_STR_FMT(name));
        return mpl_read(v);
    }
    int id = mpl_extern(symbol, 0, false, mpl_file, NULL);
    g_cf.externs[id].is_var = true;
    uint16_t addr = mpl_node(OP_CORE_ADDR, FLAG_PURE, 1, WIRE_NONE, WIRE_NONE, WIRE_NONE, id);
    return mpl_node(OP_MEM_LD, FLAG_PURE, mpl_mem(), addr, WIRE_NONE, WIRE_NONE, 0);
}

static uint16_t mpl_readline(MplLower *l, MplExpr *e) {
    uint16_t stream = mpl_stream(l, e->text, e->line);
    MplBuffer *buf = mpl_alloc(sizeof(*buf));
    buf->next = g_unit.buffers;
    g_unit.buffers = buf;
    buf->off = mpl_global_alloc(CF_STR_LIT("__mpl_line"), cf_ptr_size());
    buf->cap = mpl_global_alloc(CF_STR_LIT("__mpl_cap"), cf_ptr_size());
    CType params[] = {{.base = TY_I8, .ptr_depth = 2},
                      {.base = cf_ptr_size() == 4 ? TY_U32 : TY_U64, .ptr_depth = 1}, mpl_file};
    int id = mpl_extern("getline", 3, false, (CType){.base = mpl_type()}, params);
    uint16_t args[] = {mpl_glob_addr(buf->off), mpl_glob_addr(buf->cap), stream};
    uint16_t len = mpl_call(l, OP_EXTERN_CALL, id, args, 3, 3);
    return mpl_node(OP_MUX_CMP_IMM, FLAG_PURE, CC_LT, mpl_const(0),
                    mpl_glob_load(buf->off), len, 0);
}

static void mpl_free_lines(MplLower *l) {
    if (!g_unit.buffers) return;
    int id = mpl_extern("free", 1, false, (CType){.base = TY_VOID}, &mpl_string);
    for (MplBuffer *b = g_unit.buffers; b; b = b->next) {
        mpl_call_ext1(l, id, mpl_glob_load(b->off));
        mpl_glob_store(b->off, mpl_const(0));
        mpl_glob_store(b->cap, mpl_const(0));
    }
}

static void mpl_fprint(MplLower *l, uint16_t stream, uint16_t value, bool string) {
    if (string) {
        CType params[] = {mpl_string, mpl_file};
        int id = mpl_extern("fputs", 2, false, (CType){.base = TY_I32}, params);
        mpl_call(l, OP_EXTERN_CALL, id, (uint16_t[]){value, stream}, 2, 2);
    } else {
        CType params[] = {mpl_file, mpl_string};
        int id = mpl_extern("fprintf", 2, true, (CType){.base = TY_I32}, params);
        uint16_t fmt = mpl_str_addr(cf_str_cstr(mpl_int_format()));
        mpl_call(l, OP_EXTERN_CALL, id, (uint16_t[]){stream, fmt, value}, 3, 2);
    }
}

static void mpl_die_message(MplLower *l, MplExpr *e, int line, const char *fallback) {
    uint16_t err = mpl_stream(l, CF_STR_LIT("STDERR"), line);
    uint16_t value = e ? mpl_lower_expr(l, e) : mpl_str_addr(cf_str_cstr(fallback));
    mpl_fprint(l, err, value, !e || mpl_expr_is_str(l, e));
    mpl_call_ext1(l, mpl_exit_id(), mpl_const(1));
}

static void mpl_file_stmt(MplLower *l, MplStmt *s) {
    mpl_require_stdio(s->line);
    bool opening = s->kind == MPL_S_OPEN;
    uint16_t result;
    if (opening) {
        const char *mode = MPL_IS(s->text, "<") ? "r" : MPL_IS(s->text, ">") ? "w" :
                           MPL_IS(s->text, ">>") ? "a" : NULL;
        if (!mode) mpl_die(s->line, "open expects '<', '>' or '>>'");
        if (!mpl_expr_is_str(l, s->e)) mpl_die(s->line, "open expects a string path");
        CType params[] = {mpl_string, mpl_string};
        int id = mpl_extern("fopen", 2, false, mpl_file, params);
        uint16_t args[] = {mpl_lower_expr(l, s->e), mpl_str_addr(cf_str_cstr(mode))};
        result = mpl_call(l, OP_EXTERN_CALL, id, args, 2, 2);
        MplVar *v = mpl_resolve(l, s->handle);
        v->is_handle = true;
        mpl_write(v, result);
    } else {
        uint16_t handle = mpl_stream(l, s->handle, s->line);
        int id = mpl_extern("fclose", 1, false, (CType){.base = TY_I32}, &mpl_file);
        result = mpl_call_ext1(l, id, handle);
    }
    uint32_t ok = cf_new_label(s->line);
    mpl_node(opening ? OP_BRNZ : OP_BRZ, 0, 0, result, WIRE_NONE, WIRE_NONE, ok);
    mpl_die_message(l, s->error, s->line, opening ? "open failed\n" : "close failed\n");
    mpl_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, ok);
}
