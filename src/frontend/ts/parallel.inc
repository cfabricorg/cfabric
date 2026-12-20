/* Automatic multi-threaded parallelization (--parallel) for pure numeric
 * TypeScript loops and binary self-recursion.
 *
 * TS heap pools and refcounts are single-threaded, so only provably pure,
 * call-free, allocation-free numeric regions (or pure numeric self-recursion)
 * are outlined into `__cf_par_N(int64_t chunk, int64_t nchunks, void *ctx)`
 * cores and dispatched via `cf_run_parallel()`. The IR pass
 * `cf_opt_validate_parallel()` independently verifies every `__cf_par_*` core. */

#define TS_PAR_MAX_TASKS  32
#define TS_PAR_MAX_CAPS   16
#define TS_PAR_CHUNKS     32
#define TS_PAR_BIN_DEPTH  6
#define TS_PAR_BIN_TASKS  (1 << TS_PAR_BIN_DEPTH) /* 64 */

typedef enum {
    TS_PAR_NONE = 0,
    TS_PAR_LOOP,
    TS_PAR_SERIAL_BINREC,
    TS_PAR_BINREC,
} TsParKind;

typedef struct {
    CfStr    name;
    uint8_t  type;      /* TY_F64, TS_TYPE_INT, TY_BOOL */
    uint8_t  read_only;
    uint32_t ctx_off;
} TsParCap;

typedef struct {
    TsParKind kind;
    uint32_t  core_id;
    uint32_t  file;
    /* Loop fields */
    TsLexer   body;
    CfStr     iv_name;
    uint8_t   iv_type;
    uint32_t  iv_init_off;
    bool      bound_is_const;
    double    bound_const;
    int       bound_cap;    /* index in caps[], or -1 if const */
    bool      has_red;
    CfStr     red_name;
    uint32_t  partials_off;
    uint32_t  ncaps;
    TsParCap  caps[TS_PAR_MAX_CAPS];
    /* Binary self-recursion fields */
    uint32_t  serial_core_id;
    uint8_t   cmp_cc;       /* CC_LT or CC_LE */
    double    base_k;
    bool      base_is_param;
    double    base_const;
    double    step_a;
    double    step_b;
} TsParTask;

static TsParTask ts_par_tasks[TS_PAR_MAX_TASKS];
static uint32_t  ts_par_task_count;
static uint32_t  ts_par_core_seq;
static bool      ts_in_par_core;

static void ts_reset_parallel(void) {
    ts_par_task_count = 0;
    ts_par_core_seq = 0;
    ts_in_par_core = false;
}

static TsParTask *ts_find_par_task(uint32_t core_id) {
    for (uint32_t i = 0; i < ts_par_task_count; i++) {
        if (ts_par_tasks[i].core_id == core_id) return &ts_par_tasks[i];
    }
    return NULL;
}

static inline CType ts_ctype(uint8_t base) {
    return (CType){.base = base};
}

static inline CType ts_void_ptr_type(void) {
    return (CType){.base = TY_VOID, .ptr_depth = 1};
}

static int ts_par_extern_id(int line) {
    CType params[4] = {
        ts_ctype(TY_I64),
        ts_ctype(TY_I32),
        ts_void_ptr_type(),
        ts_ctype(TY_I64),
    };
    return register_extern(CF_STR_LIT("cf_run_parallel"), ts_ctype(TY_VOID), params, 4, line);
}

static void ts_emit_run_parallel(TsParser *p, uint32_t par_core_id, int nchunks,
                                 uint16_t ctxp, uint16_t trips_w, int line) {
    uint16_t fn_ptr = emit(p, OP_CORE_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, (int32_t)par_core_id);
    uint16_t nch_w  = constant(p, FLAG_NONNEG, nchunks);
    uint16_t argw[4] = { fn_ptr, nch_w, ctxp, trips_w };
    int32_t  sz[4]   = { 8, 4, 8, 8 };
    for (uint8_t i = 0; i < 4; i++) {
        uint16_t an = emit(p, OP_ARG, 0, i, argw[i], WIRE_NONE, sz[i]);
        g_cf.nodes[an].next = UINT16_MAX;
    }
    int eid = ts_par_extern_id(line);
    emit(p, OP_EXTERN_CALL, 0, 4, WIRE_NONE, WIRE_NONE, eid);
    p->core->has_calls = true;
}

static uint32_t ts_alloc_par_core(TsParser *p, int line) {
    if (g_cf.core_count >= MAX_CORES) ts_die(line, "too many parallel cores");
    uint32_t cid = g_cf.core_count++;
    IPCore *core = &g_cf.cores[cid];
    cf_reset_core(core);
    snprintf(core->name, sizeof(core->name), "__cf_par_%u", ts_par_core_seq++);
    cf_core_origin(core, files[p->file].path, line, core->name);
    core->is_static = true;
    core->no_fp_contract = true;
    core->ret_type = ts_ctype(TY_I64);
    core->num_params = 3;
    core->param_offset = cf_reserve_param_types(3);
    g_cf.param_types[core->param_offset + 0] = ts_ctype(TY_I64);
    g_cf.param_types[core->param_offset + 1] = ts_ctype(TY_I64);
    g_cf.param_types[core->param_offset + 2] = ts_void_ptr_type();
    functions[cid] = (TsFunction){.file = p->file, .name = cf_str_cstr(core->name)};
    return cid;
}

static void ts_par_ctx_store(TsParser *p, uint16_t ctxp, uint32_t off, uint8_t type, uint16_t wire) {
    uint8_t fl = (type == TY_F64) ? FLAG_FLOAT : 0;
    uint8_t mk = (type == TY_F64) ? MEM_F64 : MEM_I64;
    uint16_t st = emit(p, OP_MEM_ST, fl, mk, ctxp, WIRE_NONE, (int32_t)off);
    g_cf.nodes[st].in2 = wire;
}

static uint16_t ts_par_ctx_load(TsParser *p, uint16_t ctxp, uint32_t off, uint8_t type) {
    uint8_t fl = (type == TY_F64) ? (FLAG_FLOAT | FLAG_PURE) : FLAG_PURE;
    uint8_t mk = (type == TY_F64) ? MEM_F64 : MEM_I64;
    return emit(p, OP_MEM_LD, fl, mk, ctxp, WIRE_NONE, (int32_t)off);
}

static bool ts_tok_is_pluseq(TsToken tok) {
    return tok.kind == TS_COMPOUND && cf_str_eq(tok.text, CF_STR_LIT("+="));
}

/* ============================================================================
 * Target 1: Parallel pure numeric `for` reduction loops
 * ============================================================================ */
static bool try_emit_ts_parallel_loop(TsParser *p, unsigned first) {
    if (g_cf.par_threads <= 1 || g_cf.par_unroll || ts_in_par_core) return false;
    if (p->has_closures || p->in_closure || p->async_body) return false;
    if (p->version_depth > 0) return false;
    if (ts_par_task_count >= TS_PAR_MAX_TASKS) return false;
    if (p->local_count != first + 1) return false;

    const TsLocal *iv_loc = &p->locals[first];
    if ((iv_loc->type != TY_F64 && iv_loc->type != TS_TYPE_INT) || iv_loc->cell) return false;

    /* Parse header without mutating p->lex: <iv> < <bound>; (<iv>++ | ++<iv> | <iv> += 1)) { */
    TsLexer scan = p->lex;
    if (scan.token.kind != TS_NAME || !cf_str_eq(scan.token.text, iv_loc->name)) return false;
    advance(&scan);
    if (scan.token.kind != '<') return false;
    advance(&scan);

    bool bound_is_const = false;
    double bound_const = 0.0;
    int bound_local = -1;
    if (scan.token.kind == TS_NUM) {
        char buf[64];
        if (scan.token.text.len >= sizeof(buf)) return false;
        memcpy(buf, scan.token.text.ptr, scan.token.text.len);
        buf[scan.token.text.len] = '\0';
        bound_const = strtod(buf, NULL);
        if (bound_const <= 0.0) return false;
        bound_is_const = true;
        advance(&scan);
    } else if (scan.token.kind == TS_NAME) {
        TsLocal *bl = find_local(p, scan.token.text);
        if (!bl) return false;
        bound_local = (int)(bl - p->locals);
        if (bound_local < 0 || (unsigned)bound_local >= first) return false;
        if ((bl->type != TY_F64 && bl->type != TS_TYPE_INT) || bl->cell) return false;
        advance(&scan);
    } else {
        return false;
    }
    if (scan.token.kind != ';') return false;
    advance(&scan);

    /* Step: iv++ | ++iv | iv += 1 */
    if (scan.token.kind == TS_NAME && cf_str_eq(scan.token.text, iv_loc->name)) {
        advance(&scan);
        if (scan.token.kind == TS_INC) {
            advance(&scan);
        } else if (ts_tok_is_pluseq(scan.token)) {
            advance(&scan);
            if (scan.token.kind != TS_NUM || !cf_str_eq(scan.token.text, CF_STR_LIT("1")))
                return false;
            advance(&scan);
        } else {
            return false;
        }
    } else if (scan.token.kind == TS_INC) {
        advance(&scan);
        if (scan.token.kind != TS_NAME || !cf_str_eq(scan.token.text, iv_loc->name)) return false;
        advance(&scan);
    } else {
        return false;
    }
    if (scan.token.kind != ')') return false;
    advance(&scan);
    if (scan.token.kind != '{') return false;

    TsLexer body_start = scan;

    /* Scan body tokens: require pure scalar numeric work, inner loop (so work
     * per outer iteration is non-trivial), at most one += TY_F64 reduction,
     * and zero calls / property accesses / subscripts / strings / globals. */
    uint8_t cap_used[MAX_LOCALS];
    uint8_t cap_red[MAX_LOCALS];
    memset(cap_used, 0, sizeof(cap_used));
    memset(cap_red, 0, sizeof(cap_red));
    CfStr inner_decls[32];
    unsigned inner_decl_cnt = 0;

    bool has_inner_loop = false;
    int brace_depth = 0;
    int prev_kind = 0;
    TsLexer end_lex = scan;
    for (;;) {
        TsToken tok = scan.token;
        if (tok.kind == 0) return false;
        if (tok.kind == '{') {
            brace_depth++;
            prev_kind = tok.kind;
            advance(&scan);
            continue;
        }
        if (tok.kind == '}') {
            brace_depth--;
            prev_kind = tok.kind;
            advance(&scan);
            if (brace_depth == 0) {
                end_lex = scan;
                break;
            }
            continue;
        }
        if (tok.kind == TS_FOR || tok.kind == TS_WHILE || tok.kind == TS_DO)
            has_inner_loop = true;

        /* Reject any control flow escaping the outer loop or managed/impure constructs. */
        if (tok.kind == TS_RETURN || tok.kind == TS_THROW || tok.kind == TS_TRY ||
            tok.kind == TS_CATCH || tok.kind == TS_FINALLY || tok.kind == TS_AWAIT ||
            tok.kind == TS_YIELD || tok.kind == TS_NEW || tok.kind == TS_DELETE ||
            tok.kind == TS_FUNCTION || tok.kind == TS_ARROW || tok.kind == TS_CLASS ||
            tok.kind == TS_STRING || tok.kind == TS_TEMPLATE_HEAD ||
            tok.kind == TS_TEMPLATE_MIDDLE || tok.kind == TS_TEMPLATE_END ||
            tok.kind == TS_BIGINT || tok.kind == '.' || tok.kind == '[' || tok.kind == ']' ||
            tok.kind == TS_THIS || tok.kind == TS_SUPER)
            return false;
        if ((tok.kind == TS_BREAK || tok.kind == TS_CONTINUE) && brace_depth <= 1)
            return false;

        if (tok.kind == TS_NAME) {
            TsLexer peek = scan;
            advance(&peek);
            /* Reject any call inside the parallel loop body. */
            if (peek.token.kind == '(') return false;

            /* Record inner let/const/var declarations so they don't look like globals. */
            if (prev_kind == TS_LET || prev_kind == TS_CONST || prev_kind == TS_VAR) {
                if (inner_decl_cnt >= 32) return false;
                inner_decls[inner_decl_cnt++] = tok.text;
                prev_kind = tok.kind;
                advance(&scan);
                continue;
            }

            /* Check if this name is declared inside the body or is the loop IV. */
            if (cf_str_eq(tok.text, iv_loc->name)) {
                /* Do not allow modifying the outer IV inside the body. */
                if (peek.token.kind == '=' || peek.token.kind == TS_COMPOUND ||
                    peek.token.kind == TS_LOGICAL_ASSIGN ||
                    peek.token.kind == TS_INC || peek.token.kind == TS_DEC ||
                    prev_kind == TS_INC || prev_kind == TS_DEC)
                    return false;
                prev_kind = tok.kind;
                advance(&scan);
                continue;
            }

            bool is_inner = false;
            for (unsigned d = 0; d < inner_decl_cnt; d++) {
                if (cf_str_eq(inner_decls[d], tok.text)) { is_inner = true; break; }
            }
            if (is_inner) {
                prev_kind = tok.kind;
                advance(&scan);
                continue;
            }

            /* Otherwise it MUST be an outer scalar local (< first). */
            TsLocal *loc = find_local(p, tok.text);
            if (!loc) return false;
            int li = (int)(loc - p->locals);
            if (li < 0 || (unsigned)li >= first) return false;
            if ((loc->type != TY_F64 && loc->type != TS_TYPE_INT && loc->type != TY_BOOL) || loc->cell)
                return false;

            bool is_write = (peek.token.kind == '=' || peek.token.kind == TS_COMPOUND ||
                             peek.token.kind == TS_LOGICAL_ASSIGN ||
                             peek.token.kind == TS_INC || peek.token.kind == TS_DEC ||
                             prev_kind == TS_INC || prev_kind == TS_DEC);
            if (is_write) {
                if (!ts_tok_is_pluseq(peek.token) || loc->type != TY_F64) return false;
                if (cap_used[li] && !cap_red[li]) return false; /* read elsewhere */
                cap_red[li] = 1;
                cap_used[li] = 1;
            } else {
                if (cap_red[li]) return false; /* reduction var cannot also be read */
                cap_used[li] = 1;
            }
        }
        prev_kind = tok.kind;
        advance(&scan);
    }

    if (!has_inner_loop) return false;

    /* Count captures and ensure at most one reduction variable. */
    int red_li = -1;
    uint32_t ncaps = 0;
    TsParCap caps[TS_PAR_MAX_CAPS];
    int cap_local_idx[TS_PAR_MAX_CAPS];
    int bound_cap = -1;

    if (!bound_is_const) cap_used[bound_local] = 1;
    for (unsigned i = 0; i < first; i++) {
        if (!cap_used[i]) continue;
        if (cap_red[i]) {
            if (red_li >= 0) return false;
            red_li = (int)i;
            continue;
        }
        if (ncaps >= TS_PAR_MAX_CAPS) return false;
        caps[ncaps] = (TsParCap){
            .name = p->locals[i].name,
            .type = p->locals[i].type,
            .read_only = p->locals[i].read_only ? 1 : 0,
            .ctx_off = ncaps * 8u,
        };
        cap_local_idx[ncaps] = (int)i;
        if (!bound_is_const && (int)i == bound_local) bound_cap = (int)ncaps;
        ncaps++;
    }
    if (red_li < 0) return false; /* pure loop with no reduction has no observable output */

    int line = body_start.token.line;
    uint32_t par_cid = ts_alloc_par_core(p, line);

    uint32_t iv_init_off  = ncaps * 8u;
    uint32_t partials_off = (ncaps + 1u) * 8u;
    uint32_t ctx_size     = partials_off + TS_PAR_CHUNKS * 8u;

    TsParTask *task = &ts_par_tasks[ts_par_task_count++];
    *task = (TsParTask){
        .kind = TS_PAR_LOOP,
        .core_id = par_cid,
        .file = p->file,
        .body = body_start,
        .iv_name = iv_loc->name,
        .iv_type = iv_loc->type,
        .iv_init_off = iv_init_off,
        .bound_is_const = bound_is_const,
        .bound_const = bound_const,
        .bound_cap = bound_cap,
        .has_red = true,
        .red_name = p->locals[red_li].name,
        .partials_off = partials_off,
        .ncaps = ncaps,
    };
    memcpy(task->caps, caps, ncaps * sizeof(TsParCap));

    /* Allocate ctx on caller stack (16-byte aligned). */
    uint32_t ctx_off = (p->core->local_mem_bytes + 15u) & ~15u;
    p->core->local_mem_bytes = ctx_off + ctx_size;
    uint16_t ctxp = emit(p, OP_STACK_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, (int32_t)ctx_off);

    for (uint32_t i = 0; i < ncaps; i++) {
        const TsLocal *loc = &p->locals[cap_local_idx[i]];
        uint16_t w = read_slot(p, loc->type, loc->slot);
        ts_par_ctx_store(p, ctxp, caps[i].ctx_off, loc->type, w);
    }
    /* Store initial IV value as TY_F64. */
    uint16_t iv_w = read_slot(p, iv_loc->type, iv_loc->slot);
    if (iv_loc->type != TY_F64) iv_w = op(p, OP_ITOF, FLAG_FLOAT, iv_w, WIRE_NONE);
    ts_par_ctx_store(p, ctxp, iv_init_off, TY_F64, iv_w);

    /* Compute trip estimate = (int64_t)(bound - init) * 16 (inner loop amplifies work). */
    uint16_t bnd_f;
    if (bound_is_const) {
        bnd_f = number_value(p, bound_const).wire;
    } else {
        const TsLocal *bl = &p->locals[bound_local];
        bnd_f = read_slot(p, bl->type, bl->slot);
        if (bl->type != TY_F64) bnd_f = op(p, OP_ITOF, FLAG_FLOAT, bnd_f, WIRE_NONE);
    }
    uint16_t diff_f = op(p, OP_FSUB, FLAG_FLOAT, bnd_f, iv_w);
    uint16_t trips  = op(p, OP_FTOI, 0, diff_f, WIRE_NONE);
    trips = op(p, OP_SHL, 0, trips, constant(p, FLAG_NONNEG, 4)); /* *16 for inner loop */

    ts_emit_run_parallel(p, par_cid, TS_PAR_CHUNKS, ctxp, trips, line);

    /* Fold per-chunk partials in deterministic chunk order into red_local. */
    const TsLocal *rloc = &p->locals[red_li];
    uint16_t acc = read_slot(p, TY_F64, rloc->slot);
    for (int c = 0; c < TS_PAR_CHUNKS; c++) {
        uint16_t part = ts_par_ctx_load(p, ctxp, partials_off + (uint32_t)c * 8u, TY_F64);
        acc = op(p, OP_FADD, FLAG_FLOAT, acc, part);
    }
    write_slot(p, ts_value(TY_F64, acc), rloc->slot);

    p->lex = end_lex;
    return true;
}

static void lower_ts_par_loop_core(TsParser *p, const TsParTask *task) {
    IPCore *core = p->core = &g_cf.cores[task->core_id];
    core->start_node = g_cf.node_count;
    p->file = task->file;
    p->lex = task->body;
    p->local_count = 0;
    p->version_depth = 0;
    p->has_closures = false;
    p->in_closure = false;
    p->async_body = false;
    p->method_class = 0;
    p->borrowed_params = 0;
    p->capture_names = 0;
    p->control = NULL;
    p->concat_count = 0;
    p->needs_super = false;

    /* Reserve parameter slots 0 (chunk), 1 (nchunks), 2 (ctx). */
    uint16_t p0 = slot(p, TY_I64);
    uint16_t p1 = slot(p, TY_I64);
    uint16_t p2 = slot(p, TY_I64);
    uint16_t chunk_w   = emit(p, OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, p0);
    uint16_t nchunks_w = emit(p, OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, p1);
    uint16_t ctx_w     = emit(p, OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, p2);

    uint16_t chunk_sl = slot(p, TY_I64);
    uint16_t ctx_sl   = slot(p, TY_I64);
    write_slot(p, ts_value(TY_I64, chunk_w), chunk_sl);
    write_slot(p, ts_value(TY_I64, ctx_w), ctx_sl);

    /* Materialize captured read-only locals. */
    uint16_t bound_f_sl = 0;
    for (uint32_t i = 0; i < task->ncaps; i++) {
        const TsParCap *c = &task->caps[i];
        add_local(p, (TsToken){c->name, TS_NAME, task->body.token.line}, c->type, c->read_only != 0);
        uint16_t val = ts_par_ctx_load(p, ctx_w, c->ctx_off, c->type);
        write_slot(p, ts_value(c->type, val), p->locals[p->local_count - 1].slot);
        if (!task->bound_is_const && (int)i == task->bound_cap) {
            bound_f_sl = slot(p, TY_F64);
            uint16_t bf = (c->type == TY_F64) ? val : op(p, OP_ITOF, FLAG_FLOAT, val, WIRE_NONE);
            write_slot(p, ts_value(TY_F64, bf), bound_f_sl);
        }
    }
    if (task->bound_is_const) {
        bound_f_sl = slot(p, TY_F64);
        write_slot(p, number_value(p, task->bound_const), bound_f_sl);
    }

    /* Local per-chunk reduction accumulator initialized to 0.0. */
    uint16_t red_sl = 0;
    if (task->has_red) {
        add_local(p, (TsToken){task->red_name, TS_NAME, task->body.token.line}, TY_F64, false);
        red_sl = p->locals[p->local_count - 1].slot;
        write_slot(p, number_value(p, 0.0), red_sl);
    }

    /* Outer cyclic IV: y = init + (double)chunk; while (y < bound) { body; y += (double)nchunks; } */
    add_local(p, (TsToken){task->iv_name, TS_NAME, task->body.token.line}, TY_F64, false);
    uint16_t iv_sl = p->locals[p->local_count - 1].slot;
    uint16_t init_f = ts_par_ctx_load(p, ctx_w, task->iv_init_off, TY_F64);
    uint16_t chunk_f = op(p, OP_ITOF, FLAG_FLOAT, chunk_w, WIRE_NONE);
    uint16_t step_f = op(p, OP_ITOF, FLAG_FLOAT, nchunks_w, WIRE_NONE);
    uint16_t step_sl = slot(p, TY_F64);
    write_slot(p, ts_value(TY_F64, step_f), step_sl);
    write_slot(p, ts_value(TY_F64, op(p, OP_FADD, FLAG_FLOAT, init_f, chunk_f)), iv_sl);

    uint32_t lbl_head = label(p), lbl_end = label(p);
    branch(p, OP_LABEL, WIRE_NONE, lbl_head);
    uint16_t cur_iv = read_slot(p, TY_F64, iv_sl);
    uint16_t cur_bnd = read_slot(p, TY_F64, bound_f_sl);
    uint16_t cond = emit(p, OP_FCMP, FLAG_PURE | FLAG_BOOL, CC_LT, cur_iv, cur_bnd, 0);
    branch(p, OP_BRZ, cond, lbl_end);

    ts_in_par_core = true;
    statement(p);
    ts_in_par_core = false;

    uint16_t next_iv = op(p, OP_FADD, FLAG_FLOAT, read_slot(p, TY_F64, iv_sl),
                          read_slot(p, TY_F64, step_sl));
    write_slot(p, ts_value(TY_F64, next_iv), iv_sl);
    branch(p, OP_JMP, WIRE_NONE, lbl_head);

    branch(p, OP_LABEL, WIRE_NONE, lbl_end);
    if (task->has_red) {
        uint16_t part_val = read_slot(p, TY_F64, red_sl);
        uint16_t st = emit(p, OP_MEM_ST, FLAG_FLOAT, MEM_AUX(MEM_F64, 3),
                           read_slot(p, TY_I64, ctx_sl), read_slot(p, TY_I64, chunk_sl),
                           (int32_t)task->partials_off);
        g_cf.nodes[st].in2 = part_val;
    }
    emit(p, OP_RET, 0, 0, constant(p, FLAG_NONNEG, 0), WIRE_NONE, 0);
    core->end_node = g_cf.node_count;
    p->local_count = 0;
}

/* ============================================================================
 * Target 2: Parallel pure binary self-recursion (e.g., fib(n))
 * ============================================================================ */
static bool parse_small_pos_int(TsToken tok, double *out) {
    if (tok.kind != TS_NUM || tok.text.len == 0 || tok.text.len > 8) return false;
    char buf[16];
    memcpy(buf, tok.text.ptr, tok.text.len);
    buf[tok.text.len] = '\0';
    double v = strtod(buf, NULL);
    if (v < 1.0 || v > 4.0 || (double)(int)v != v) return false;
    *out = v;
    return true;
}

static bool try_emit_ts_parallel_binrec(TsParser *p, uint32_t id) {
    if (g_cf.par_threads <= 1 || g_cf.par_unroll || ts_in_par_core) return false;
    if (ts_par_task_count + 2 > TS_PAR_MAX_TASKS) return false;

    IPCore *core = &g_cf.cores[id];
    const TsFunction *fn = &functions[id];
    if (core->num_params != 1 || core->ret_type.base != TY_F64) return false;
    if (g_cf.param_types[core->param_offset].base != TY_F64) return false;
    if (fn->has_closures || fn->async || fn->generator || fn->dynamic || fn->class_id ||
        closures[id].active || fn->member_kind == TS_EXPR_INIT) return false;

    CfStr param_name = g_cf.body_params[core->body_param_offset].name;
    CfStr fn_name = fn->name;

    /* Match: { if (n < K | n <= K) return (n | C); return f(n - a) + f(n - b); } */
    TsLexer scan = fn->body;
    if (scan.token.kind != '{') return false;
    advance(&scan);
    if (scan.token.kind != TS_IF) return false;
    advance(&scan);
    if (scan.token.kind != '(') return false;
    advance(&scan);
    if (scan.token.kind != TS_NAME || !cf_str_eq(scan.token.text, param_name)) return false;
    advance(&scan);
    uint8_t cmp_cc;
    if (scan.token.kind == '<') cmp_cc = CC_LT;
    else if (scan.token.kind == TS_LE) cmp_cc = CC_LE;
    else return false;
    advance(&scan);
    if (scan.token.kind != TS_NUM || scan.token.text.len >= 32) return false;
    char kbuf[32];
    memcpy(kbuf, scan.token.text.ptr, scan.token.text.len);
    kbuf[scan.token.text.len] = '\0';
    double base_k = strtod(kbuf, NULL);
    advance(&scan);
    if (scan.token.kind != ')') return false;
    advance(&scan);

    bool base_brace = (scan.token.kind == '{');
    if (base_brace) advance(&scan);
    if (scan.token.kind != TS_RETURN) return false;
    advance(&scan);
    bool base_is_param = false;
    double base_const = 0.0;
    if (scan.token.kind == TS_NAME && cf_str_eq(scan.token.text, param_name)) {
        base_is_param = true;
        advance(&scan);
    } else if (scan.token.kind == TS_NUM && scan.token.text.len < 32) {
        char cbuf[32];
        memcpy(cbuf, scan.token.text.ptr, scan.token.text.len);
        cbuf[scan.token.text.len] = '\0';
        base_const = strtod(cbuf, NULL);
        advance(&scan);
    } else {
        return false;
    }
    if (scan.token.kind == ';') advance(&scan);
    if (base_brace) {
        if (scan.token.kind != '}') return false;
        advance(&scan);
    }

    if (scan.token.kind != TS_RETURN) return false;
    advance(&scan);
    /* First recursive call: fn(n - a) */
    if (scan.token.kind != TS_NAME || !cf_str_eq(scan.token.text, fn_name)) return false;
    advance(&scan);
    if (scan.token.kind != '(') return false;
    advance(&scan);
    if (scan.token.kind != TS_NAME || !cf_str_eq(scan.token.text, param_name)) return false;
    advance(&scan);
    if (scan.token.kind != '-') return false;
    advance(&scan);
    double step_a = 0.0;
    if (!parse_small_pos_int(scan.token, &step_a)) return false;
    advance(&scan);
    if (scan.token.kind != ')') return false;
    advance(&scan);

    if (scan.token.kind != '+') return false;
    advance(&scan);

    /* Second recursive call: fn(n - b) */
    if (scan.token.kind != TS_NAME || !cf_str_eq(scan.token.text, fn_name)) return false;
    advance(&scan);
    if (scan.token.kind != '(') return false;
    advance(&scan);
    if (scan.token.kind != TS_NAME || !cf_str_eq(scan.token.text, param_name)) return false;
    advance(&scan);
    if (scan.token.kind != '-') return false;
    advance(&scan);
    double step_b = 0.0;
    if (!parse_small_pos_int(scan.token, &step_b)) return false;
    advance(&scan);
    if (scan.token.kind != ')') return false;
    advance(&scan);
    if (scan.token.kind == ';') advance(&scan);
    if (scan.token.kind != '}') return false;

    /* Allocate serial helper core (gets pass_tail_accum_loop!) and parallel worker core. */
    int line = fn->body.token.line;
    if (g_cf.core_count + 2 > MAX_CORES) return false;

    uint32_t serial_cid = g_cf.core_count++;
    IPCore *sc = &g_cf.cores[serial_cid];
    cf_reset_core(sc);
    snprintf(sc->name, sizeof(sc->name), ".Lcf_ts_serial_%u", id);
    cf_core_origin(sc, files[fn->file].path, line, sc->name);
    sc->is_static = true;
    sc->no_fp_contract = true;
    sc->ret_type = ts_ctype(TY_F64);
    sc->num_params = 1;
    sc->param_offset = cf_reserve_param_types(1);
    g_cf.param_types[sc->param_offset] = ts_ctype(TY_F64);
    functions[serial_cid] = (TsFunction){.file = fn->file, .name = cf_str_cstr(sc->name)};

    uint32_t par_cid = ts_alloc_par_core(p, line);

    ts_par_tasks[ts_par_task_count++] = (TsParTask){
        .kind = TS_PAR_SERIAL_BINREC,
        .core_id = serial_cid,
        .file = fn->file,
        .cmp_cc = cmp_cc,
        .base_k = base_k,
        .base_is_param = base_is_param,
        .base_const = base_const,
        .step_a = step_a,
        .step_b = step_b,
    };
    ts_par_tasks[ts_par_task_count++] = (TsParTask){
        .kind = TS_PAR_BINREC,
        .core_id = par_cid,
        .file = fn->file,
        .serial_core_id = serial_cid,
    };

    /* Emit top-level parallel dispatcher in core `id`. */
    p->core = core;
    core->start_node = g_cf.node_count;
    uint16_t n_sl = slot(p, TY_F64);
    uint16_t n_w = emit(p, OP_FFLOP_RD, FLAG_PURE | FLAG_FLOAT, 0, WIRE_NONE, WIRE_NONE, n_sl);

    double max_step = step_a > step_b ? step_a : step_b;
    double thresh = base_k + TS_PAR_BIN_DEPTH * max_step + 1.0;
    if (thresh < 30.0) thresh = 30.0;

    uint32_t lbl_serial = label(p);
    uint16_t ok = emit(p, OP_FCMP, FLAG_PURE | FLAG_BOOL, CC_GE,
                       n_w, number_value(p, thresh).wire, 0);
    branch(p, OP_BRZ, ok, lbl_serial);

    /* Expand D=6 levels into 64 independent sub-tasks, sorted ascending by offset
     * (largest sub-problems first for LPT dynamic work-stealing). */
    double offs[TS_PAR_BIN_TASKS];
    for (int m = 0; m < TS_PAR_BIN_TASKS; m++) {
        int bcnt = 0;
        for (int bit = 0; bit < TS_PAR_BIN_DEPTH; bit++)
            if (m & (1 << bit)) bcnt++;
        offs[m] = (TS_PAR_BIN_DEPTH - bcnt) * step_a + bcnt * step_b;
    }
    for (int i = 1; i < TS_PAR_BIN_TASKS; i++) {
        double v = offs[i];
        int j = i - 1;
        while (j >= 0 && offs[j] > v) { offs[j + 1] = offs[j]; j--; }
        offs[j + 1] = v;
    }

    uint32_t res_off = TS_PAR_BIN_TASKS * 8u;
    uint32_t ctx_size = TS_PAR_BIN_TASKS * 16u;
    uint32_t ctx_off = (core->local_mem_bytes + 15u) & ~15u;
    core->local_mem_bytes = ctx_off + ctx_size;
    uint16_t ctxp = emit(p, OP_STACK_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, (int32_t)ctx_off);

    uint16_t cur_n = read_slot(p, TY_F64, n_sl);
    for (int k = 0; k < TS_PAR_BIN_TASKS; k++) {
        uint16_t arg_k = op(p, OP_FSUB, FLAG_FLOAT, cur_n, number_value(p, offs[k]).wire);
        ts_par_ctx_store(p, ctxp, (uint32_t)k * 8u, TY_F64, arg_k);
    }

    ts_emit_run_parallel(p, par_cid, TS_PAR_BIN_TASKS, ctxp,
                         constant(p, FLAG_NONNEG, TS_PAR_BIN_TASKS * 16), line);

    uint16_t sum = ts_par_ctx_load(p, ctxp, res_off, TY_F64);
    for (int k = 1; k < TS_PAR_BIN_TASKS; k++) {
        uint16_t part = ts_par_ctx_load(p, ctxp, res_off + (uint32_t)k * 8u, TY_F64);
        sum = op(p, OP_FADD, FLAG_FLOAT, sum, part);
    }
    emit(p, OP_RET, FLAG_FLOAT, 0, sum, WIRE_NONE, 0);

    branch(p, OP_LABEL, WIRE_NONE, lbl_serial);
    TsValue sarg = ts_value(TY_F64, read_slot(p, TY_F64, n_sl));
    TsValue sres = emit_call(p, OP_CORE_CALL, (int)serial_cid,
                             call_signature(OP_CORE_CALL, (int)serial_cid), &sarg);
    emit(p, OP_RET, FLAG_FLOAT, 0, sres.wire, WIRE_NONE, 0);

    core->end_node = g_cf.node_count;
    p->local_count = 0;
    return true;
}

static void lower_ts_par_serial_binrec_core(TsParser *p, const TsParTask *task) {
    IPCore *core = p->core = &g_cf.cores[task->core_id];
    core->start_node = g_cf.node_count;
    p->local_count = 0;

    uint16_t n_sl = slot(p, TY_F64);
    uint16_t n_w = emit(p, OP_FFLOP_RD, FLAG_PURE | FLAG_FLOAT, 0, WIRE_NONE, WIRE_NONE, n_sl);

    uint32_t lbl_rec = label(p);
    uint16_t is_base = emit(p, OP_FCMP, FLAG_PURE | FLAG_BOOL, task->cmp_cc,
                            n_w, number_value(p, task->base_k).wire, 0);
    branch(p, OP_BRZ, is_base, lbl_rec);
    uint16_t base_w = task->base_is_param ? read_slot(p, TY_F64, n_sl)
                                          : number_value(p, task->base_const).wire;
    emit(p, OP_RET, FLAG_FLOAT, 0, base_w, WIRE_NONE, 0);

    branch(p, OP_LABEL, WIRE_NONE, lbl_rec);
    TsSignature sig = call_signature(OP_CORE_CALL, (int)task->core_id);
    TsValue a1 = ts_value(TY_F64, op(p, OP_FSUB, FLAG_FLOAT, read_slot(p, TY_F64, n_sl),
                                     number_value(p, task->step_a).wire));
    TsValue r1 = emit_call(p, OP_CORE_CALL, (int)task->core_id, sig, &a1);

    TsValue a2 = ts_value(TY_F64, op(p, OP_FSUB, FLAG_FLOAT, read_slot(p, TY_F64, n_sl),
                                     number_value(p, task->step_b).wire));
    TsValue r2 = emit_call(p, OP_CORE_CALL, (int)task->core_id, sig, &a2);
    uint16_t sum = op(p, OP_FADD, FLAG_FLOAT, r1.wire, r2.wire);
    emit(p, OP_RET, FLAG_FLOAT, 0, sum, WIRE_NONE, 0);

    core->end_node = g_cf.node_count;
    p->local_count = 0;
}

static void lower_ts_par_binrec_core(TsParser *p, const TsParTask *task) {
    IPCore *core = p->core = &g_cf.cores[task->core_id];
    core->start_node = g_cf.node_count;
    p->local_count = 0;

    uint16_t p0 = slot(p, TY_I64);
    (void)slot(p, TY_I64);
    uint16_t p2 = slot(p, TY_I64);
    uint16_t chunk_w = emit(p, OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, p0);
    uint16_t ctx_w   = emit(p, OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, p2);
    uint16_t chunk_sl = slot(p, TY_I64);
    uint16_t ctx_sl   = slot(p, TY_I64);
    write_slot(p, ts_value(TY_I64, chunk_w), chunk_sl);
    write_slot(p, ts_value(TY_I64, ctx_w), ctx_sl);

    uint16_t arg_w = emit(p, OP_MEM_LD, FLAG_FLOAT | FLAG_PURE, MEM_AUX(MEM_F64, 3),
                          ctx_w, chunk_w, 0);
    TsValue arg = ts_value(TY_F64, arg_w);
    TsValue res = emit_call(p, OP_CORE_CALL, (int)task->serial_core_id,
                            call_signature(OP_CORE_CALL, (int)task->serial_core_id), &arg);

    uint16_t st = emit(p, OP_MEM_ST, FLAG_FLOAT, MEM_AUX(MEM_F64, 3),
                       read_slot(p, TY_I64, ctx_sl), read_slot(p, TY_I64, chunk_sl),
                       (int32_t)(TS_PAR_BIN_TASKS * 8u));
    g_cf.nodes[st].in2 = res.wire;
    emit(p, OP_RET, 0, 0, constant(p, FLAG_NONNEG, 0), WIRE_NONE, 0);

    core->end_node = g_cf.node_count;
    p->local_count = 0;
}

static bool lower_ts_par_task(TsParser *p, uint32_t id) {
    const TsParTask *task = ts_find_par_task(id);
    if (!task) return false;
    switch (task->kind) {
    case TS_PAR_LOOP:          lower_ts_par_loop_core(p, task); break;
    case TS_PAR_SERIAL_BINREC: lower_ts_par_serial_binrec_core(p, task); break;
    case TS_PAR_BINREC:        lower_ts_par_binrec_core(p, task); break;
    default: return false;
    }
    return true;
}
