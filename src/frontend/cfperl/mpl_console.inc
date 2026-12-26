/* Freestanding backends expose character output. Lower only the helpers
 * a program calls, after main, so a literal line stays a direct console image. */
static bool mpl_console(void) {
    return cf_target_dos32() || cf_target_ilp16();
}

static bool mpl_has_puts(void) {
    return cf_target_dos32() || cf_target_8086() || cf_target_cpm();
}

static CType mpl_console_int(void) {
    return (CType){.base = cf_target_8086() ? TY_I16 : TY_I32};
}

static void mpl_putchar(MplLower *l, uint16_t val) {
    CType type = mpl_console_int();
    int id = mpl_extern("putchar", 1, false, type, &type);
    mpl_call_ext1(l, id, val);
}

static void mpl_newline(MplLower *l) {
    if (mpl_console()) mpl_putchar(l, mpl_const('\r'));
    if (g_cf.target_arch != ARCH_6502) mpl_putchar(l, mpl_const('\n'));
}

static void mpl_puts(MplLower *l, uint16_t val) {
    int id = mpl_extern("puts", 1, false, mpl_console_int(), &mpl_string);
    mpl_call_ext1(l, id, val);
}

static void mpl_setup_core(unsigned id, CfStr name, unsigned arity, bool main);

static uint16_t mpl_helper(MplLower *l, unsigned kind, uint16_t *args) {
    static const CfStr names[] = {CF_STR_INIT("__mpl_number"), CF_STR_INIT("__mpl_text"),
                                  CF_STR_INIT("__mpl_length"), CF_STR_INIT("__mpl_append")};
    unsigned id = g_unit.helpers[kind];
    unsigned arity = kind == MPL_APPEND ? 3 : 1;
    if (!id) {
        id = g_unit.helpers[kind] = g_cf.core_count++;
        mpl_setup_core(id, names[kind], arity, false);
    }
    return mpl_call(l, OP_CORE_CALL, id, args, arity, arity);
}

static void mpl_label(uint8_t op, uint16_t cond, uint32_t label) {
    mpl_node(op, 0, 0, cond, WIRE_NONE, WIRE_NONE, (int32_t)label);
}

static uint16_t mpl_binary(uint8_t op, uint16_t left, uint16_t right) {
    return mpl_node(op, FLAG_PURE, 0, left, right, WIRE_NONE, 0);
}

/* Print the quotient before the last digit. Unsigned magnitude handles
 * the most negative native integer without a signed division overflow. */
static void mpl_emit_number(MplLower *l) {
    uint32_t digits = cf_new_label(0), last = cf_new_label(0);
    uint16_t neg = mpl_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT,
                            mpl_slot_read(0), mpl_const(0), WIRE_NONE, 0);
    mpl_label(OP_BRZ, neg, digits);
    mpl_putchar(l, mpl_const('-'));
    mpl_slot_write(0, mpl_binary(OP_SUB, mpl_const(0), mpl_slot_read(0)));
    mpl_label(OP_LABEL, WIRE_NONE, digits);
    uint16_t quotient = mpl_binary(OP_UDIV, mpl_slot_read(0), mpl_const(10));
    mpl_label(OP_BRZ, quotient, last);
    mpl_helper(l, MPL_NUMBER, &quotient);
    mpl_label(OP_LABEL, WIRE_NONE, last);
    uint16_t rem = mpl_binary(OP_UMOD, mpl_slot_read(0), mpl_const(10));
    mpl_putchar(l, mpl_binary(OP_ADD, rem, mpl_const('0')));
    mpl_node(OP_RET, 0, 0, mpl_const(0), WIRE_NONE, WIRE_NONE, 0);
}

/* Walk a byte string to print it, measure it or append it to a buffer.
 * Append arguments are source, destination and current destination length. */
static void mpl_emit_bytes(MplLower *l, unsigned kind) {
    uint32_t top = cf_new_label(0), done = cf_new_label(0);
    unsigned pos = kind == MPL_APPEND ? 2 : mpl_new_slot(l->core);
    if (kind != MPL_APPEND) mpl_slot_write(pos, mpl_const(0));
    mpl_label(OP_LABEL, WIRE_NONE, top);
    if (kind == MPL_APPEND) {
        uint16_t room = mpl_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT,
                                 mpl_slot_read(pos), mpl_const(MPL_BUF_SIZE - 1), WIRE_NONE, 0);
        mpl_label(OP_BRZ, room, done);
    }
    uint16_t c = mpl_node(OP_MEM_LD, FLAG_PURE, MEM_U8, mpl_slot_read(0),
                          WIRE_NONE, WIRE_NONE, 0);
    mpl_label(OP_BRZ, c, done);
    if (kind == MPL_TEXT) mpl_putchar(l, c);
    if (kind == MPL_APPEND)
        mpl_node(OP_MEM_ST, 0, MEM_U8, mpl_slot_read(1), mpl_slot_read(pos), c, 0);
    mpl_slot_write(0, mpl_binary(OP_ADD, mpl_slot_read(0), mpl_const(1)));
    if (kind != MPL_TEXT)
        mpl_slot_write(pos, mpl_binary(OP_ADD, mpl_slot_read(pos), mpl_const(1)));
    mpl_label(OP_JMP, WIRE_NONE, top);
    mpl_label(OP_LABEL, WIRE_NONE, done);
    if (kind == MPL_APPEND)
        mpl_node(OP_MEM_ST, 0, MEM_U8, mpl_slot_read(1), mpl_slot_read(pos), mpl_const(0), 0);
    mpl_node(OP_RET, 0, 0, mpl_slot_read(pos), WIRE_NONE, WIRE_NONE, 0);
}

static void mpl_emit_helpers(void) {
    for (unsigned kind = 0; kind < MPL_HELPERS; kind++) {
        unsigned id = g_unit.helpers[kind];
        if (!id) continue;
        MplLower l = {.core = &g_cf.cores[id]};
        l.core->start_node = g_cf.node_count;
        if (kind == MPL_NUMBER) mpl_emit_number(&l);
        else mpl_emit_bytes(&l, kind);
        l.core->end_node = g_cf.node_count;
    }
}

static void mpl_console_text(MplLower *l, CfStr text, bool line) {
    if (!line && text.len && text.ptr[text.len - 1] == '\n') {
        text.len--;
        line = true;
    }
    if (line && text.len && mpl_has_puts() && !memchr(text.ptr, '\n', text.len)) {
        mpl_puts(l, mpl_str_addr(text));
        return;
    }
    if (text.len > 4 && !memchr(text.ptr, '\n', text.len)) {
        uint16_t addr = mpl_str_addr(text);
        mpl_helper(l, MPL_TEXT, &addr);
    } else {
        for (size_t i = 0; i < text.len; i++) {
            if (text.ptr[i] == '\n') mpl_newline(l);
            else mpl_putchar(l, mpl_const((unsigned char)text.ptr[i]));
        }
    }
    if (line) mpl_newline(l);
}

static void mpl_console_print(MplLower *l, MplExpr *e, bool line) {
    if (!e) {
        if (line) mpl_newline(l);
    } else if (e->kind == MPL_E_STR) {
        mpl_console_text(l, e->text, line);
    } else if (e->kind == MPL_E_NUM) {
        char digits[32];
        int n = snprintf(digits, sizeof(digits), "%lld", (long long)e->num);
        mpl_console_text(l, cf_str(digits, (size_t)n), line);
    } else if (e->kind == MPL_E_OP && MPL_IS(e->text, ".")) {
        mpl_console_print(l, e->a, false);
        mpl_console_print(l, e->b, line);
    } else {
        uint16_t v = mpl_lower_expr(l, e);
        bool string = mpl_expr_is_str(l, e);
        if (string && line && mpl_has_puts()) mpl_puts(l, v);
        else {
            mpl_helper(l, string ? MPL_TEXT : MPL_NUMBER, &v);
            if (line) mpl_newline(l);
        }
    }
}
