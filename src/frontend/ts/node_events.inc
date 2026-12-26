/* Both the default export and EventEmitter refer to the same built-in
 * class. Inherited methods and class fields can share the dynamic path. */
static const char *const event_exports[] = {"once"};

static TsValue parse_event_call(TsParser *p, uint32_t method, int line) {
    return node_member(p, "node:events", event_exports[method], line);
}

static uint32_t emitter_class;
static bool is_emitter_class(uint32_t id);
static void register_event_class(TsParser *p, int line);

static bool event_method(TsParser *p, TsValue self, TsToken method, TsValue *result) {
    CfStr key = method.text;
    bool once = cf_str_eq(key, CF_STR_LIT("once")) || cf_str_eq(key, CF_STR_LIT("prependOnceListener"));
    bool prepend = cf_str_eq(key, CF_STR_LIT("prependListener")) || cf_str_eq(key, CF_STR_LIT("prependOnceListener"));
    bool on = once || prepend || cf_str_eq(key, CF_STR_LIT("on")) || cf_str_eq(key, CF_STR_LIT("addListener"));
    bool off = cf_str_eq(key, CF_STR_LIT("off")) || cf_str_eq(key, CF_STR_LIT("removeListener"));
    bool all = cf_str_eq(key, CF_STR_LIT("removeAllListeners"));
    bool send = cf_str_eq(key, CF_STR_LIT("emit"));
    bool names = cf_str_eq(key, CF_STR_LIT("eventNames"));
    bool count = cf_str_eq(key, CF_STR_LIT("listenerCount"));
    if (!on && !off && !all && !send && !count && !names && !cf_str_eq(key, CF_STR_LIT("listeners"))) return false;
    int line = method.line;
    TsValue args[4];
    args[0] = coerce(p, line, TS_TYPE_ANY, self);
    args[1] = names || (all && p->lex.token.kind == ')') ? empty_value(p, false) :
              coerce(p, line, TS_TYPE_ANY, expression(p, 1));
    if (send) {
        if (p->lex.token.kind != ')') expect(p, ',', "',' before event payload");
        args[2] = argument_array(p);
        *result = throwing_builtin(p, CF_STR_LIT("__cf_ts_emit"), TY_BOOL, args, 3);
        return true;
    }
    if (on || off || (count && p->lex.token.kind == ',')) {
        expect(p, ',', "',' before listener");
        args[2] = coerce(p, line, TS_TYPE_ANY, expression(p, 1));
    } else args[2] = empty_value(p, false);
    take(p, ',');
    expect(p, ')', "')' after event arguments");
    if (on || off || all) {
        args[3] = ts_value(TY_I64, constant(p, FLAG_NONNEG, once + 2 * prepend));
        *result = throwing_builtin(p, on ? CF_STR_LIT("__cf_ts_listen") : CF_STR_LIT("__cf_ts_unlisten"),
                                   TS_TYPE_ANY, args, on ? 4 : 3);
        result->class_id = self.class_id;
    } else {
        args[3] = ts_value(TY_I64, constant(p, FLAG_NONNEG, names ? 2 : 1));
        *result = call_builtin(p, CF_STR_LIT("__cf_ts_listeners"), TS_TYPE_ANY, args, 4);
        if (count) {
            TsValue listeners = *result;
            *result = get_property(p, listeners, ascii_literal(p, CF_STR_LIT("length")), line);
            release_value(p, listeners);
        }
    }
    return true;
}
