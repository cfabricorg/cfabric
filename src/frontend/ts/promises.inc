/* Native I/O completes synchronously. An async call always yields a boxed
 * result or rejection, whether awaited immediately or passed to a chain. */
/* AUDIT[RED] TS-09 (source): async/await runs synchronously with no microtask queue */
static TsValue promise_method(TsParser *p) {
    TsToken method = name_token(p);
    if (cf_str_eq(method.text, CF_STR_LIT("all"))) {
        expect(p, '(', "'(' after Promise.all");
        TsValue items = coerce(p, method.line, TS_TYPE_ANY, expression(p, 1));
        take(p, ',');
        expect(p, ')', "')' after Promise.all iterable");
        return call_builtin(p, CF_STR_LIT("__cf_ts_promise_all"), TS_TYPE_ANY, &items, 1);
    }
    bool reject = cf_str_eq(method.text, CF_STR_LIT("reject"));
    if (!reject && !cf_str_eq(method.text, CF_STR_LIT("resolve")))
        ts_die(method.line, "unsupported Promise method '%.*s'", CF_STR_FMT(method.text));
    expect(p, '(', "'(' after Promise method");
    TsValue value = p->lex.token.kind == ')' ? empty_value(p, false) : expression(p, 1);
    take(p, ',');
    expect(p, ')', "')' after Promise arguments");
    TsValue args[] = {coerce(p, method.line, TS_TYPE_ANY, value),
                      ts_value(TY_BOOL, constant(p, FLAG_NONNEG | FLAG_BOOL, reject))};
    return call_builtin(p, CF_STR_LIT("__cf_ts_promise"), TS_TYPE_ANY, args, 2);
}

static TsValue await_value(TsParser *p, TsValue value, int line) {
    TsValue arg = coerce(p, line, TS_TYPE_ANY, value);
    begin_throwing_call(p);
    TsValue result = call_builtin(p, CF_STR_LIT("__cf_ts_await"), TS_TYPE_ANY, &arg, 1);
    end_throwing_call(p);
    return result;
}
