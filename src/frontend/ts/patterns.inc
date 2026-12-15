/* An expression default runs only on the undefined arm. */
static TsValue expression_default(TsParser *p, TsValue value) {
    if (!take(p, '=')) return value;
    TsValue args[] = {value, empty_value(p, false)};
    TsValue missing = runtime_call(p, CF_STR_LIT("__cf_ts_any_equal"), TY_BOOL, args, 2);
    uint16_t index = slot(p, TS_TYPE_ANY);
    uint32_t keep = label(p);
    write_slot(p, value, index);
    branch(p, OP_BRZ, missing.wire, keep);
    release_value(p, value);
    int line = p->lex.token.line;
    write_slot(p, coerce(p, line, TS_TYPE_ANY, expression(p, 1)), index);
    branch(p, OP_LABEL, WIRE_NONE, keep);
    return ts_value(TS_TYPE_ANY, read_slot(p, TS_TYPE_ANY, index));
}

/* Evaluate the source once, then bind or assign its fields left to right. */
static bool assignment_pattern(TsLexer look) {
    int open = look.token.kind;
    if (open != '[' && open != '{') return false;
    int close = open == '[' ? ']' : '}';
    advance(&look);
    while (look.token.kind == TS_NAME || look.token.kind == ':' || look.token.kind == ',') advance(&look);
    if (look.token.kind != close) return false;
    advance(&look);
    return look.token.kind == '=';
}

static void skip_pattern(TsParser *p) {
    int open = p->lex.token.kind, close = open == '[' ? ']' : '}';
    advance(&p->lex);
    skip_to_closing(p, open, close);
    expect(p, close, "end of binding pattern");
}

static void bind_pattern(TsParser *p, TsValue object, bool declare, bool read_only) {
    bool array = take(p, '[');
    if (!array) expect(p, '{', "a binding pattern");
    int close = array ? ']' : '}';
    unsigned i = 0;
    while (p->lex.token.kind != close) {
        if (array && take(p, ',')) { i++; continue; }
        TsToken property = name_token(p);
        TsToken name = !array && take(p, ':') ? name_token(p) : property;
        TsValue key = array ? number_value(p, i++) : ascii_literal(p, property.text);
        TsValue args[] = {object, coerce(p, name.line, TS_TYPE_ANY, key)};
        TsValue value = runtime_call(p, CF_STR_LIT("__cf_ts_any_get"), TS_TYPE_ANY, args, 2);
        release_value(p, args[1]);
        value = expression_default(p, value);
        if (declare) {
            add_local(p, name, TS_TYPE_ANY, read_only);
            TsLocal *local = &p->locals[p->local_count - 1];
            write_slot(p, value, local->slot);
            share_local(p, local);
        } else assign_local(p, name, value);
        if (!take(p, ',')) break;
    }
    expect(p, close, "end of binding pattern");
}

static TsValue pattern_value(TsParser *p, bool declare, bool read_only) {
    TsLexer names = p->lex;
    skip_pattern(p);
    if (declare && take(p, ':')) parse_type(p, false, false, false);
    expect(p, '=', "'=' after bindings");
    TsValue object = coerce(p, names.token.line, TS_TYPE_ANY, expression(p, 1));
    TsLexer after = p->lex;
    p->lex = names;
    bind_pattern(p, object, declare, read_only);
    p->lex = after;
    return object;
}
