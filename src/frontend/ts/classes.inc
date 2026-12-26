/* Each instance method is a private core with an explicit receiver. Fields
 * use ordinary boxed properties. Resolve methods from the known class, so
 * unrelated classes can use the same method names. */
typedef struct {
    uint32_t first_method, end_method, first_field, end_field;
    uint32_t first_property, end_property;
    uint32_t base;
    bool function_constructor, builtin_base;
    int prototype;
    uint32_t constructor, file;
    CfStr name;
} TsClass;

typedef struct {
    TsToken key, initial;
    uint32_t computed, initializer;
} TsField;

static TsClass classes[MAX_CORES + 1]; /* zero means no known receiver */

static CfStr class_name(uint32_t id) {
    return classes[id].name;
}
static TsField fields[MAX_CORES];

static int own_member(uint32_t class_id, CfStr name, enum TsMemberKind kind) {
    if (!class_id) return -1;
    const TsClass *info = &classes[class_id];
    for (uint32_t i = info->first_method; i < info->end_method; i++)
        if ((kind == TS_STATIC_METHOD ? functions[i].static_owner : functions[i].class_id) == class_id &&
            functions[i].member_kind == kind &&
            cf_str_eq(functions[i].name, name)) return (int)i;
    return -1;
}

static int class_member(uint32_t id, CfStr name, enum TsMemberKind kind) {
    for (; id; id = classes[id].base) {
        int member = own_member(id, name, kind);
        if (member >= 0) return member;
    }
    return -1;
}

static void register_accessor(TsParser *p, uint32_t id, TsToken key, enum TsMemberKind kind) {
    if (own_member(id, key.text, kind) >= 0 || own_member(id, key.text, TS_METHOD) >= 0 ||
        cf_str_eq(key.text, CF_STR_LIT("constructor")))
        ts_die(key.line, "conflicting accessor '%.*s'", CF_STR_FMT(key.text));
    uint32_t method = register_callable(p, key, id, true, -1);
    const IPCore *core = &g_cf.cores[method];
    if (functions[method].rest || core->num_params != (kind == TS_GETTER ? 1 : 2) ||
        functions[method].required != core->num_params ||
        (kind == TS_GETTER && core->ret_type.base == TY_VOID))
        ts_die(key.line, "invalid accessor signature for '%.*s'", CF_STR_FMT(key.text));
    functions[method].member_kind = kind;
    classes[id].end_method = g_cf.core_count;
}

static bool js_class_file(const char *path) {
    const char *ext = path ? strrchr(path, '.') : NULL;
    return ext && (!strcmp(ext, ".js") || !strcmp(ext, ".cjs") || !strcmp(ext, ".mjs"));
}

static uint32_t new_class(TsBinding *binding, int line) {
    if (class_count == MAX_CORES) ts_die(line, "too many classes");
    uint32_t id = ++class_count;
    TsClass *info = &classes[id];
    *info = (TsClass){.prototype = -1, .constructor = allocate_global(line),
                      .file = binding->file, .name = binding->name};
    info->first_method = info->end_method = g_cf.core_count;
    info->first_field = info->end_field = field_count;
    binding->kind = TS_CLASS_DECL;
    binding->id = id;
    binding->deferred = false;
    return id;
}

static void register_dirent_class(TsParser *p, int line) {
    TsToken name = {CF_STR_LIT("Dirent"), TS_NAME, line};
    dirent_class = new_class(bind_name(p, name, TS_CLASS_DECL, 0, true), line);
}

static bool is_dirent_class(uint32_t id) {
    for (; id; id = classes[id].base) if (id == dirent_class) return true;
    return false;
}

static const TsBinding *constructor_binding(TsParser *p, TsToken name);

static void register_event_class(TsParser *p, int line) {
    TsToken name = {CF_STR_LIT("EventEmitter"), TS_NAME, line};
    TsBinding *item = bind_name(p, name, TS_CLASS_DECL, 0, true);
    emitter_class = new_class(item, line);
    bind_alias(p, (TsToken){CF_STR_LIT("default"), TS_DEFAULT, line}, item, true);
}

static bool is_emitter_class(uint32_t id) {
    for (; id; id = classes[id].base) if (id == emitter_class) return true;
    return false;
}

static bool has_field(uint32_t id, CfStr name) {
    for (; id; id = classes[id].base) {
        for (uint32_t i = classes[id].first_field; i < classes[id].end_field; i++)
            if (!fields[i].computed && cf_str_eq(fields[i].key.text, name)) return true;
        int ctor = own_member(id, CF_STR_LIT("constructor"), TS_METHOD);
        if (ctor < 0) continue;
        uint16_t mask = functions[ctor].parameter_properties;
        uint32_t first = g_cf.cores[ctor].body_param_offset + 1; /* skip this */
        for (uint32_t i = first; mask; i++, mask >>= 1)
            if ((mask & 1) && cf_str_eq(g_cf.body_params[i].name, name)) return true;
    }
    return false;
}

/* Initializers run in the declaring module, isolated from caller locals.
 * Fields see this. Parameter defaults see the preceding typed arguments. */
static uint32_t register_expression_initializer(TsParser *p, uint32_t owner, CfStr *names,
                                                CType *params, uint8_t count, uint8_t result) {
    if (g_cf.core_count == MAX_CORES) ts_die(p->lex.token.line, "too many initializers");
    uint32_t id = g_cf.core_count++;
    IPCore *core = &g_cf.cores[id];
    cf_reset_core(core);
    snprintf(core->name, sizeof(core->name), ".Lcf_ts_init_%u", id);
    cf_core_origin(core, files[p->file].path, p->lex.token.line, "<initializer>");
    core->is_static = true;
    core->no_fp_contract = true;
    core->ret_type = abi_type(result);
    core->num_params = count;
    core->param_offset = cf_reserve_param_types(count);
    if (count) memcpy(g_cf.param_types + core->param_offset, params, count * sizeof(*params));
    core->body_param_offset = cf_save_body_params(names, count);
    functions[id] = (TsFunction){.file = p->file, .body = p->lex, .class_id = owner,
        .member_kind = TS_EXPR_INIT, .receiver_class = owner, .required = count, .type_params = p->type_params};
    p->syntax_only = true;
    syntax_expr(p, 1);
    p->syntax_only = false;
    return id + 1;
}

/* Share the built-in prototype across modules without creating a lexical
 * binding that would mask a local class named Error. */
static uint32_t builtin_base(TsParser *p, TsToken name) {
    for (uint32_t i = 1; i <= class_count; i++)
        if (classes[i].builtin_base && cf_str_eq(classes[i].name, name.text)) return i;
    TsBinding root = {.name = name.text, .file = p->file};
    uint32_t id = new_class(&root, name.line);
    classes[id].builtin_base = true;
    return id;
}

static bool is_collection_class(uint32_t id) {
    while (classes[id].base) id = classes[id].base;
    return classes[id].builtin_base && collection_kind(classes[id].name) >= 0;
}

static void register_class_body(TsParser *p, TsToken name, TsBinding *binding) {
    uint32_t outer = p->type_params;
    type_parameters(p, true);
    uint32_t parent_id = 0;
    if (take(p, TS_EXTENDS)) {
        TsToken base = name_token(p);
        const TsBinding *parent = constructor_binding(p, base);
        int kind = collection_kind(base.text);
        if (!parent && (error_name(base.text) || kind >= 0)) {
            if (kind >= 0) collection_type_arguments(p, kind);
            parent_id = builtin_base(p, base);
        } else if (!parent || parent->kind != TS_CLASS_DECL || !parent->id || parent->id > class_count)
            ts_die(base.line, "expected a previously declared base class '%.*s'", CF_STR_FMT(base.text));
        else {
            parent_id = parent->id;
            erased_type_arguments(p);
        }
    }
    uint32_t id = new_class(binding, name.line);
    TsClass *info = &classes[id];
    info->base = parent_id;
    class_implements(p);
    expect(p, '{', "'{' before class members");
    while (!take(p, '}')) {
        if (take(p, ';')) continue;
        class_modifiers(p);
        if (erased_member(p)) continue;
        bool is_static = cf_str_eq(p->lex.token.text, CF_STR_LIT("static")) &&
                         (peek_kind(p) == TS_NAME || peek_kind(p) == '*');
        if (is_static) {
            advance(&p->lex);
            class_modifiers(p);
        }
        if (cf_str_eq(p->lex.token.text, CF_STR_LIT("async")) && peek_kind(p) == '*')
            ts_die(p->lex.token.line, "native async generators are unsupported");
        bool generator = take(p, '*');
        bool computed = take(p, '[');
        TsToken key = member_token(p);
        if (generator && (cf_str_eq(key.text, CF_STR_LIT("constructor")) ||
                          (p->lex.token.kind != '(' && p->lex.token.kind != '<')))
            ts_die(key.line, "expected a generator method");
        uint32_t key_global = 0;
        if (computed) {
            const TsBinding *item = find_binding(p->file, key.text);
            if (!item || item->kind != TS_GLOBAL)
                ts_die(key.line, "computed fields require a constant key");
            key_global = item->id + 1;
            expect(p, ']', "']' after computed field name");
            if (p->lex.token.kind == '(') ts_die(key.line, "unsupported computed method");
        }
        bool async = !computed && cf_str_eq(key.text, CF_STR_LIT("async")) && p->lex.token.kind == TS_NAME &&
                     p->lex.token.line == key.line;
        if (async) {
            key = name_token(p);
            if (p->lex.token.kind != '(' || cf_str_eq(key.text, CF_STR_LIT("constructor")))
                ts_die(key.line, "expected an async method");
        }
        if (is_static && p->lex.token.kind != '(' && p->lex.token.kind != '<') {
            if (initializer_count == MAX_CORES)
                ts_die(key.line, "too many module initializers");
            take(p, '?');
            class_annotation(p, false);
            bool empty = !take(p, '=');
            /* The constructor object exists before module initialization.
             * Run shared field expressions once, in declaration order. */
            uint32_t init_index = initializer_count++;
            initializers[init_index] = (TsInitializer){
                .lex = p->lex, .file = p->file, .global = (int)info->constructor,
                .prototype_of = id, .key = key, .empty = empty,
            };
            if (!empty) {
                p->syntax_only = true;
                syntax_expr(p, 1);
                p->syntax_only = false;
                initializers[init_index].end = p->lex.token.text.ptr;
                initializers[init_index].closures = initializer_range_closures(
                    initializers[init_index].lex.token.text.ptr, p->lex.token.text.ptr);
            }
            syntax_end(p);
        } else if (is_static) {
            if (own_member(id, key.text, TS_STATIC_METHOD) >= 0)
                ts_die(key.line, "duplicate static method '%.*s'", CF_STR_FMT(key.text));
            /* Static calls take the plain function ABI, with no boxed receiver. */
            uint32_t method = register_callable(p, key, 0, true, -1);
            functions[method].member_kind = TS_STATIC_METHOD;
            functions[method].static_owner = id;
            if (generator) mark_generator(method, key.line);
            if (async) mark_async(p, method, key.line);
            info->end_method = g_cf.core_count;
        } else if (!computed && p->lex.token.kind == TS_NAME &&
            (cf_str_eq(key.text, CF_STR_LIT("get")) || cf_str_eq(key.text, CF_STR_LIT("set")))) {
            enum TsMemberKind kind = cf_str_eq(key.text, CF_STR_LIT("get")) ? TS_GETTER : TS_SETTER;
            register_accessor(p, id, name_token(p), kind);
        } else if (p->lex.token.kind == '(' || p->lex.token.kind == '<') {
            int previous = own_member(id, key.text, TS_METHOD);
            if ((previous >= 0 && (!js_class_file(files[p->file].path) || cf_str_eq(key.text, CF_STR_LIT("constructor")))) ||
                own_member(id, key.text, TS_GETTER) >= 0 || own_member(id, key.text, TS_SETTER) >= 0)
                ts_die(key.line, "duplicate method '%.*s'", CF_STR_FMT(key.text));
            uint32_t method = register_callable(p, key, id, true, previous);
            if (generator) mark_generator(method, key.line);
            if (async) mark_async(p, method, key.line);
            info->end_method = g_cf.core_count;
        } else {
            if (field_count == MAX_CORES) ts_die(key.line, "too many class fields");
            if (!take(p, '?')) take(p, '!');
            class_annotation(p, false);
            TsToken initial = {.kind = TS_UNDEFINED, .line = key.line};
            uint32_t initializer = 0;
            if (take(p, '=')) {
                TsLexer start = p->lex;
                initial = p->lex.token;
                if (literal_type(initial.kind) != TY_VOID) advance(&p->lex);
                if (literal_type(initial.kind) == TY_VOID ||
                    (p->lex.token.kind != ';' && p->lex.token.kind != '}' && p->lex.token.line == initial.line)) {
                    p->lex = start;
                    CfStr receiver = CF_STR_LIT("this");
                    CType type = abi_type(TS_TYPE_ANY);
                    initializer = register_expression_initializer(p, id, &receiver, &type, 1, TS_TYPE_ANY);
                }
            }
            fields[field_count++] = (TsField){key, initial, key_global, initializer};
            info->end_field = field_count;
            syntax_end(p);
        }
    }
    p->type_params = outer;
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

static bool class_read_only(uint32_t class_id, CfStr key) {
    for (; class_id; class_id = classes[class_id].base) {
        const TsClass *info = &classes[class_id];
        for (uint32_t i = info->first_property; i < info->end_property; i++) {
            const TsInitializer *init = &initializers[i];
            if (cf_str_eq(init->key.text, key)) return init->read_only;
        }
    }
    return false;
}

static TsValue object_with_prototype(TsParser *p, uint32_t class_id) {
    while (class_id && classes[class_id].prototype < 0) class_id = classes[class_id].base;
    if (!class_id)
        return runtime_call(p, CF_STR_LIT("__cf_ts_any_object"), TS_TYPE_ANY, NULL, 0);
    TsValue parent = global_value(p, (uint32_t)classes[class_id].prototype);
    return runtime_call(p, CF_STR_LIT("__cf_ts_object_create"), TS_TYPE_ANY, &parent, 1);
}

static void initialize_prototype(TsParser *p, const TsInitializer *init) {
    TsValue object = global_value(p, init->global);
    TsValue key = ascii_literal(p, init->key.text);
    TsValue value = init->empty ? empty_value(p, false) : expression(p, 1);
    set_property(p, object, key, value, init->key.line);
    release_value(p, key);
}

#include "inheritance.inc"

#include "class_values.inc"
