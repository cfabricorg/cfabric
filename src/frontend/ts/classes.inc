/* Each instance method is a private core with an explicit receiver. Fields
 * use ordinary boxed properties. Resolve methods from the known class, so
 * unrelated classes can use the same method names. */
typedef struct {
    uint32_t first_method, end_method, first_field, end_field;
} TsClass;

typedef struct {
    TsToken key, initial;
} TsField;

static TsClass classes[MAX_CORES + 1]; /* zero means no known receiver */
static TsField fields[MAX_CORES];

static int class_member(uint32_t class_id, CfStr name, enum TsMemberKind kind) {
    if (!class_id) return -1;
    const TsClass *info = &classes[class_id];
    for (uint32_t i = info->first_method; i < info->end_method; i++)
        if (functions[i].member_kind == kind && cf_str_eq(functions[i].name, name)) return (int)i;
    return -1;
}

static void register_accessor(TsParser *p, uint32_t id, TsToken key, enum TsMemberKind kind) {
    if (class_member(id, key.text, kind) >= 0 || class_method(id, key.text) >= 0 ||
        cf_str_eq(key.text, CF_STR_LIT("constructor")))
        cf_die(key.line, "TypeScript: conflicting accessor '%.*s'", CF_STR_FMT(key.text));
    uint32_t method = register_callable(p, key, id, true);
    const IPCore *core = &g_cf.cores[method];
    if (functions[method].rest || core->num_params != (kind == TS_GETTER ? 1 : 2) ||
        functions[method].required != core->num_params ||
        (kind == TS_GETTER && core->ret_type.base == TY_VOID))
        cf_die(key.line, "TypeScript: invalid accessor signature for '%.*s'", CF_STR_FMT(key.text));
    functions[method].member_kind = kind;
    classes[id].end_method = g_cf.core_count;
}

static void register_class_body(TsParser *p, TsToken name, TsBinding *binding) {
    if (class_count == MAX_CORES) cf_die(name.line, "TypeScript: too many classes");
    uint32_t id = ++class_count;
    TsClass *info = &classes[id];
    info->first_method = info->end_method = g_cf.core_count;
    info->first_field = info->end_field = field_count;
    binding->kind = TS_CLASS_DECL;
    binding->id = id;
    binding->deferred = false;
    expect(p, '{', "'{' before class members");
    while (!take(p, '}')) {
        if (take(p, ';')) continue;
        TsToken key = name_token(p);
        if (p->lex.token.kind == TS_NAME &&
            (cf_str_eq(key.text, CF_STR_LIT("get")) || cf_str_eq(key.text, CF_STR_LIT("set")))) {
            enum TsMemberKind kind = cf_str_eq(key.text, CF_STR_LIT("get")) ? TS_GETTER : TS_SETTER;
            register_accessor(p, id, name_token(p), kind);
        } else if (p->lex.token.kind == '(') {
            if (class_method(id, key.text) >= 0 || class_member(id, key.text, TS_GETTER) >= 0 ||
                class_member(id, key.text, TS_SETTER) >= 0)
                cf_die(key.line, "TypeScript: duplicate method '%.*s'", CF_STR_FMT(key.text));
            register_callable(p, key, id, true);
            info->end_method = g_cf.core_count;
        } else {
            if (field_count == MAX_CORES) cf_die(key.line, "TypeScript: too many class fields");
            if (take(p, ':')) parse_type(p, false, false, false);
            TsToken initial = {.kind = TS_UNDEFINED, .line = key.line};
            if (take(p, '=')) {
                initial = p->lex.token;
                if (literal_type(initial.kind) == TY_VOID)
                    cf_die(key.line, "TypeScript: expected a literal field initializer");
                advance(&p->lex);
            }
            fields[field_count++] = (TsField){key, initial};
            info->end_field = field_count;
            syntax_end(p);
        }
    }
}

static void register_class(TsParser *p, bool exported, bool is_default) {
    TsToken name = name_token(p);
    TsBinding *binding = bind_name(p, name, TS_CLASS_DECL, 0, exported && !is_default);
    register_class_body(p, name, binding);
    if (is_default) {
        TsToken alias = {CF_STR_LIT("default"), TS_DEFAULT, name.line};
        bind_alias(p, alias, binding, true);
    }
}

static TsValue construct_instance(TsParser *p) {
    TsToken name = name_token(p);
    const TsBinding *binding = find_binding(p->file, name.text);
    if (!binding || binding->kind != TS_CLASS_DECL)
        cf_die(name.line, "TypeScript: unknown class '%.*s'", CF_STR_FMT(name.text));
    expect(p, '(', "'(' after class name");
    TsValue instance = runtime_call(p, CF_STR_LIT("__cf_ts_any_object"), TS_TYPE_ANY, NULL, 0);
    instance.class_id = binding->id;
    const TsClass *info = &classes[binding->id];
    for (uint32_t i = info->first_field; i < info->end_field; i++) {
        TsField field = fields[i];
        TsValue key = ascii_literal(p, field.key.text);
        set_property(p, instance, key, literal_value(p, field.initial), name.line);
    }
    int ctor = class_method(binding->id, CF_STR_LIT("constructor"));
    if (ctor < 0) expect(p, ')', "')' for default constructor");
    else call_arguments(p, name, OP_CORE_CALL, ctor, &instance);
    return instance;
}
