/* A branching, scalar self-recursion can revisit the same input many times.
 * Give each outer call a fresh, bounded stack cache. Slot zero is a sink
 * for non-integers, both signed zeros and keys outside the cache. */
enum { MEMO_SIZE = 64, MEMO_BYTES = MEMO_SIZE * 9 };

/* AUDIT[GREEN] LUA-11 (source): sound bounded 576B stack memoization with slot-0 sink */
static bool memo_candidate(Instance *f) {
    return f->branching && !f->effects && f->def->count == 1 &&
           f->types[0] == NUM && f->result == NUM &&
           !g_cf.cli_no_opt && !(g_cf.cli_flags & CLI_DENSITY) && !CF_DEBUG &&
           cf_bulk_mem_ok() && (g_cf.target_arch == ARCH_ARM64 || g_cf.target_arch == ARCH_X64);
}

static Value memo_argument(Parser *p, Instance *callee) {
    if (callee == p->fn)
        return read_local(p, &p->cache);
    /* Calls are synchronous. Reuse the caller's scratch after the previous
     * call has returned, clearing only the byte validity flags. */
    if (!p->scratch_end) {
        p->core->local_mem_bytes += MEMO_BYTES;
        p->scratch_end = p->core->local_mem_bytes;
    }
    Value base = val(INT, node(p, OP_STACK_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE,
                               p->scratch_end - MEMO_BYTES));
    node(p, OP_MEM_BLOCK, 0, 0, base.w, WIRE_NONE, MEMO_SIZE);
    return base;
}

static void memo_enter(Parser *p) {
    p->cache = (Local){.k = INT, .slot = slot(p, INT)};
    p->key = (Local){.k = INT, .slot = slot(p, INT)};
    Value x = read_local(p, &p->vars[0]);
    Value i = to_int(p, x);
    Value exact = cmp(p, CC_EQ, x, to_num(p, i));
    Value offset = op(p, INT, OP_SUB, i.w, integer(p, 1).w);
    Value range = cmp(p, CC_LO, offset, integer(p, MEMO_SIZE - 1));
    Value valid = op(p, BOOL, OP_AND, exact.w, range.w);
    Value key = val(INT, emit(p, OP_MUX, FLAG_PURE, 0, i.w, integer(p, 0).w, valid.w, 0));
    write_local(p, &p->key, key);
    int miss = label(p);
    branch(p, OP_BRZ, key.w, miss);
    Value base = read_local(p, &p->cache);
    uint16_t hit = node(p, OP_MEM_LD, 0, MEM_U8, base.w, key.w, 0);
    branch(p, OP_BRZ, hit, miss);
    uint16_t result = node(p, OP_MEM_LD, FLAG_FLOAT, MEM_AUX(MEM_F64, 3), base.w, key.w, MEMO_SIZE);
    node(p, OP_RET, FLAG_FLOAT, 0, result, WIRE_NONE, 0);
    mark(p, miss);
}

static void memo_save(Parser *p, Value v) {
    Value base = read_local(p, &p->cache);
    Value key = read_local(p, &p->key);
    emit(p, OP_MEM_ST, FLAG_FLOAT, MEM_AUX(MEM_F64, 3), base.w, key.w, v.w, MEMO_SIZE);
    emit(p, OP_MEM_ST, 0, MEM_U8, base.w, key.w, integer(p, 1).w, 0);
}
