static bool array_callback(TsParser *p, TsValue receiver, TsToken method, TsValue *result) {
    static const char *const methods[] = {
        "map", "flatMap", "filter", "some", "every", "forEach", "find", "findIndex",
        "findLast", "findLastIndex", "reduce", "reduceRight", "sort", "toSorted", NULL
    };
    unsigned i = 0;
    while (methods[i] && !cf_str_eq(method.text, cf_str_cstr(methods[i]))) i++;
    if (!methods[i]) return false;
    bool filter = cf_str_eq(method.text, CF_STR_LIT("filter"));
    if (filter && !find_binding(p->file, CF_STR_LIT("Boolean")) && !find_local(p, CF_STR_LIT("Boolean")) &&
        cf_str_eq(p->lex.token.text, CF_STR_LIT("Boolean"))) return false;
    if (filter && literal_type(p->lex.token.kind) != TY_VOID && peek_kind(p) == ')')
        cf_die(method.line, "TypeScript: only filter(Boolean) or filter(callback) is supported");
    bool copy = cf_str_eq(method.text, CF_STR_LIT("toSorted"));
    bool sort = copy || cf_str_eq(method.text, CF_STR_LIT("sort"));
    bool reverse = cf_str_eq(method.text, CF_STR_LIT("reduceRight"));
    int line = method.line;
    TsValue args[4];
    args[0] = coerce(p, line, TS_TYPE_ANY, receiver);
    args[1] = sort && p->lex.token.kind == ')' ? empty_value(p, false) : coerce(p, line, TS_TYPE_ANY, expression(p, 1));
    bool second = take(p, ',') && p->lex.token.kind != ')';
    if (sort) {
        expect(p, ')', "')' after comparator");
        args[2] = ts_value(TY_BOOL, constant(p, FLAG_NONNEG | FLAG_BOOL, copy));
        *result = throwing_builtin(p, CF_STR_LIT("__cf_ts_sort"), TS_TYPE_ANY, args, 3);
    } else {
        args[2] = second ? coerce(p, line, TS_TYPE_ANY, expression(p, 1)) : empty_value(p, false);
        if (second) take(p, ',');
        expect(p, ')', "')' after callback arguments");
        if (reverse || cf_str_eq(method.text, CF_STR_LIT("reduce"))) {
            args[3] = ts_value(TY_I64, constant(p, FLAG_NONNEG, second + 2 * reverse));
            *result = throwing_builtin(p, CF_STR_LIT("__cf_ts_reduce"), TS_TYPE_ANY, args, 4);
        } else {
            args[3] = ascii_literal(p, method.text);
            *result = throwing_builtin(p, CF_STR_LIT("__cf_ts_array_visit"), TS_TYPE_ANY, args, 4);
        }
    }
    return true;
}

static TsValue array_static_method(TsParser *p) {
    TsToken method = name_token(p);
    if (cf_str_eq(method.text, CF_STR_LIT("prototype")))
        return runtime_call(p, CF_STR_LIT("__cf_ts_array_prototype"), TS_TYPE_ANY, NULL, 0);
    if (p->lex.token.kind != '(' && cf_str_eq(method.text, CF_STR_LIT("isArray")))
        return intrinsic_value(p, method.text);
    expect(p, '(', "'(' after Array method");
    if (cf_str_eq(method.text, CF_STR_LIT("isArray"))) {
        TsValue arg = coerce(p, method.line, TS_TYPE_ANY, expression(p, 1));
        take(p, ',');
        expect(p, ')', "')' after Array.isArray argument");
        return call_builtin(p, CF_STR_LIT("__cf_ts_is_array"), TY_BOOL, &arg, 1);
    }
    if (!cf_str_eq(method.text, CF_STR_LIT("from")))
        cf_die(method.line, "TypeScript: unsupported Array method '%.*s'", CF_STR_FMT(method.text));
    TsValue source = coerce(p, method.line, TS_TYPE_ANY, expression(p, 1));
    TsValue array = throwing_builtin(p, CF_STR_LIT("__cf_ts_array_from"), TS_TYPE_ANY, &source, 1);
    if (take(p, ',') && p->lex.token.kind != ')') {
        TsValue result;
        method.text = CF_STR_LIT("map");
        array_callback(p, array, method, &result);
        return result;
    }
    expect(p, ')', "')' after Array.from arguments");
    return array;
}
