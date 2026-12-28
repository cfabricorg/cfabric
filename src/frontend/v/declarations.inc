typedef struct {
    CfStr export_name;
    CfStr c_name; /* @[c: 'symbol'] on a foreign fn: the C symbol it binds to */
    VLayoutAttributes layout;
    VMemberAttributes metadata;
    bool inline_hint, no_inline, direct_array_access, unsafe_call, manualfree, params, heap, c_typedef;
    bool constructor, markused, noinit, c_extern, no_profile, no_trace, conditional, inactive, noreturn, trusted, ignore_overflow;
    bool cinit, noalloc, nosuspend, flag, json_as_number, allow_multiple_enum_values, comptime;
    VDeprecation deprecated;
} VAttributes;

typedef struct {
    CfStr name, receiver, owner;
    VType collection_receiver;
    VLexer declaration, parameters;
    VTypeParams type_params;
    VAttributes attrs;
    uint16_t file, module;
    uint8_t explicit_count, explicit_slots[V_MAX_TYPE_PARAMS];
    uint8_t receiver_params, receiver_slots[V_MAX_TYPE_PARAMS];
    enum { V_DIRECT_ARG, V_ARRAY_ITEM, V_MAP_KEY, V_MAP_VALUE } component[V_MAX_TYPE_PARAMS];
    VType exact_receiver;
    bool public;
} VGenericFunction;

static CF_VEC(VGenericFunction) generic_functions;

/* Both declaration passes visit functions in source order. Remember where
 * the first pass landed so the second need only parse the signature.
 * A specialization or a lazily loaded builtin can interrupt that order. */
typedef struct {
    const char *open;
    VLexer after;
} VBodyEnd;
static CF_VEC(VBodyEnd) body_ends;
static size_t next_body;

static void skip_declared_body(VParser *p) {
    const char *open = p->lex.next;
    if (!p->declaring_records && next_body < body_ends.count && body_ends.data[next_body].open == open) {
        p->lex = body_ends.data[next_body++].after;
        return;
    }
    skip_block(&p->lex);
    if (p->declaring_records) {
        V_RESERVE(body_ends, body_ends.count + 1, line(p), "V: cannot allocate function positions");
        body_ends.data[body_ends.count++] = (VBodyEnd){open, p->lex};
    }
}

static CfStr attribute_string(VParser *p) {
    VToken value = expect(p, V_STRING, "an attribute string");
    return cf_str(value.text.ptr + 1, value.text.len - 2);
}

static CfStr deprecation_date(VParser *p, int at) {
    expect(p, ':', "':' before deprecation date");
    CfStr date = attribute_string(p);
    if (date.len != 10) cf_die(at, "V: deprecation date must use YYYY-MM-DD");
    for (size_t i = 0; i < date.len; i++) {
        bool valid = (i == 4 || i == 7) ? date.ptr[i] == '-' : isdigit((unsigned char)date.ptr[i]) != 0;
        if (!valid) cf_die(at, "V: deprecation date must use YYYY-MM-DD");
    }
    return date;
}

static VAttributes declaration_attributes(VParser *p) {
    VAttributes attrs = {0};
    while (take(p, '@')) {
        expect(p, '[', "'[' in attribute");
        do {
            VToken attribute = token(p);
            if (take(p, V_UNSAFE)) {
                attrs.unsafe_call = true;
                continue;
            }
            if (take(p, V_IF)) {
                bool enabled = comptime_condition(p, 1);
                attrs.conditional = true;
                attrs.inactive |= !enabled;
                continue;
            }
            VToken argument = {0};
            if (take(p, V_STRING) || take(p, V_RAWSTRING)) {
                add_metadata(p, &attrs.metadata, attribute, argument);
                continue;
            }
            expect(p, V_NAME, "an attribute name");
            bool qualified = qualified_attribute(p, &attribute);
            if (cf_str_eq(attribute.text, CF_STR_LIT("inline"))) {
                attrs.inline_hint = true;
            } else if (cf_str_eq(attribute.text, CF_STR_LIT("generated")) ||
                       cf_str_eq(attribute.text, CF_STR_LIT("keep_args_alive")) ||
                       cf_str_eq(attribute.text, CF_STR_LIT("non_exhaustive")) ||
                       cf_str_eq(attribute.text, CF_STR_LIT("repeatable"))) {
                /* Source metadata. Native calls keep argument storage alive. */
            } else if (cf_str_eq(attribute.text, CF_STR_LIT("noinline"))) {
                attrs.no_inline = true;
            } else if (cf_str_eq(attribute.text, CF_STR_LIT("direct_array_access"))) {
                attrs.direct_array_access = true;
            } else if (cf_str_eq(attribute.text, CF_STR_LIT("manualfree"))) {
                attrs.manualfree = true;
            } else if (cf_str_eq(attribute.text, CF_STR_LIT("markused"))) {
                attrs.markused = true;
            } else if (cf_str_eq(attribute.text, CF_STR_LIT("_constructor"))) {
                attrs.constructor = true;
            } else if (cf_str_eq(attribute.text, CF_STR_LIT("noinit"))) {
                attrs.noinit = true;
            } else if (cf_str_eq(attribute.text, CF_STR_LIT("c_extern"))) {
                attrs.c_extern = true;
            } else if (cf_str_eq(attribute.text, CF_STR_LIT("cinit"))) {
                attrs.cinit = true;
            } else if (cf_str_eq(attribute.text, CF_STR_LIT("no_profile"))) {
                attrs.no_profile = true;
            } else if (cf_str_eq(attribute.text, CF_STR_LIT("no_trace"))) {
                attrs.no_trace = true;
            } else if (cf_str_eq(attribute.text, CF_STR_LIT("noalloc"))) {
                attrs.noalloc = true;
                if (take(p, ':')) argument = metadata_argument(p);
            } else if (cf_str_eq(attribute.text, CF_STR_LIT("nosuspend"))) {
                attrs.nosuspend = true;
            } else if (cf_str_eq(attribute.text, CF_STR_LIT("noreturn"))) {
                attrs.noreturn = true;
            } else if (cf_str_eq(attribute.text, CF_STR_LIT("trusted"))) {
                /* Fixed-signature C declarations are already callable outside unsafe blocks. */
                attrs.trusted = true;
            } else if (cf_str_eq(attribute.text, CF_STR_LIT("ignore_overflow"))) {
                /* Native integer arithmetic already wraps at its result width. */
                attrs.ignore_overflow = true;
            } else if (cf_str_eq(attribute.text, CF_STR_LIT("expand_simple_interpolation"))) {
                /* Interpolation calls still evaluate to the same string argument. */
            } else if (cf_str_eq(attribute.text, CF_STR_LIT("comptime"))) {
                attrs.comptime = true;
            } else if (cf_str_eq(attribute.text, CF_STR_LIT("params"))) {
                attrs.params = true;
            } else if (cf_str_eq(attribute.text, CF_STR_LIT("heap"))) {
                attrs.heap = true;
            } else if (cf_str_eq(attribute.text, CF_STR_LIT("flag"))) {
                attrs.flag = true;
            } else if (cf_str_eq(attribute.text, CF_STR_LIT("_allow_multiple_values"))) {
                attrs.allow_multiple_enum_values = true;
            } else if (cf_str_eq(attribute.text, CF_STR_LIT("json_as_number"))) {
                attrs.json_as_number = true;
            } else if (cf_str_eq(attribute.text, CF_STR_LIT("size"))) {
                if (attrs.layout.size) cf_die(attribute.line, "V: duplicate size attribute");
                expect(p, ':', "':' after size");
                attrs.layout.size = layout_number(token(p), "size", attribute.line);
                if (!attrs.layout.size) cf_die(attribute.line, "V: struct size must be positive");
                v_advance(&p->lex);
            } else if (cf_str_eq(attribute.text, CF_STR_LIT("offset"))) {
                cf_die(attribute.line, "V: offset applies to struct fields");
            } else if (cf_str_eq(attribute.text, CF_STR_LIT("aligned"))) {
                uint32_t alignment = 16;
                if (take(p, ':')) {
                    VToken size = expect(p, V_INTEGER, "an alignment in bytes");
                    alignment = (uint32_t)signed_integer_literal(size, false, VT_INT);
                }
                if (!alignment || alignment > 4096 || (alignment & (alignment - 1)))
                    cf_die(attribute.line, "V: alignment must be a power of two from 1 to 4096");
                if (alignment > attrs.layout.alignment) attrs.layout.alignment = alignment;
            } else if (cf_str_eq(attribute.text, CF_STR_LIT("packed")) || cf_str_eq(attribute.text, CF_STR_LIT("_packed"))) {
                attrs.layout.pack = 1;
            } else if (cf_str_eq(attribute.text, CF_STR_LIT("_pack"))) {
                expect(p, ':', "':' after _pack");
                CfStr size = attribute_string(p);
                static const char *const sizes[] = {"1", "2", "4", "8", "16"};
                unsigned i = 0;
                while (i < sizeof(sizes) / sizeof(*sizes) && !cf_str_eq(size, cf_str_cstr(sizes[i]))) i++;
                if (i == sizeof(sizes) / sizeof(*sizes)) cf_die(attribute.line, "V: _pack requires 1, 2, 4, 8, or 16");
                attrs.layout.pack = (uint8_t)(1u << i);
                attrs.layout.custom_pack = true;
            } else if (cf_str_eq(attribute.text, CF_STR_LIT("typedef"))) {
                attrs.c_typedef = true;
            } else if (cf_str_eq(attribute.text, CF_STR_LIT("deprecated"))) {
                attrs.deprecated.present = true;
                if (take(p, ':')) attrs.deprecated.message = attribute_string(p);
                else if (kind(p) == '(') argument = attribute_arguments(p);
            } else if (cf_str_eq(attribute.text, CF_STR_LIT("deprecated_after"))) {
                attrs.deprecated.deadline = deprecation_date(p, attribute.line);
            } else if (cf_str_eq(attribute.text, CF_STR_LIT("c"))) {
                if (attrs.c_name.len) cf_die(attribute.line, "V: duplicate c attribute");
                expect(p, ':', "':' in c attribute");
                VToken string = expect(p, V_STRING, "a C symbol name");
                CfStr name = cf_str(string.text.ptr + 1, string.text.len - 2);
                if (!c_symbol(name))
                    cf_die(string.line, "V: invalid C symbol name '%.*s'", CF_STR_FMT(name));
                attrs.c_name = name;
            } else if (cf_str_eq(attribute.text, CF_STR_LIT("export"))) {
                if (attrs.export_name.len) cf_die(attribute.line, "V: duplicate export attribute");
                expect(p, ':', "':' in export attribute");
                VToken string = expect(p, V_STRING, "a C symbol name");
                CfStr name = cf_str(string.text.ptr + 1, string.text.len - 2);
                if (!c_symbol(name) || cf_str_eq(name, CF_STR_LIT("main")))
                    cf_die(string.line, "V: invalid or reserved C export name '%.*s'", CF_STR_FMT(name));
                attrs.export_name = name;
            } else if (qualified || cf_str_eq(attribute.text, CF_STR_LIT("attribute")) ||
                       cf_str_eq(attribute.text, CF_STR_LIT("must_use")) ||
                       cf_str_eq(attribute.text, CF_STR_LIT("translated")) ||
                       cf_str_eq(attribute.text, CF_STR_LIT("minify")) ||
                       cf_str_eq(attribute.text, CF_STR_LIT("type")) ||
                       cf_str_eq(attribute.text, CF_STR_LIT("json")) ||
                       cf_str_eq(attribute.text, CF_STR_LIT("name")) ||
                       cf_str_eq(attribute.text, CF_STR_LIT("doc")) ||
                       cf_str_eq(attribute.text, CF_STR_LIT("footer")) ||
                       cf_str_eq(attribute.text, CF_STR_LIT("attrs")) ||
                       cf_str_eq(attribute.text, CF_STR_LIT("table")) ||
                       cf_str_eq(attribute.text, CF_STR_LIT("comment")) ||
                       cf_str_eq(attribute.text, CF_STR_LIT("autostr")) ||
                       cf_str_eq(attribute.text, CF_STR_LIT("callconv")) ||
                       cf_str_eq(attribute.text, CF_STR_LIT("_linker_section")) ||
                       cf_str_eq(attribute.text, CF_STR_LIT("sumtype_to")) ||
                       cf_str_eq(attribute.text, CF_STR_LIT("use_once")) ||
                       (attribute.text.ptr[0] >= 'A' && attribute.text.ptr[0] <= 'Z')) {
                if (take(p, ':')) argument = metadata_argument(p);
                else if (kind(p) == '(') argument = attribute_arguments(p);
            } else {
                cf_die(attribute.line, "V: unsupported attribute '%.*s'", CF_STR_FMT(attribute.text));
            }
            add_metadata(p, &attrs.metadata, attribute, argument);
        } while (take(p, ';') && kind(p) != ']');
        expect(p, ']', "']' after attribute");
    }
    if (attrs.inline_hint && attrs.no_inline) cf_die(line(p), "V: conflicting inlining attributes");
    return attrs;
}

static void check_export(VParser *p, CfStr name, VToken function, const VFunction *signature,
                         uint8_t count, VType result, int replaced) {
    if (signature->receiver || (!signature->owner.len && cf_str_eq(function.text, CF_STR_LIT("main"))))
        cf_die(function.line, "V: C exports require a function other than main");
    for (uint32_t i = 0; i < g_cf.core_count; i++)
        if ((int)i != replaced && !g_cf.cores[i].is_static && cf_str_eq(name, cf_str_cstr(g_cf.cores[i].name)))
            cf_die(function.line, "V: duplicate C export '%.*s'", CF_STR_FMT(name));
    if (!c_abi_type(result))
        cf_die(function.line, "V: unsupported C export result type '%s'", type_name(result));
    for (uint8_t i = 0; i < count; i++)
        /* Mutable parameters cross the C ABI as pointers (see the core
         * signature built below), so record mut params are supported.
         * Small by-value records expand to eightbyte chunks likewise. */
        if (!parameter_bit(signature->mutable_params, i) && !c_abi_type(signature->params[i]) &&
            !foreign_record_expandable(p, signature->params[i]))
            cf_die(function.line, "V: unsupported C export parameter type '%s'", type_name(signature->params[i]));
}

static void check_mutable_parameter(VType type, bool bound, int at) {
    if (uses_mutable_cell(type) && !bound && !alias_type(type) && !c_pointer(type))
        cf_die(at, "V: mutable parameters require a struct, array, map, pointer, alias, or type parameter");
}

static bool operator_method_name(int kind) {
    return arithmetic_method_name(kind) || kind == V_EQ || kind == '<';
}

static VToken index_method_name(VParser *p) {
    VToken name = expect(p, '[', "'[' in index operator");
    expect(p, ']', "']' in index operator");
    name.text = take(p, '=') ? CF_STR_LIT("[]=") : CF_STR_LIT("[]");
    return name;
}

static CfStr static_method_owner(VParser *p, bool has_receiver, VToken *name) {
    if (has_receiver || !take(p, '.')) return (CfStr){0};
    VToken owner = *name;
    if (!declared_type(current_module(p), owner.text))
        cf_die(owner.line, "V: unknown local type '%.*s' for static method", CF_STR_FMT(owner.text));
    *name = expect_member_name(p, "a static method name");
    return owner.text;
}

static void index_function(uint32_t id) {
    uint32_t bucket = cf_str_hash(functions[id].name) % MAX_CORES;
    function_next[id] = function_heads[bucket];
    function_heads[bucket] = (uint16_t)(id + 1);
}

/* A manual destructor can free the receiver itself or just its children.
 * Only the former needs separate storage for a stack value. */
static bool releases_receiver(VLexer lex, CfStr receiver) {
    unsigned depth = 0;
    do {
        if (lex.token.kind == '{') depth++;
        if (lex.token.kind == '}') depth--;
        if (lex.token.kind == V_FN) {
            while (lex.token.kind && lex.token.kind != '{' && lex.token.kind != '}') v_advance(&lex);
            if (lex.token.kind == '{') skip_block(&lex);
            continue;
        }
        if (lex.token.kind == V_NAME && cf_str_eq(lex.token.text, CF_STR_LIT("free"))) {
            VLexer arg = lex;
            v_advance(&arg);
            if (arg.token.kind == '(') {
                v_advance(&arg);
                bool cast = cf_str_eq(arg.token.text, CF_STR_LIT("voidptr"));
                if (cast) {
                    v_advance(&arg);
                    if (arg.token.kind != '(') return false;
                    v_advance(&arg);
                }
                if (cf_str_eq(arg.token.text, receiver)) {
                    v_advance(&arg);
                    if (cast && arg.token.kind != ')') return false;
                    if (cast) v_advance(&arg);
                    if (arg.token.kind == ')') return true;
                }
            }
        }
        v_advance(&lex);
    } while (depth && lex.token.kind);
    return false;
}

static bool follows_prototype(VParser *p) {
    if (!kind(p)) return true;
    if (!p->lex.newline_before) return false;
    switch (kind(p)) {
    case V_FN: case V_PUB: case '@': case V_STRUCT: case V_UNION:
    case V_ENUM: case V_INTERFACE: case V_CONST:
        return true;
    default:
        return kind(p) == V_NAME && cf_str_eq(token(p).text, CF_STR_LIT("type"));
    }
}

static uint16_t register_function(VParser *p, bool public, VAttributes attrs, uint16_t generic) {
    CfStr export_name = attrs.export_name;
    expect(p, V_FN, "a function declaration");
    VFunction function = {.file = p->file, .public = public, .direct_array_access = attrs.direct_array_access,
                          .bindings = p->bindings, .generic = generic,
                          .unsafe_call = attrs.unsafe_call, .deprecated = attrs.deprecated};
    CfStr names[MAX_CALL_ARGS + 1] = {0};
    uint8_t count = 0;
    uint16_t module = current_module(p);
    if (take(p, '(')) {
        bool shared = shared_modifier(p);
        if (shared) {
            v_advance(&p->lex);
            set_parameter_bit(&function.shared_params, 0);
        }
        bool mutable = shared || take(p, V_MUT);
        names[1] = expect(p, V_NAME, "a method receiver name").text;
        function.borrow_receiver = take(p, '&');
        if (function.borrow_receiver) set_parameter_bit(&function.reference_params, 0);
        bool foreign = function.borrow_receiver && kind(p) == V_NAME && peek(p) == '.' &&
                       cf_str_eq(token(p).text, CF_STR_LIT("C"));
        function.receiver = foreign ? parse_pointer_target(p, 1) : parse_type(p);
        bool scalar_alias = alias_type(function.receiver) && uses_mutable_cell(function.receiver);
        if (function.borrow_receiver && !foreign && !scalar_alias && !record_type(function.receiver) && !array_type(function.receiver))
            cf_die(line(p), "V: a borrowed receiver must be a struct, array or named scalar");
        if (!foreign && method_module(function.receiver) != module && method_module(function.receiver) != V_C_NAMESPACE &&
            !(module == V_BUILTIN_NAMESPACE && vlib_scalar_receiver(function.receiver)))
            cf_die(line(p), "V: method receiver must be a local type");
        if (mutable) {
            if (uses_mutable_cell(function.receiver) && !alias_type(function.receiver))
                cf_die(line(p), "V: a mutable receiver must be a struct, array or named scalar");
            set_parameter_bit(&function.mutable_params, 0);
        }
        function.params[count++] = function.borrow_receiver && (record_type(function.receiver) || scalar_alias)
            ? typed_pointer_tag(function.receiver, 1, line(p)) : function.receiver;
        expect(p, ')', "')' after method receiver");
    }
    VToken name = token(p);
    const char *name_start = name.text.ptr;
    bool operator = function.receiver && operator_method_name(name.kind);
    if (function.receiver && name.kind == '[') name = index_method_name(p);
    else if (operator) name = read_infix(&p->lex);
    else if (function.receiver) name = expect_member_name(p, "a method name");
    else name = expect_member_name(p, "a function or method name");
    function.owner = static_method_owner(p, function.receiver != VT_VOID, &name);
    int replaced = generic ? -1 : find_qualified_function(p, module, name.text, function.receiver, function.owner);
    if (name.text.len >= CF_IDENT_SIZE || (replaced < 0 && g_cf.core_count == MAX_CORES))
        cf_die(name.line, "V: function or name limit exceeded");
    if (replaced >= 0 && !v_source_override(p->program->files[functions[replaced].file].path,
                                            p->program->files[p->file].path))
        cf_die(name.line, "V: duplicate function '%.*s'", CF_STR_FMT(name.text));
    if (generic && take(p, '[')) type_parameter_names(p);
    bool unnamed = false;
    expect(p, '(', "'(' in function signature");
    if (kind(p) != ')') {
        do {
            if (kind(p) == V_NAME && peek(p) == ')') {
                if (count == MAX_CALL_ARGS) cf_die(line(p), "V: too many parameters");
                function.params[count++] = parse_type(p);
                unnamed = true;
                continue;
            }
            uint8_t first = count;
            bool shared = shared_modifier(p);
            if (shared) v_advance(&p->lex);
            bool mutable = shared || take(p, V_MUT);
            do {
                if (count == MAX_CALL_ARGS) cf_die(line(p), "V: too many parameters");
                names[++count] = expect_member_name(p, "a parameter name").text;
            } while (take(p, ','));
            bool reference = kind(p) == '&' || kind(p) == V_AND;
            VType type = parse_parameter_type(p, mutable && !shared, &function.variadic);
            if (shared && function.variadic) cf_die(name.line, "V: variadic parameters cannot be shared");
            if (function.variadic && count != first + 1)
                cf_die(line(p), "V: a variadic parameter must have one name");
            for (uint8_t i = first; i < count; i++) {
                function.params[i] = type;
                if (reference) set_parameter_bit(&function.reference_params, i);
                if (shared) set_parameter_bit(&function.shared_params, i);
                if (mutable) set_parameter_bit(&function.mutable_params, i);
            }
        } while (more_parameters(p));
    }
    expect(p, ')', "')' in function signature");
    VType result = follows_prototype(p) ? VT_VOID : parse_return_type(p);
    bool sized_receiver = vlib_string_receiver(function.receiver, module);
    bool sized_result = sized_receiver && underlying(result) == VT_STRING;
    uint8_t num_params = native_parameter_count(result, count + sized_receiver + sized_result, name.line);
    if (attrs.conditional && result != VT_VOID)
        cf_die(name.line, "V: conditional functions cannot return values");
    if (name.kind == '[') {
        bool setter = name.text.len == 3;
        if (count != (setter ? 3 : 2) || function.variadic || (result == VT_VOID) != setter ||
            (setter && !parameter_bit(function.mutable_params, 0)) ||
            parameter_bit(function.mutable_params, 1) || parameter_bit(function.mutable_params, 2))
            cf_die(name.line, "V: invalid index operator signature");
    }
    if (operator && (count != 2 || function.variadic || result == VT_VOID))
        cf_die(name.line, "V: a binary operator method requires one argument and a return value");
    if (operator && (name.kind == V_EQ || name.kind == '<') &&
        (result != VT_BOOL || function.params[1] != function.params[0] ||
         has_mutable_parameters(function.mutable_params) ||
         (function.borrow_receiver && !pointer_type(function.params[0]))))
        cf_die(name.line, "V: a comparison method requires two operands of the same type and returns bool");
    bool free_function = !function.receiver && !function.owner.len;
    bool is_main = module == 0 && free_function && cf_str_eq(name.text, CF_STR_LIT("main"));
    /* Bodyless prototypes introduce no callable implementation. */
    if (!generic && !is_main && !export_name.len && replaced < 0 && follows_prototype(p))
        return UINT16_MAX;
    if (unnamed) cf_die(name.line, "V: a function definition requires parameter names");
    if (is_main && (count || result != VT_VOID)) cf_die(name.line, "V: main must have no parameters or return type");
    if (export_name.len) check_export(p, export_name, name, &function, count, result, replaced);
    uint32_t id = replaced < 0 ? g_cf.core_count++ : (uint32_t)replaced;
    IPCore *core = &g_cf.cores[id];
    cf_reset_core(core);
    core->inline_hint = attrs.inline_hint;
    core->no_inline = attrs.no_inline;
    core->no_profile = attrs.no_profile;
    /* Standalone module objects need link-visible V names. Keep the V ABI:
     * only an explicit export requests C argument and result conversion. */
    CfStr module_name = p->program->modules[module].name;
    bool module_api = cli_object && !module && public && !generic && !is_main &&
                      module_name.len && !cf_str_eq(module_name, CF_STR_LIT("main"));
    if (export_name.len) cf_str_terminate(core->name, export_name);
    else if (module_api) {
        CfStr owner = function.receiver ? cf_str_cstr(type_name(function.receiver)) : function.owner;
        int n = snprintf(core->name, sizeof(core->name), "%.*s__%.*s%s%.*s",
                         CF_STR_FMT(module_name), (int)owner.len, owner.len ? owner.ptr : "",
                         owner.len ? "__" : "", CF_STR_FMT(name.text));
        if (n < 0 || (size_t)n >= sizeof(core->name)) cf_die(name.line, "V: module symbol too long");
        for (uint32_t i = 0; i < id; i++)
            if (!g_cf.cores[i].is_static && !strcmp(g_cf.cores[i].name, core->name))
                cf_die(name.line, "V: duplicate module symbol '%s'", core->name);
    } else if (module == 0 && free_function && !generic) cf_str_terminate(core->name, name.text);
    else snprintf(core->name, sizeof(core->name), ".Lcf_v_%u_%u", module, id);
    core->is_static = !is_main && !export_name.len && !module_api;
    core->py_export = export_name.len != 0;
    uint8_t hidden = indirect_result(result);
    bool owns = owns_array_result(result);
    core->ret_type = is_main || export_name.len ? c_scalar_abi_type(is_main ? VT_INT : result)
                                                : abi_type(hidden ? VT_VOID : result);
    /* By-value record parameters of exports cross as eightbyte chunks
     * (reconstructed in lower_function); count them expanded. */
    uint8_t expanded_params = 0;
    if (export_name.len) {
        for (uint8_t i = 0; i < count; i++) {
            if (parameter_bit(function.mutable_params, i)) continue;
            if (!foreign_record_expandable(p, function.params[i])) continue;
            if (sized_receiver || sized_result || owns)
                cf_die(name.line, "V: by-value struct export parameters with sized or owned results are unsupported");
            unsigned chunks = (record_of(function.params[i])->size + 7) / 8;
            if (num_params + chunks - 1 > MAX_CALL_ARGS) cf_die(name.line, "V: too many export parameters after struct expansion");
            num_params += (uint8_t)(chunks - 1);
            expanded_params++;
        }
    }
    core->num_params = num_params;
    core->param_offset = cf_reserve_param_types(core->num_params);
    if (hidden) g_cf.param_types[core->param_offset] = abi_type(result);
    uint8_t param_out = 0;
    for (uint8_t i = 0; i < count; i++) {
        VType type = function.params[i];
        bool mut = parameter_bit(function.mutable_params, i);
        if (mut && uses_mutable_cell(type)) type = VT_POINTER;
        if (export_name.len && !mut && foreign_record_expandable(p, function.params[i])) {
            unsigned chunks = (record_of(function.params[i])->size + 7) / 8;
            for (unsigned chunk = 0; chunk < chunks; chunk++)
                g_cf.param_types[core->param_offset + hidden + param_out++] = c_scalar_abi_type(VT_I64);
        } else g_cf.param_types[core->param_offset + hidden + param_out++] = export_name.len ? c_scalar_abi_type(type) : abi_type(type);
    }
    uint32_t extra = core->param_offset + hidden + param_out;
    if (sized_receiver) g_cf.param_types[extra++] = abi_type(VT_INT);
    if (sized_result) g_cf.param_types[extra++] = abi_type(VT_POINTER);
    if (owns) g_cf.param_types[extra] = abi_type(VT_POINTER);
    if (expanded_params) {
        CfStr expanded_names[MAX_CALL_ARGS + 1] = {0};
        unsigned n = 0;
        expanded_names[n++] = names[0];
        for (uint8_t i = 0; i < count; i++) {
            unsigned reps = 1;
            if (!parameter_bit(function.mutable_params, i) && foreign_record_expandable(p, function.params[i]))
                reps = (record_of(function.params[i])->size + 7) / 8;
            for (unsigned r = 0; r < reps; r++) expanded_names[n++] = names[i + 1];
        }
        core->body_param_offset = cf_save_body_params(expanded_names + (hidden ? 0 : 1), core->num_params);
    } else core->body_param_offset = cf_save_body_params(names + (hidden ? 0 : 1), core->num_params);
    if (is_main) g_cf.main_core_id = (int32_t)id;
    if (kind(p) != '{') cf_die(line(p), "V: expected a function body");
    function.name = name.text;
    function.name_line = (uint32_t)name.line + p->lex.line_delta;
    const char *line_start = name_start;
    const char *start = p->program->files[p->file].declarations.token.text.ptr;
    while (line_start > start && line_start[-1] != '\n') line_start--;
    /* Method metadata uses a one-based line and a zero-based byte column. */
    function.name_column = (uint32_t)(name_start - line_start);
    function.attributes = attrs.metadata;
    function.body = p->lex;
    if (function.receiver && record_type(function.receiver) && cf_str_eq(name.text, CF_STR_LIT("free")))
        function.releases_receiver = releases_receiver(p->lex, names[1]);
    function.result = result;
    function.param_count = count;
    function.inactive = attrs.inactive;
    function.noreturn = attrs.noreturn;
    function.markused = attrs.markused || attrs.constructor;
    function.constructor = attrs.constructor;
    functions[id] = function;
    if (replaced < 0 && !generic) index_function(id);
    skip_declared_body(p);
    return (uint16_t)id;
}

static bool builtin_c_condition(void *context, VLexer condition);

static int register_builtin_declaration(VParser *p, int file, VLexer declaration, bool foreign) {
    VLexer saved = p->lex;
    uint16_t saved_file = p->file, saved_bindings = p->bindings;
    const char *saved_path = g_cf.diagnostic_file;
    g_cf.diagnostic_file = p->program->files[file].path;
    p->lex = declaration;
    p->file = (uint16_t)file;
    p->bindings = 0;
    v_bind_builtin_imports(p->program, p->file, builtin_c_condition, p);
    VAttributes attrs = declaration_attributes(p);
    bool public = take(p, V_PUB);
    if (attrs.nosuspend && !foreign) cf_die(line(p), "V: nosuspend is currently supported on C declarations");
    int function = -1;
    if (foreign) register_foreign(p, true, attrs.noreturn, attrs.c_name);
    else if (kind(p) == V_STRUCT)
        register_record(p, public, attrs.params, attrs.noinit, attrs.heap, attrs.layout, attrs.metadata);
    else if (take(p, V_ENUM)) {
        bool declaring = p->declaring_records;
        p->declaring_records = true;
        register_enum(p, public, attrs.flag, attrs.allow_multiple_enum_values, declaration);
        p->declaring_records = declaring;
    }
    else function = register_function(p, public, attrs, 0);
    p->lex = saved;
    p->file = saved_file;
    p->bindings = saved_bindings;
    g_cf.diagnostic_file = saved_path;
    return function;
}

static int register_vlib_function(VParser *p, VType receiver, VToken name) {
    int function = find_function(p, V_BUILTIN_NAMESPACE, name.text, receiver);
    bool local = current_module(p) == V_BUILTIN_NAMESPACE;
    if (function >= 0) return local || functions[function].public ? function : -1;
    VLexer declaration;
    CfStr receiver_name = receiver ? cf_str_cstr(receiver == VT_USIZE ? "u64" : type_name(receiver)) : (CfStr){0};
    int file = v_find_builtin_function(p->program, name.text, receiver_name, local, &declaration);
    return file < 0 ? -1 : register_builtin_declaration(p, file, declaration, false);
}

static VRecord *register_vlib_record(VParser *p, VToken name) {
    VLexer declaration;
    int file = v_find_builtin_record(p->program, name.text, current_module(p) == V_BUILTIN_NAMESPACE, &declaration);
    if (file < 0) return NULL;
    register_builtin_declaration(p, file, declaration, false);
    return find_record(V_BUILTIN_NAMESPACE, name.text);
}

static VType register_vlib_enum(VParser *p, VToken name) {
    VLexer declaration;
    bool local = current_module(p) == V_BUILTIN_NAMESPACE;
    int file = v_find_builtin_enum(p->program, name.text, local, &declaration);
    if (file < 0) return VT_VOID;
    register_builtin_declaration(p, file, declaration, false);
    return find_alias(V_BUILTIN_NAMESPACE, name.text);
}

static bool builtin_c_condition(void *context, VLexer condition) {
    VParser *p = context;
    VLexer after = p->lex;
    p->lex = condition;
    bool selected = comptime_condition(p, 1);
    p->lex = after;
    return selected;
}

static VForeign *register_vlib_foreign(VParser *p, VToken symbol) {
    VLexer declaration;
    int file = v_find_builtin_c_function(p->program, symbol.text, builtin_c_condition, p, &declaration);
    if (file < 0 && current_module(p) == V_BUILTIN_NAMESPACE)
        file = v_find_local_builtin_c_function(p->program, symbol.text, builtin_c_condition, p, &declaration);
    if (file < 0) return NULL;
    register_builtin_declaration(p, file, declaration, true);
    return find_foreign(symbol.text);
}

static const VConstant *register_vlib_constant(VParser *p, VToken name, bool local) {
    VLexer declaration;
    int file = v_find_builtin_constant(p->program, name.text, local, &declaration);
    if (file < 0) return NULL;
    VLexer after = p->lex;
    uint16_t caller = p->file, bindings = p->bindings;
    const char *path = g_cf.diagnostic_file;
    VType integer = p->expected_integer;
    p->file = (uint16_t)file;
    p->lex = declaration;
    p->bindings = 0;
    p->expected_integer = VT_VOID;
    g_cf.diagnostic_file = p->program->files[file].path;
    v_bind_builtin_imports(p->program, p->file, builtin_c_condition, p);
    VAttributes attrs = declaration_attributes(p);
    bool public = take(p, V_PUB);
    expect(p, V_CONST, "a builtin constant declaration");
    size_t index = constants.count;
    p->declaring_records = true;
    register_constant(p, public, attrs.markused);
    p->declaring_records = false;
    resolve_constant(p, &constants.data[index]);
    const VConstant *value = &constants.data[index];
    if (runtime_constant(value))
        cf_die(declaration.token.line, "V: builtin constant '%.*s' requires a runtime initializer", CF_STR_FMT(name.text));
    p->lex = after;
    p->file = caller;
    p->bindings = bindings;
    p->expected_integer = integer;
    g_cf.diagnostic_file = path;
    return value;
}

static int parameter_index(const VTypeParams *params, CfStr name) {
    for (uint8_t i = 0; i < params->count; i++)
        if (cf_str_eq(params->names[i], name)) return i;
    return -1;
}

static void read_generic_receiver(VParser *p, VGenericFunction *generic) {
    if (shared_modifier(p)) v_advance(&p->lex);
    else take(p, V_MUT);
    expect(p, V_NAME, "a method receiver name");
    bool reference = take(p, '&');
    if (kind(p) == '[' || (kind(p) == V_NAME && cf_str_eq(token(p).text, CF_STR_LIT("map")) && peek(p) == '[')) {
        generic->collection_receiver = parse_type(p);
        if (method_module(generic->collection_receiver) != generic->module)
            cf_die(line(p), "V: method receiver must be a local type");
        expect(p, ')', "')' after method receiver");
        return;
    }
    generic->receiver = expect(p, V_NAME, "a method receiver type").text;
    if (cf_str_eq(generic->receiver, CF_STR_LIT("C")) && take(p, '.')) {
        VToken name = expect(p, V_NAME, "a C receiver type");
        generic->receiver.len = (size_t)(name.text.ptr + name.text.len - generic->receiver.ptr);
        if (reference) generic->exact_receiver = pointer_tag(name, 1, true, VT_VOID);
    }
    if (take(p, '[')) {
        int record = find_generic_record(generic->module, generic->receiver);
        const VTypeParams *params = record < 0 ? NULL : &generic_records.data[record].type_params;
        unsigned bracket_depth = 1, slot = 0;
        bool first_token = true, array = false, map = false;
        while (bracket_depth && kind(p)) {
            VToken arg = token(p);
            /* A repeated receiver parameter shadows an unrelated module type. */
            bool declared = params && slot < params->count && cf_str_eq(params->names[slot], arg.text);
            if (first_token) {
                array = arg.kind == '[' && peek(p) == ']';
                map = arg.kind == V_NAME && cf_str_eq(arg.text, CF_STR_LIT("map")) && peek(p) == '[';
            }
            if (((bracket_depth == 1 && (first_token || array || map)) || (bracket_depth == 2 && map)) &&
                arg.kind == V_NAME && isupper((unsigned char)arg.text.ptr[0]) &&
                (peek(p) == ',' || peek(p) == ']') &&
                (declared || (!builtin_type(arg) && !find_alias(V_BUILTIN_NAMESPACE, arg.text) &&
                    !find_alias(generic->module, arg.text) && !find_record(generic->module, arg.text) &&
                    find_generic_record(generic->module, arg.text) < 0 &&
                    v_find_import(&p->program->files[p->file], arg.text, true) < 0)) &&
                parameter_index(&generic->type_params, arg.text) < 0) {
                if (slot >= V_MAX_TYPE_PARAMS || generic->type_params.count == V_MAX_TYPE_PARAMS)
                    cf_die(arg.line, "V: too many generic receiver parameters");
                generic->component[generic->type_params.count] = array ? V_ARRAY_ITEM :
                    map ? (bracket_depth == 2 ? V_MAP_KEY : V_MAP_VALUE) : V_DIRECT_ARG;
                generic->receiver_slots[generic->type_params.count] = (uint8_t)slot;
                generic->type_params.names[generic->type_params.count++] = arg.text;
            }
            first_token = bracket_depth == 1 && arg.kind == ',';
            if (first_token) slot++;
            if (arg.kind == '[') bracket_depth++;
            if (arg.kind == ']') bracket_depth--;
            v_advance(&p->lex);
        }
        if (bracket_depth) cf_die(line(p), "V: unterminated generic receiver type");
    }
    generic->receiver_params = generic->type_params.count;
    expect(p, ')', "')' after method receiver");
}

static void skip_function_body(VParser *p) {
    const char *start = token(p).text.ptr;
    while (kind(p) && kind(p) != '{' && kind(p) != '}') {
        if (token(p).text.ptr != start && follows_prototype(p))
            return;
        int group = kind(p);
        if (group == '(' || group == '[') {
            if (!v_skip_group(&p->lex, group)) cf_die(line(p), "V: unterminated function signature");
        } else {
            v_advance(&p->lex);
        }
    }
    if (kind(p) != '{') cf_die(line(p), "V: expected a function body");
    skip_declared_body(p);
}

static bool register_generic_function(VParser *p, bool public, VAttributes attrs) {
    VGenericFunction generic = {.declaration = p->lex, .attrs = attrs, .file = p->file,
                                .module = current_module(p), .public = public};
    expect(p, V_FN, "a function declaration");
    bool has_receiver = take(p, '(');
    if (has_receiver) read_generic_receiver(p, &generic);
    VToken name = token(p);
    if (has_receiver && name.kind == '[') name = index_method_name(p);
    else if (has_receiver && operator_method_name(name.kind)) name = read_infix(&p->lex);
    else if (has_receiver) name = expect_member_name(p, "a method name");
    else name = expect_member_name(p, "a function or method name");
    generic.owner = static_method_owner(p, has_receiver, &name);
    generic.name = name.text;
    if (take(p, '[')) {
        VTypeParams explicit = type_parameter_names(p);
        for (uint8_t i = 0; i < explicit.count; i++) {
            CfStr param = explicit.names[i];
            int index = parameter_index(&generic.type_params, param);
            if (index < 0) {
                if (generic.type_params.count == V_MAX_TYPE_PARAMS) cf_die(name.line, "V: too many generic parameters");
                index = generic.type_params.count++;
                generic.type_params.names[index] = param;
            }
            generic.explicit_slots[generic.explicit_count++] = index;
            generic.type_params.constraints[index] = explicit.constraints[i];
        }
    }
    if (!generic.type_params.count) {
        p->lex = generic.declaration;
        return false;
    }
    if (has_receiver && !generic.receiver_params && !generic.collection_receiver) {
        VLexer saved = p->lex;
        p->lex = generic.declaration;
        v_advance(&p->lex);
        v_advance(&p->lex);
        if (shared_modifier(p)) v_advance(&p->lex);
        else take(p, V_MUT);
        v_advance(&p->lex);
        take(p, '&');
        if (peek(p) == '[') generic.exact_receiver = parse_type(p);
        p->lex = saved;
    }
    generic.parameters = p->lex;
    if (attrs.export_name.len || (!has_receiver && !generic.owner.len &&
        (cf_str_eq(name.text, CF_STR_LIT("main")) || cf_str_eq(name.text, CF_STR_LIT("init")))))
        cf_die(name.line, "V: entry points and C exports cannot be generic");
    size_t i = 0;
    for (; i < generic_functions.count; i++) {
        const VGenericFunction *other = &generic_functions.data[i];
        if (other->module == generic.module && cf_str_eq(other->name, generic.name) &&
            other->collection_receiver == generic.collection_receiver && other->exact_receiver == generic.exact_receiver &&
            !memcmp(other->component, generic.component, sizeof(generic.component)) &&
            cf_str_eq(other->receiver, generic.receiver) && cf_str_eq(other->owner, generic.owner)) {
            if (!v_source_override(p->program->files[other->file].path, p->program->files[p->file].path))
                cf_die(name.line, "V: duplicate generic function '%.*s'", CF_STR_FMT(generic.name));
            break;
        }
    }
    if (i == generic_functions.count) {
        if (generic_functions.count == UINT16_MAX) cf_die(name.line, "V: too many generic functions");
        V_RESERVE(generic_functions, i + 1, name.line, "V: cannot allocate generic functions");
        generic_functions.count++;
    }
    generic_functions.data[i] = generic;
    skip_function_body(p);
    return true;
}

static VNumericOperand inference_expression(VParser *p, VLexer *argument, int min_prec, unsigned depth);
static VType inference_call_result(VParser *p, uint16_t module, VToken name, VType receiver,
                                   VLexer arguments, unsigned depth);

static VType inference_named_literal(VParser *p, uint16_t module, VToken name, VLexer *argument) {
    VType type = named_type(p, module, name);
    if (!type || !v_skip_group(argument, '{')) return VT_VOID;
    return path_value_type(p, type, argument, true);
}

static VType inference_constant_operand(VParser *p, const VConstant *value, VLexer *argument,
                                       VNumericOperand *operand) {
    if (value->aliased_constant) value = &constants.data[value->aliased_constant - 1];
    VType type = value->type;
    bool untyped_integer = type == VT_INT && value->untyped_integer;
    bool untyped = value->untyped_float || untyped_integer;
    int64_t integer = untyped_integer ? value->value.integer : 0;
    const char *suffix = argument->token.text.ptr;
    type = path_value_type(p, type, argument, true);
    if (untyped && suffix == argument->token.text.ptr) {
        operand->constant = true;
        operand->integer = integer;
    }
    return type;
}

static VType inference_array_call(VParser *p, VType type, VToken member, VLexer args, unsigned depth) {
    VType result = VT_VOID;
    if (cf_str_eq(member.text, CF_STR_LIT("map"))) {
        CfStr it = CF_STR_LIT("it");
        VType element = array_of(type).element;
        VInferenceNames binding = {&it, &element, 1};
        const VInferenceNames *outer = p->inference_names;
        p->inference_names = &binding;
        v_advance(&args);
        VType mapped = inference_expression(p, &args, 1, depth + 1).type;
        p->inference_names = outer;
        if (!mapped || args.token.kind != ')') return VT_VOID;
        if (callback_type(mapped)) return VT_VOID;
        return mapped ? array_tag(mapped, array_of(type).length, member.line) : VT_VOID;
    }
    if (cf_str_eq(member.text, CF_STR_LIT("wait")) && thread_type(array_of(type).element)) {
        VType payload = thread_result(array_of(type).element);
        if (payload) result = array_tag(payload, 0, member.line);
    } else if (cf_str_eq(member.text, CF_STR_LIT("filter")))
        result = array_tag(array_of(type).element, 0, member.line);
    else if (cf_str_eq(member.text, CF_STR_LIT("first")) ||
             cf_str_eq(member.text, CF_STR_LIT("last")) ||
             (!array_of(type).length && (cf_str_eq(member.text, CF_STR_LIT("pop")) ||
                                         cf_str_eq(member.text, CF_STR_LIT("pop_left")))))
        result = array_of(type).element;
    else if (cf_str_eq(member.text, CF_STR_LIT("sorted")) ||
             cf_str_eq(member.text, CF_STR_LIT("sorted_with_compare")))
        result = array_of(type).length ? array_tag(array_of(type).element, 0, member.line) : type;
    else if (cf_str_eq(member.text, CF_STR_LIT("clone")) ||
             cf_str_eq(member.text, CF_STR_LIT("reverse")) ||
             (!array_of(type).length && cf_str_eq(member.text, CF_STR_LIT("repeat"))))
        result = type;
    else if (cf_str_eq(member.text, CF_STR_LIT("count")) ||
             cf_str_eq(member.text, CF_STR_LIT("index")) ||
             cf_str_eq(member.text, CF_STR_LIT("last_index")))
        result = VT_INT;
    else if (cf_str_eq(member.text, CF_STR_LIT("any")) ||
             cf_str_eq(member.text, CF_STR_LIT("all")) ||
             cf_str_eq(member.text, CF_STR_LIT("contains")) ||
             cf_str_eq(member.text, CF_STR_LIT("equals")))
        result = VT_BOOL;
    return result;
}

static VType inference_scalar_method(VParser *p, VType type, VToken member) {
    if (underlying(type) == VT_STRING) {
        VStringSearch search = string_search_method(member.text);
        if (search == V_STRING_PREFIX || search == V_STRING_SUFFIX || search == V_STRING_CONTAINS ||
            search == V_STRING_CONTAINS_BYTE) return VT_BOOL;
        if (cf_str_eq(member.text, CF_STR_LIT("count"))) return VT_INT;
        if (string_trim_method(member.text) || cf_str_eq(member.text, CF_STR_LIT("replace_once")) ||
            cf_str_eq(member.text, CF_STR_LIT("replace")) || cf_str_eq(member.text, CF_STR_LIT("all_before")) ||
            cf_str_eq(member.text, CF_STR_LIT("all_before_last")) || cf_str_eq(member.text, CF_STR_LIT("all_after")) ||
            cf_str_eq(member.text, CF_STR_LIT("all_after_first")) || cf_str_eq(member.text, CF_STR_LIT("all_after_last")))
            return VT_STRING;
    }
    if (enum_type(type) && cf_str_eq(member.text, CF_STR_LIT("str"))) return VT_STRING;
    if (underlying(type) == VT_ERROR) {
        if (cf_str_eq(member.text, CF_STR_LIT("msg"))) return VT_STRING;
        if (cf_str_eq(member.text, CF_STR_LIT("code"))) return VT_INT;
    }
    if (!vlib_scalar_receiver(underlying(type))) return VT_VOID;
    int id = register_vlib_function(p, underlying(type), member);
    return id < 0 ? VT_VOID : functions[id].result;
}

static VType inference_call_path(VParser *p, VType type, VLexer *argument, unsigned depth) {
    while (type) {
        if (argument->token.kind == '!' && result_type(type)) {
            type = result_payload_type(type);
            v_advance(argument);
        } else if (argument->token.kind == '?' && option_type(type)) {
            type = record_of(type)->fields[0].type;
            v_advance(argument);
        }
        type = path_value_type(p, type, argument, true);
        if (!type || argument->token.kind != '.') break;
        VLexer args = *argument;
        v_advance(&args);
        VToken member = args.token;
        v_advance(&args);
        VType receiver = method_receiver_type(type);
        int module = method_module(receiver);
        if (module >= 0 && type_application_followed_by(args, '(')) {
            VLexer saved = p->lex;
            p->lex = args;
            int id = specialize_function(p, module, member, receiver, true);
            args = p->lex;
            p->lex = saved;
            if (id < 0 || !v_skip_group(&args, '(')) return VT_VOID;
            *argument = args;
            type = functions[id].result;
            continue;
        }
        if (args.token.kind != '(') break;
        VType next = module < 0 ? VT_VOID :
            inference_call_result(p, (uint16_t)module, member, receiver, args, depth + 1);
        if (!next) next = inference_scalar_method(p, type, member);
        if (!next && array_type(type)) next = inference_array_call(p, type, member, args, depth);
        type = next;
        *argument = args;
        if (!v_skip_group(argument, '(')) return VT_VOID;
    }
    return type;
}

static VType inference_named_operand(VParser *p, VToken name, VLexer *argument, unsigned depth,
                                     VNumericOperand *operand) {
    VType type = p->comptime_frame ? comptime_local_value(p, name.text).type : VT_VOID;
    if (p->inference_names) {
        for (unsigned i = 0; i < p->inference_names->count; i++) {
            if (cf_str_eq(p->inference_names->names[i], name.text)) {
                type = p->inference_names->types[i];
                break;
            }
        }
    }
    if (!type) type = local_or_global_type(p, name);
    if (!type && argument->token.kind != '.') {
        const VComptimeField *binding = find_comptime_binding(p, name.text);
        if (binding) type = record_tag(binding_record_type(p, binding, name.line));
    }
    if (p->narrowing && sum_type(method_receiver_type(type))) {
        int local = find_local(p, name.text);
        VType narrowed = local < 0 ? VT_VOID : narrowed_local_type(p->narrowing, local);
        if (narrowed) type = narrowed;
    }
    const VFile *scope = &p->program->files[p->file];
    if (!type) {
        const VConstant *value = current_module_constant(p, name.text, argument);
        if (value) return inference_constant_operand(p, value, argument, operand);
    }
    int imported = v_find_import(scope, name.text, true);
    if (!type && argument->token.kind != '(' &&
        (argument->token.kind != '.' || v_find_import(scope, name.text, false) < 0)) {
        const VConstant *value = unqualified_constant(p, name, imported);
        if (value) type = inference_constant_operand(p, value, argument, operand);
    } else if (type) {
        VType receiver = method_receiver_type(type);
        if (record_type(receiver) && argument->token.kind == '.') {
            VLexer after = *argument;
            v_advance(&after);
            VToken member = after.token;
            v_advance(&after);
            VField field;
            bool selected = member.kind == V_NAME && select_field(record_of(receiver), member, &field);
            if (!selected && type_application_followed_by(after, '('))
                return inference_call_path(p, type, argument, depth);
            if (selected && p->narrowing && option_type(field.type)) {
                int local = find_local(p, name.text);
                const VNarrowing *fact = local < 0 ? NULL :
                    find_local_narrowing(p->narrowing, local, field.offset, false);
                if (fact && !fact->member_only) {
                    *argument = after;
                    return path_value_type(p, record_of(field.type)->fields[0].type, argument, true);
                }
            }
            if (selected && p->narrowing && sum_type(field.type)) {
                int local = find_local(p, name.text);
                const VNarrowing *fact = local < 0 ? NULL :
                    find_local_narrowing(p->narrowing, local, field.offset, true);
                if (fact && sum_variant_index(record_of(field.type), fact->target, fact->spelling) >= 0) {
                    *argument = after;
                    return path_value_type(p, fact->target, argument, true);
                }
            }
            if (member.kind == V_NAME && after.token.kind != '(' && after.token.kind != '[' && !selected) {
                int module = method_module(receiver);
                int id = module < 0 ? -1 : find_function(p, module, member.text, receiver);
                if (id < 0 && module >= 0) id = specialize_interface_method(p, module, member.text, receiver);
                if (id >= 0) {
                    const VFunction *fn = &functions[id];
                    VType full = callback_tag(fn->result, fn->params, fn->param_count, fn->mutable_params,
                                              fn->variadic, member.line);
                    *argument = after;
                    return bound_callback_type(*callback_of(full), member.line);
                }
            }
        }
        type = path_value_type(p, type, argument, true);
    }
    if (type && (argument->token.kind == '!' || argument->token.kind == '?'))
        return inference_call_path(p, type, argument, depth);
    if (!type && argument->token.kind == '[' && type_application_followed_by(*argument, '(')) {
        VLexer saved = p->lex;
        p->lex = *argument;
        int id = specialize_function(p, current_module(p), name, VT_VOID, true);
        if (id < 0 && imported >= 0) id = specialize_function(p, imported, name, VT_VOID, true);
        if (id >= 0) *argument = p->lex;
        p->lex = saved;
        if (id >= 0 && v_skip_group(argument, '('))
            return inference_call_path(p, functions[id].result, argument, depth);
    }
    if (!type && argument->token.kind == '{')
        return inference_named_literal(p, current_module(p), name, argument);
    if (argument->token.kind == '.') {
        v_advance(argument);
        VToken member = argument->token;
        if (member.kind == '$') member = reflected_method_selector(p, member);
        v_advance(argument);
        int module;
        VType receiver = VT_VOID;
        if (type) {
            receiver = method_receiver_type(type);
            module = method_module(receiver);
        } else {
            module = v_find_import(scope, name.text, false);
        }
        if (!receiver && module >= 0 && argument->token.kind == '{')
            return inference_named_literal(p, (uint16_t)module, member, argument);
        if (argument->token.kind != '(') {
            const VConstant *value = receiver ? NULL : accessible_constant(p, module, member);
            if (value) return inference_constant_operand(p, value, argument, operand);
            if (receiver) return VT_VOID;
            if (module < 0) {
                type = unqualified_alias(p, name);
            } else if (argument->token.kind == '.') {
                type = accessible_alias(p, (uint16_t)module, member);
                v_advance(argument);
                member = argument->token;
                v_advance(argument);
            }
            if (!enum_type(type) || !lookup_enum_member(type, member.text)) return VT_VOID;
            return inference_call_path(p, type, argument, depth);
        }
        VLexer args = *argument;
        if (!v_skip_group(argument, '(')) return VT_VOID;
        VType result = module >= 0 && !receiver ? call_cast_type(p, member, (uint16_t)module) : VT_VOID;
        if (!result && module >= 0)
            result = inference_call_result(p, (uint16_t)module, member, receiver, args, depth + 1);
        if (!result && receiver) result = inference_scalar_method(p, type, member);
        if (!result && map_type(type) &&
            (cf_str_eq(member.text, CF_STR_LIT("keys")) || cf_str_eq(member.text, CF_STR_LIT("values"))))
            result = record_of(type)->fields[member.text.ptr[0] == 'v'].type;
        if (!result && array_type(type)) result = inference_array_call(p, type, member, args, depth);
        return inference_call_path(p, result, argument, depth);
    }
    if (argument->token.kind == '(') {
        VLexer args = *argument;
        if (!v_skip_group(argument, '(')) return VT_VOID;
        if (callback_type(type)) return path_value_type(p, callback_of(type)->result, argument, true);
        if (type) return VT_VOID;
        uint16_t module = current_module(p);
        if (cf_str_eq(name.text, CF_STR_LIT("error"))) return VT_ERROR;
        VType cast = call_cast_type(p, name, module);
        if (cast) return inference_call_path(p, cast, argument, depth);
        VType result = inference_call_result(p, module, name, VT_VOID, args, depth + 1);
        if (!result && imported >= 0)
            result = inference_call_result(p, (uint16_t)imported, name, VT_VOID, args, depth + 1);
        if (!result && imported < 0 && branch_hint_name(name.text)) result = VT_BOOL;
        return inference_call_path(p, result, argument, depth);
    }
    if (!type && (argument->token.kind == ',' || argument->token.kind == ')')) {
        int id = find_function(p, imported >= 0 ? imported : current_module(p), name.text, VT_VOID);
        if (id >= 0) {
            const VFunction *fn = &functions[id];
            type = callback_tag(fn->result, fn->params, fn->param_count, fn->mutable_params, fn->variadic, name.line);
        }
    }
    return type;
}

static VType inference_typed_literal(VParser *p, VLexer start, VLexer *argument) {
    VLexer saved = p->lex;
    p->lex = start;
    VType type = parse_type(p);
    VLexer after = p->lex;
    p->lex = saved;
    int open = after.token.kind;
    if ((open != '{' && open != '(') || !v_skip_group(&after, open))
        return VT_VOID;
    *argument = after;
    return path_value_type(p, type, argument, true);
}

static VType inference_array_literal(VParser *p, VLexer start, VLexer *argument, unsigned depth) {
    if (argument->token.kind == ']') {
        VLexer after = *argument;
        v_advance(&after);
        if (!type_starts(after.token.kind)) return VT_VOID;
        return inference_typed_literal(p, start, argument);
    }
    if (fixed_array_type_followed_by(start, '{') || fixed_array_type_followed_by(start, '('))
        return inference_typed_literal(p, start, argument);

    VLexer after = start;
    if (!v_skip_group(&after, '[')) return VT_VOID;
    bool fixed = after.token.kind == '!';
    uint32_t count = 0;
    VType element = VT_VOID;
    do {
        bool spread = argument->token.kind == V_INCLUSIVE;
        if (spread) v_advance(argument);
        VType item = inference_expression(p, argument, 1, depth + 1).type;
        if (!item || (spread && (!array_type(item) || fixed))) return VT_VOID;
        if (!element) element = spread ? array_of(item).element : item;
        if (!fixed) break;
        if (count == INT32_MAX) return VT_VOID;
        count++;
        if (argument->token.kind == ',') v_advance(argument);
    } while (argument->token.kind && argument->token.kind != ']');

    if (fixed) {
        if (argument->token.kind != ']') return VT_VOID;
        v_advance(&after);
    }
    *argument = after;
    return inference_call_path(p, array_tag(element, count, start.token.line), argument, depth);
}

static VType inference_map_literal(VParser *p, VLexer start, VLexer *argument, unsigned depth) {
    if (argument->token.kind == V_INCLUSIVE) {
        v_advance(argument);
        VType source = inference_expression(p, argument, 1, depth + 1).type;
        if (!map_type(source) || !v_skip_group(&start, '{')) return VT_VOID;
        *argument = start;
        return path_value_type(p, source, argument, true);
    }
    VType key = inference_expression(p, argument, 1, depth + 1).type;
    if (!key || argument->token.kind != ':') return VT_VOID;
    v_advance(argument);
    VType value = inference_expression(p, argument, 1, depth + 1).type;
    if (!value || !v_skip_group(&start, '{')) return VT_VOID;
    *argument = start;
    return path_value_type(p, map_tag(key, value, start.token.line), argument, true);
}

static bool inference_find_block(VLexer *lex) {
    while (lex->token.kind && lex->token.kind != '{') {
        int kind = lex->token.kind;
        if (kind == ')' || kind == ']' || kind == '}') return false;
        if (kind == '(' || kind == '[') {
            if (!v_skip_group(lex, kind)) return false;
        } else v_advance(lex);
    }
    return lex->token.kind == '{';
}

/* Infer from a single-expression arm. Lowering checks the remaining arms. */
static VType inference_branch(VParser *p, VLexer *argument, bool match, unsigned depth) {
    VLexer body = *argument, alternative = {0};
    if (!inference_find_block(&body)) return VT_VOID;
    VLexer after = body;
    if (!v_skip_group(&after, '{')) return VT_VOID;
    if (match) {
        v_advance(&body);
        if (!inference_find_block(&body)) return VT_VOID;
    } else {
        while (after.token.kind == V_ELSE) {
            v_advance(&after);
            if (after.token.kind == '{') alternative = after;
            if (after.token.kind == V_IF && !inference_find_block(&after)) return VT_VOID;
            if (!v_skip_group(&after, '{')) return VT_VOID;
        }
    }
    v_advance(&body);
    VType type = inference_expression(p, &body, 1, depth + 1).type;
    if ((!type || body.token.kind != '}') && alternative.token.kind) {
        /* The first arm may refer to a name introduced by an if guard. */
        body = alternative;
        v_advance(&body);
        CfStr err = CF_STR_LIT("err");
        VType error = VT_ERROR;
        VInferenceNames binding = {&err, &error, 1};
        const VInferenceNames *outer = p->inference_names;
        if (body.token.kind == V_NAME && cf_str_eq(body.token.text, err)) p->inference_names = &binding;
        type = inference_expression(p, &body, 1, depth + 1).type;
        p->inference_names = outer;
    }
    if (!type || body.token.kind != '}') return VT_VOID;
    *argument = after;
    return path_value_type(p, type, argument, true);
}

static VNumericOperand infer_anonymous_fields(VParser *p, VToken start, VLexer *argument, int close, unsigned depth) {
    VRecord shape = anonymous_shape(p, start);
    while (argument->token.kind == V_NAME) {
        VToken name = argument->token;
        v_advance(argument);
        if (argument->token.kind != ':') break;
        v_advance(argument);
        VType type = inference_expression(p, argument, 1, depth + 1).type;
        if (!type) break;
        VField member = {.type = type, .name = name.text, .mutable = true, .public = true};
        layout_struct_field(p, &shape, name, member);
        if (argument->token.kind == ',') v_advance(argument);
    }
    if (argument->token.kind != close) {
        free(shape.fields);
        return (VNumericOperand){0};
    }
    v_advance(argument);
    return (VNumericOperand){.type = intern_anonymous(&shape, start.line)->type};
}

/* Infer the tail expression in a block without emitting its side effects.
 * Local bindings are visible only while scanning subsequent statements. */
static VNumericOperand infer_block_tail(VParser *p, VLexer *body, unsigned depth) {
    CfStr names[MAX_CALL_ARGS];
    VType types[MAX_CALL_ARGS];
    VInferenceNames scope = {names, types, 0};
    const VInferenceNames *outer = p->inference_names;
    if (outer && outer->count) {
        if (outer->count > MAX_CALL_ARGS) return (VNumericOperand){0};
        scope.count = outer->count;
        memcpy(names, outer->names, scope.count * sizeof(*names));
        memcpy(types, outer->types, scope.count * sizeof(*types));
    }
    VNumericOperand result = {0};
    while (body->token.kind && body->token.kind != '}') {
        VLexer start = *body;
        if (body->token.kind == V_MUT) v_advance(body);
        VToken name = body->token;
        VLexer next = *body;
        v_advance(&next);
        bool binding = name.kind == V_NAME && next.token.kind == V_DECLARE;
        if (binding) {
            *body = next;
            v_advance(body);
        }
        VNumericOperand value = inference_expression(p, body, 1, depth + 1);
        if (body->token.text.ptr == start.token.text.ptr) break;
        if (binding) {
            if (!value.type || scope.count == MAX_CALL_ARGS) break;
            names[scope.count] = name.text;
            types[scope.count++] = value.type;
            p->inference_names = &scope;
        } else if (body->token.kind == '=') {
            v_advance(body);
            inference_expression(p, body, 1, depth + 1);
        } else if (body->token.kind == '}') {
            result = value;
            v_advance(body);
            break;
        }
        if (body->token.kind == ';') v_advance(body);
        else if (!body->newline_before) break;
    }
    p->inference_names = outer;
    return result;
}

static VNumericOperand inference_operand(VParser *p, VLexer *argument, unsigned depth) {
    VLexer start = *argument;
    VToken value = argument->token;
    v_advance(argument);
    switch (value.kind) {
    case V_CT_ZERO: case V_CT_NEW: {
        VLexer saved = p->lex;
        p->lex = *argument;
        VType type = comptime_default_type(p, value.line);
        *argument = p->lex;
        p->lex = saved;
        if (value.kind == V_CT_NEW) type = typed_pointer_tag(type, 1, value.line);
        return (VNumericOperand){.type = type};
    }
    case V_IF: case V_MATCH:
        return (VNumericOperand){.type = inference_branch(p, argument, value.kind == V_MATCH, depth)};
    case V_SPAWN: {
        VNumericOperand work = inference_operand(p, argument, depth + 1);
        return (VNumericOperand){.type = thread_tag(work.type, value.line)};
    }
    case V_STRUCT: case V_UNION: {
        if (argument->token.kind != '{') return (VNumericOperand){0};
        v_advance(argument);
        return infer_anonymous_fields(p, value, argument, '}', depth);
    }
    case V_FN: {
        while (argument->token.kind == '[')
            if (!v_skip_group(argument, '[')) return (VNumericOperand){0};
        VLexer saved = p->lex;
        p->lex = *argument;
        CfStr names[MAX_CALL_ARGS];
        VCallback sig = parse_callback_signature(p, names, false, NULL, NULL);
        *argument = p->lex;
        p->lex = saved;
        if (!v_skip_group(argument, '{')) return (VNumericOperand){0};
        return (VNumericOperand){.type = callback_tag(sig.result, sig.params, sig.count, sig.mutable_params,
                                                     sig.variadic, value.line)};
    }
    case V_UNSAFE: {
        if (argument->token.kind != '{') return (VNumericOperand){0};
        v_advance(argument);
        if (cf_str_eq(argument->token.text, CF_STR_LIT("nil"))) {
            v_advance(argument);
            if (argument->token.kind != '}') return (VNumericOperand){0};
            v_advance(argument);
            return (VNumericOperand){.type = VT_POINTER};
        }
        return infer_block_tail(p, argument, depth);
    }
    case '(': {
        VNumericOperand inner = inference_expression(p, argument, 1, depth + 1);
        if (argument->token.kind != ')') return (VNumericOperand){0};
        v_advance(argument);
        VType type = inference_call_path(p, inner.type, argument, depth);
        return type == inner.type ? inner : (VNumericOperand){.type = type};
    }
    case '&': case '*': case '!': case '+': case '-': case '~': {
        VNumericOperand inner = inference_expression(p, argument, 6, depth + 1);
        if (!inner.type) return inner;
        switch (value.kind) {
        case '&': return (VNumericOperand){.type = typed_pointer_tag(inner.type, 1, value.line)};
        case '*': {
            VType target = single_pointer_target(inner.type);
            return (VNumericOperand){.type = target ? target : scalar_pointer_target(inner.type)};
        }
        case '!': return (VNumericOperand){.type = VT_BOOL};
        case '+': break;
        case '-': if (inner.constant && inner.type == VT_INT) inner.integer = -inner.integer; break;
        default: inner.constant = false; break;
        }
        inner.type = numeric_base(inner.type);
        return inner;
    }
    case '[': return (VNumericOperand){.type = inference_array_literal(p, start, argument, depth)};
    case '{': return (VNumericOperand){.type = inference_map_literal(p, start, argument, depth)};
    case V_AND: case '?': return (VNumericOperand){.type = inference_typed_literal(p, start, argument)};
    case V_NAME: {
        if (cf_str_eq(value.text, CF_STR_LIT("sql")) && argument->token.kind == V_NAME) {
            VLexer body = *argument;
            v_advance(&body);
            while (body.token.kind == '.') {
                v_advance(&body);
                if (body.token.kind != V_NAME) return (VNumericOperand){0};
                v_advance(&body);
            }
            VLexer end = body;
            if (body.token.kind != '{' || !v_skip_group(&end, '{')) return (VNumericOperand){0};
            VLexer saved = p->lex;
            p->lex = body;
            v_advance(&p->lex);
            VType type = VT_INT;
            if (sql_take(p, CF_STR_LIT("select")) && sql_take(p, CF_STR_LIT("from")))
                type = array_tag(parse_type(p), 0, value.line);
            p->lex = saved;
            if (end.token.kind == '!') v_advance(&end);
            else type = result_tag(type, value.line);
            *argument = end;
            return (VNumericOperand){.type = type};
        }
        if ((argument->token.kind == '[' || argument->token.kind == '{') && !local_or_global_type(p, value) &&
            ((argument->token.kind == '[' && cf_str_eq(value.text, CF_STR_LIT("map"))) ||
             unqualified_generic_record(p, value.text) >= 0))
            return (VNumericOperand){.type = inference_typed_literal(p, start, argument)};
        VNumericOperand operand = {0};
        operand.type = inference_named_operand(p, value, argument, depth, &operand);
        return operand;
    }
    case V_INTEGER: {
        if (argument->token.kind == '.')
            return (VNumericOperand){.type = path_value_type(p, VT_INT, argument, true)};
        int64_t integer = signed_integer_literal(value, false, VT_USIZE);
        if (translated_file(p) && (uint64_t)integer > UINT32_MAX)
            return (VNumericOperand){integer < 0 ? VT_USIZE : VT_I64, true, integer};
        return (VNumericOperand){VT_INT, (uint64_t)integer <= (cf_target_dos32() ? INT32_MAX : INT64_MAX), integer};
    }
    case V_FLOAT: return (VNumericOperand){VT_F64, true, 0};
    case V_TRUE: case V_FALSE: return (VNumericOperand){.type = VT_BOOL};
    case V_RUNE: return (VNumericOperand){.type = VT_RUNE};
    case V_CSTRING: return (VNumericOperand){.type = VT_C_STRING};
    case V_CT_COLUMN: case V_CT_PLATFORM: case V_CT_DATE: case V_CT_TIME: case V_CT_TIMESTAMP:
    case V_CT_FILE: case V_CT_DIR: case V_CT_LINE: case V_CT_CC:
    case V_CT_MOD: case V_CT_OS: case V_CT_BACKEND: case V_CT_FN: case V_CT_METHOD:
    case V_CT_FILE_LINE: case V_CT_LOCATION: case V_CT_OWNER:
    case V_STRING: case V_INTERPOLATED_STRING: case V_RAWSTRING:
        return (VNumericOperand){.type = path_value_type(p, VT_STRING, argument, true)};
    default: return (VNumericOperand){0};
    }
}

static VNumericOperand infer_infix_result(VParser *p, VLexer *argument, int min_prec, unsigned depth,
                                          VNumericOperand lhs, unsigned indent) {
    while (precedence(infix_kind(argument)) >= min_prec) {
        int kind = argument->token.kind;
        if (argument->newline_before && argument->indent <= indent &&
            (kind == '-' || kind == '+' || kind == '&' || kind == '*')) break;
        VToken token = read_infix(argument);
        int op = token.kind, at = token.line;
        int prec = precedence(op);
        if (op == V_ARROW || op == V_IS || op == V_NOT_IS) return (VNumericOperand){0};
        VNumericOperand rhs = inference_expression(p, argument, rhs_precedence(op), depth + 1);
        if (!lhs.type || !rhs.type) return (VNumericOperand){0};
        if (prec <= 3) {
            lhs = (VNumericOperand){.type = VT_BOOL};
            continue;
        }
        if (numeric_base(lhs.type) != lhs.type || (lhs.constant && numeric_base(rhs.type) != rhs.type)) {
            int method = arithmetic_operator(p, lhs.type, lhs.constant, rhs.type, arith_op(op), at);
            if (method >= 0) {
                lhs = (VNumericOperand){.type = functions[method].result};
                continue;
            }
        }
        lhs.type = numeric_base(lhs.type);
        rhs.type = numeric_base(rhs.type);
        VType type = VT_VOID;
        if (op == '+' && lhs.type == VT_STRING && rhs.type == VT_STRING) type = VT_STRING;
        else if ((op == '+' || op == '-') && scalar_pointer_target(lhs.type)) type = lhs.type;
        else if (flag_enum_type(lhs.type) && enum_identity(lhs.type) == enum_identity(rhs.type) &&
                 flag_bit_operation(arith_op(op))) type = lhs.type;
        else if ((op == V_SHL || op == V_SHR || op == V_USHR) && int128_type(lhs.type))
            type = op == V_USHR ? VT_U128 : lhs.type;
        else if (translated_file(p) && op == V_USHR &&
                 (lhs.type == VT_INT || enum_type(lhs.type) || lhs.type == VT_BOOL || narrow_integer(lhs.type)))
            type = VT_U32;
        else if (op == V_USHR && lhs.type == VT_INT && lhs.constant) type = VT_U32;
        else if (lhs.type == array_flags_type ||
                 ((op == V_SHL || op == V_SHR || op == V_USHR) && integer_width(lhs.type)))
            type = op == V_USHR ? unsigned_integer_type(lhs.type) : lhs.type;
        else if (int128_type(lhs.type) && (integer_width(rhs.type) || int128_type(rhs.type) || floating(rhs.type)))
            type = floating(rhs.type) ? rhs.type : lhs.type;
        else if (int128_type(rhs.type) && (integer_width(lhs.type) || floating(lhs.type)))
            type = floating(lhs.type) ? lhs.type : rhs.type;
        else if ((integer_width(lhs.type) || floating(lhs.type)) &&
                 (integer_width(rhs.type) || floating(rhs.type))) type = common_numeric_type(lhs, rhs);
        bool untyped = type == VT_F64 && lhs.constant && rhs.constant &&
            (lhs.type == VT_INT || lhs.type == VT_F64) && (rhs.type == VT_INT || rhs.type == VT_F64) &&
            (op == '+' || op == '-' || op == '*' || op == '/');
        lhs = (VNumericOperand){.type = type, .constant = untyped};
    }
    return lhs;
}

static VNumericOperand inference_expression(VParser *p, VLexer *argument, int min_prec, unsigned depth) {
    if (depth >= V_MAX_DEPTH) return (VNumericOperand){0};
    unsigned indent = argument->indent;
    VNumericOperand lhs = inference_operand(p, argument, depth);
    if (argument->token.kind == V_OR_BLOCK && (option_type(lhs.type) || result_type(lhs.type))) {
        v_advance(argument);
        if (!v_skip_group(argument, '{')) return (VNumericOperand){0};
        lhs = (VNumericOperand){.type = result_type(lhs.type) ? result_payload_type(lhs.type) :
                                record_of(lhs.type)->fields[0].type};
    }
    return infer_infix_result(p, argument, min_prec, depth, lhs, indent);
}

static VNumericOperand infer_argument(VParser *p, VLexer argument, unsigned depth) {
    VNumericOperand value = inference_expression(p, &argument, 1, depth);
    return argument.token.kind == ',' || argument.token.kind == ')' ? value : (VNumericOperand){0};
}

/* For Chain[T] = Empty | Node[T], Node[int] supplies the same binding
 * as Chain[int]. Only forward an unchanged single type parameter. */
static bool forwards_sum_parameter(const VGenericRecord *sum, VType actual) {
    if (!sum->is_sum || sum->type_params.count != 1 || !record_type(actual)) return false;
    const VRecord *record = record_of(actual);
    if (!record->generic) return false;
    const VGenericRecord *member = &generic_records.data[record->generic - 1];
    if (member->module != sum->module || member->type_params.count != 1) return false;
    VLexer arm = sum->body;
    while (arm.token.kind == V_NAME) {
        bool matches = cf_str_eq(arm.token.text, member->name);
        v_advance(&arm);
        if (arm.token.kind == '[') {
            VLexer arg = arm;
            if (!v_skip_group(&arm, '[')) return false;
            v_advance(&arg);
            if (matches && cf_str_eq(arg.token.text, sum->type_params.names[0])) {
                v_advance(&arg);
                if (arg.token.kind == ']') return true;
            }
        }
        if (arm.token.kind != '|') break;
        v_advance(&arm);
    }
    return false;
}

static void infer_record_parameters(VTypeBindings *bindings, VLexer pattern, const VTypeBindings *concrete) {
    v_advance(&pattern);
    for (uint8_t i = 0; i < concrete->params.count; i++) {
        v_advance(&pattern);
        VToken name = pattern.token;
        if (name.kind != V_NAME) return;
        v_advance(&pattern);
        if (pattern.token.kind != ',' && pattern.token.kind != ']') return;
        int index = parameter_index(&bindings->params, name.text);
        if (index >= 0 && !bindings->types[index]) bindings->types[index] = concrete->types[i];
        if (pattern.token.kind == ']') break;
    }
}

/* Infer type arguments from the concrete specialization of a parameter
 * such as Pair[B, A]. The ordinary argument check still verifies its type. */
static void infer_specialization(VTypeBindings *bindings, VLexer pattern, VType actual, int generic) {
    uint16_t source;
    if (alias_type(actual) && alias_of(actual)->generic == generic + 1)
        source = alias_of(actual)->bindings;
    else if ((record_type(actual) && record_of(actual)->generic == generic + 1) ||
             forwards_sum_parameter(&generic_records.data[generic], actual))
        source = record_of(actual)->bindings;
    else if (generic_records.data[generic].direct_variant && actual) {
        /* A value passed to Sum[T] can directly supply its T variant. */
        v_advance(&pattern);
        v_advance(&pattern);
        int index = parameter_index(&bindings->params, pattern.token.text);
        v_advance(&pattern);
        if (pattern.token.kind == ']' && index >= 0 && !bindings->types[index]) bindings->types[index] = actual;
        return;
    } else return;
    infer_record_parameters(bindings, pattern, &type_bindings.data[source - 1]);
}

static void infer_type_component(VTypeBindings *bindings, uint16_t module, VLexer pattern, VType actual) {
    if (pattern.token.kind == '&' && single_pointer_target(actual)) {
        actual = single_pointer_target(actual);
        v_advance(&pattern);
    }
    if (pattern.token.kind == '?' && option_type(actual)) {
        actual = record_of(actual)->fields[0].type;
        v_advance(&pattern);
    }
    if (pattern.token.kind == '!' && result_type(actual)) {
        actual = result_payload_type(actual);
        v_advance(&pattern);
    }
    while (pattern.token.kind == '[' && array_type(actual)) {
        if (!v_skip_group(&pattern, '[')) return;
        actual = array_of(actual).element;
    }
    if (pattern.token.kind == '(' && tuple_type(actual)) {
        const VRecord *tuple = record_of(actual);
        for (unsigned i = 0; i < tuple->field_count; i++) {
            v_advance(&pattern);
            infer_type_component(bindings, module, pattern, tuple->fields[i].type);
            while (pattern.token.kind && pattern.token.kind != ',' && pattern.token.kind != ')')
                v_advance(&pattern);
            if (pattern.token.kind != ',') break;
        }
        return;
    }
    if (pattern.token.kind != V_NAME) return;
    int index = parameter_index(&bindings->params, pattern.token.text);
    if (index >= 0) {
        if (!bindings->types[index]) bindings->types[index] = actual;
    } else {
        int generic = find_generic_record(module, pattern.token.text);
        if (generic >= 0) infer_specialization(bindings, pattern, actual, generic);
    }
}

/* Inspect initializer expressions without emitting code. The ordinary
 * specialized initializer still checks and evaluates each field once. */
static bool infer_literal_bindings(VParser *p, const VGenericRecord *generic, VTypeBindings *bindings, VLexer *argument) {
    if (generic->is_alias || generic->is_interface || generic->is_sum) return false;
    VLexer saved_lex = p->lex;
    VLexer item = argument ? *argument : saved_lex;
    p->lex = generic->body;
    skip_implements(p);
    VLexer body = p->lex, positional = body;
    p->lex = saved_lex;
    if (body.token.kind != '{') return false;
    if (!argument) v_advance(&item);
    v_advance(&positional);
    while (item.token.kind && item.token.kind != '}') {
        VLexer after = item;
        v_advance(&after);
        bool named = after.token.kind == ':';
        VLexer field = named ? body : positional;
        if (named) v_advance(&field);
        for (;;) {
            if (field.token.kind == V_PUB) v_advance(&field);
            if (field.token.kind == V_MUT) v_advance(&field);
            if (field.token.kind == ':') v_advance(&field);
            if (!word_token(field.token)) return false;
            VToken name = field.token;
            v_advance(&field);
            VLexer pattern = field;
            VLexer saved = p->lex;
            p->lex = field;
            skip_alias_target(p);
            field = p->lex;
            p->lex = saved;
            if (field.token.kind == ';') v_advance(&field);
            if (named && !cf_str_eq(name.text, item.token.text)) continue;
            if (named) {
                item = after;
                v_advance(&item);
            } else positional = field;
            VType actual = inference_expression(p, &item, 1, 0).type;
            if (!actual) return false;
            infer_type_component(bindings, generic->module, pattern, actual);
            break;
        }
        unsigned i = 0;
        while (i < bindings->params.count && bindings->types[i]) i++;
        if (argument) {
            *argument = item;
            if (item.token.kind != ',') return true;
            VLexer next = item;
            v_advance(&next);
            if (!word_token(next.token)) return true;
            v_advance(&next);
            if (next.token.kind != ':') return true;
        } else if (i == bindings->params.count) return true;
        if (item.token.kind == ',') v_advance(&item);
    }
    return false;
}

static void infer_callback_bindings(VTypeBindings *bindings, uint16_t module, VLexer pattern, VType actual) {
    if (!callback_type(actual)) return;
    VCallback sig = *callback_of(actual);
    if (pattern.token.kind == V_FN) v_advance(&pattern);
    if (pattern.token.kind != '(') return;
    v_advance(&pattern);
    for (unsigned i = 0; i < sig.count; i++) {
        if (pattern.token.kind == V_MUT) v_advance(&pattern);
        if (pattern.token.kind == V_NAME) {
            VLexer next = pattern;
            v_advance(&next);
            if (type_starts(next.token.kind)) pattern = next;
        }
        infer_type_component(bindings, module, pattern, sig.params[i]);
        while (pattern.token.kind && pattern.token.kind != ',' && pattern.token.kind != ')') {
            if (pattern.token.kind == '[' || pattern.token.kind == '(') {
                if (!v_skip_group(&pattern, pattern.token.kind)) return;
            } else v_advance(&pattern);
        }
        if (pattern.token.kind == ',') v_advance(&pattern);
    }
    if (pattern.token.kind == ')') {
        int line = pattern.token.line;
        v_advance(&pattern);
        if (pattern.token.line == line && (sig.result || pattern.token.kind == V_NAME))
            infer_type_component(bindings, module, pattern, sig.result ? sig.result : VT_BOUND_VOID);
    }
}

/* Resolve a short lambda's parameters against the formal callback, then
 * infer its result without evaluating the body or allocating local slots. */
static void infer_lambda_result(VParser *p, VTypeBindings *bindings, uint16_t module, VLexer pattern,
                                VLexer *argument, unsigned depth) {
    VLexer body = *argument;
    if (pattern.token.kind == V_FN) v_advance(&pattern);
    if (pattern.token.kind != '(') return;
    v_advance(&pattern);
    VTypeBindings names = {0};
    v_advance(&body);
    while (body.token.kind == V_NAME && pattern.token.kind == V_NAME) {
        if (names.params.count == V_MAX_TYPE_PARAMS) return;
        int index = parameter_index(&bindings->params, pattern.token.text);
        VType type = index >= 0 ? bindings->types[index] : builtin_type(pattern.token);
        if (!type) return;
        names.params.names[names.params.count] = body.token.text;
        names.types[names.params.count++] = type;
        v_advance(&body);
        v_advance(&pattern);
        if (body.token.kind != ',' || pattern.token.kind != ',') break;
        v_advance(&body);
        v_advance(&pattern);
    }
    if (body.token.kind != '|' || pattern.token.kind != ')') return;
    v_advance(&body);
    v_advance(&pattern);
    *argument = body;
    const VInferenceNames *saved = p->inference_names;
    VInferenceNames params = {names.params.names, names.types, names.params.count};
    p->inference_names = &params;
    VNumericOperand result = infer_argument(p, body, depth + 1);
    p->inference_names = saved;
    if (result.type) infer_type_component(bindings, module, pattern, result.type);
}

/* Infer Reader[T] from a concrete read() T implementation. The eventual
 * interface conversion still checks every method and its full signature. */
static void infer_interface_results(VParser *p, VTypeBindings *bindings, VLexer pattern,
                                    VType actual, const VGenericRecord *iface) {
    if (!record_type(actual)) return;
    VTypeBindings params = {.params = iface->type_params};
    VLexer member = iface->body;
    int module = method_module(actual);
    if (module < 0 || member.token.kind != '{') return;
    v_advance(&member);
    while (member.token.kind && member.token.kind != '}') {
        VToken name = member.token;
        v_advance(&member);
        if (name.kind != V_NAME || member.token.kind != '(') continue;
        if (!v_skip_group(&member, '(')) return;
        if (member.newline_before || member.token.kind == '}') continue;
        int id = find_function(p, (uint16_t)module, name.text, actual);
        if (id < 0 && record_of(actual)->generic)
            id = specialize_interface_method(p, (uint16_t)module, name.text, actual);
        if (id >= 0 && functions[id].result)
            infer_type_component(&params, iface->module, member, functions[id].result);
    }
    infer_record_parameters(bindings, pattern, &params);
}

static bool infer_call_bindings(VParser *p, const VGenericFunction *generic, VLexer argument,
                               VTypeBindings *bindings, VType expected, unsigned depth,
                               const VStaticValue *evaluated, unsigned evaluated_count) {
    VType literal_types[V_MAX_TYPE_PARAMS] = {0};
    VLexer parameter = generic->parameters;
    unsigned argument_index = 0;
    v_advance(&parameter);
    while (parameter.token.kind && parameter.token.kind != ')' && argument.token.kind && argument.token.kind != ')') {
        bool shared = shared_modifier_at(parameter);
        bool mut_param = shared || parameter.token.kind == V_MUT;
        if (mut_param) v_advance(&parameter);
        unsigned count = 1;
        v_advance(&parameter); /* Parameter name. */
        while (parameter.token.kind == ',') {
            v_advance(&parameter);
            v_advance(&parameter);
            count++;
        }
        bool variadic = parameter.token.kind == V_INCLUSIVE;
        if (variadic) v_advance(&parameter);
        bool option = parameter.token.kind == '?';
        if (option) v_advance(&parameter);
        unsigned reference = parameter.token.kind == V_AND ? 2 : parameter.token.kind == '&';
        if (reference) v_advance(&parameter);
        bool chan = parameter.token.kind == V_CHAN;
        bool thread = parameter.token.kind == V_NAME && cf_str_eq(parameter.token.text, CF_STR_LIT("thread"));
        if (chan || thread) v_advance(&parameter);
        bool map = parameter.token.kind == V_NAME && cf_str_eq(parameter.token.text, CF_STR_LIT("map"));
        int key_index = -1;
        if (map) {
            VLexer parts = parameter;
            v_advance(&parts);
            if (parts.token.kind == '[') {
                v_advance(&parts);
                VToken key = parts.token;
                if (key.kind == V_NAME) {
                    v_advance(&parts);
                    if (parts.token.kind == ']') {
                        v_advance(&parts);
                        key_index = parameter_index(&bindings->params, key.text);
                        parameter = parts;
                    }
                }
            }
        }
        unsigned arrays = 0;
        while (parameter.token.kind == '[') {
            if (!v_skip_group(&parameter, '[')) return false;
            arrays++;
        }
        bool optional_element = arrays && parameter.token.kind == '?';
        if (optional_element) v_advance(&parameter);
        int index = parameter.token.kind == V_NAME ? parameter_index(&bindings->params, parameter.token.text) : -1;
        VLexer pattern = parameter;
        v_advance(&parameter);
        int pattern_module = generic->module;
        if (parameter.token.kind == '.' && pattern.token.kind == V_NAME) {
            pattern_module = v_find_import(&p->program->files[generic->file], pattern.token.text, false);
            v_advance(&parameter);
            pattern = parameter;
            v_advance(&parameter);
        }
        int nested = parameter.token.kind == '[' && pattern.token.kind == V_NAME && pattern_module >= 0
            ? find_generic_record((uint16_t)pattern_module, pattern.token.text) : -1;
        if (parameter.token.kind != ',' && parameter.token.kind != ')') index = -1;
        while (parameter.token.kind && parameter.token.kind != ',' && parameter.token.kind != ')') {
            if (parameter.token.kind == '[') v_skip_group(&parameter, '[');
            else if (parameter.token.kind == '(') v_skip_group(&parameter, '(');
            else v_advance(&parameter);
        }
        for (unsigned i = 0; (variadic || i < count) && argument.token.kind != ')'; i++, argument_index++) {
            if (shared && cf_str_eq(argument.token.text, CF_STR_LIT("shared"))) {
                v_advance(&argument);
            } else if (argument.token.kind == V_MUT) {
                v_advance(&argument);
                /* mut &local borrows the local. The explicit address does
                 * not add a pointer layer to a generic value parameter. */
                if (!reference && argument.token.kind == '&') v_advance(&argument);
            }
            bool spread = variadic && argument.token.kind == V_INCLUSIVE;
            if (spread) v_advance(&argument);
            bool infer_value = index >= generic->receiver_params && !bindings->types[index];
            bool infer_key = key_index >= generic->receiver_params && !bindings->types[key_index];
            if (infer_value || infer_key || nested >= 0 || pattern.token.kind == V_FN) {
                VNumericOperand actual;
                VLexer next = argument;
                if (word_token(argument.token)) v_advance(&next);
                if (!evaluated && next.token.kind == ':' && (nested >= 0 || parameter.token.kind == ')')) {
                    if (nested >= 0) {
                        const VGenericRecord *record = &generic_records.data[nested];
                        VTypeBindings fields = {.params = record->type_params};
                        if (infer_literal_bindings(p, record, &fields, &argument))
                            infer_record_parameters(bindings, pattern, &fields);
                        if (argument.token.kind == ',') v_advance(&argument);
                    } else if (infer_value) {
                        VToken start = argument.token;
                        start.kind = V_STRUCT;
                        bindings->types[index] = infer_anonymous_fields(p, start, &argument, ')', depth).type;
                    }
                    break;
                }
                if (evaluated) {
                    if (argument_index >= evaluated_count) return false;
                    VStaticValue value = evaluated[argument_index];
                    actual = (VNumericOperand){.type = value.type,
                        .constant = value.untyped_float || value.untyped_integer};
                } else if (pattern.token.kind == V_FN && argument.token.kind == '|') {
                    infer_lambda_result(p, bindings, generic->module, pattern, &argument, depth);
                    actual = (VNumericOperand){0};
                } else {
                    actual = infer_argument(p, argument, depth);
                }
                if (spread) actual.type = array_type(actual.type) ? array_of(actual.type).element : VT_VOID;
                if (option && option_type(actual.type)) actual.type = record_of(actual.type)->fields[0].type;
                if (reference && pointer_type(actual.type)) {
                    VPointerType ptr = pointer_types.data[underlying(actual.type) - VT_POINTER_BASE];
                    for (unsigned j = 0; j < reference && pointer_type(actual.type); j++) {
                        actual.type = ptr.pointee;
                        if (pointer_type(actual.type)) ptr = pointer_types.data[underlying(actual.type) - VT_POINTER_BASE];
                    }
                }
                /* A pointer passed to mut T already supplies the reference
                 * layer, including when it comes from a named variable. */
                if (mut_param && !reference && !option && pointer_type(actual.type)) {
                    /* Forwarding a mutable parameter already borrows a slot
                     * containing T. Preserve its specialized pointer depth. */
                    int local = argument.token.kind == V_NAME && (next.token.kind == ',' || next.token.kind == ')')
                        ? find_local(p, argument.token.text) : -1;
                    if (local < 0 || !p->locals[local].mutable_parameter)
                        actual.type = pointer_types.data[underlying(actual.type) - VT_POINTER_BASE].pointee;
                }
                if (chan) actual.type = channel_type(actual.type) ? channel_of(actual.type)->element : VT_VOID;
                if (thread) actual.type = thread_type(actual.type) ? thread_result(actual.type) : VT_VOID;
                if (nested >= 0 && record_type(single_pointer_target(actual.type)))
                    actual.type = single_pointer_target(actual.type);
                if (map) {
                    const VRecord *record = map_type(actual.type) ? record_of(actual.type) : NULL;
                    if (infer_key && record) bindings->types[key_index] = array_of(record->fields[0].type).element;
                    actual.type = record ? array_of(record->fields[1].type).element : VT_VOID;
                }
                for (unsigned level = 0; level < arrays; level++)
                    actual.type = array_type(actual.type) ? array_of(actual.type).element : VT_VOID;
                if (optional_element && option_type(actual.type)) actual.type = record_of(actual.type)->fields[0].type;
                if (pattern.token.kind == V_FN) infer_callback_bindings(bindings, generic->module, pattern, actual.type);
                if (nested >= 0) {
                    const VGenericRecord *record = &generic_records.data[nested];
                    if (record->is_interface && !interface_type(actual.type))
                        infer_interface_results(p, bindings, pattern, actual.type, record);
                    else infer_specialization(bindings, pattern, actual.type, nested);
                }
                if (infer_value && !reference && !arrays && !map && actual.constant &&
                    (actual.type == VT_INT || actual.type == VT_F64)) {
                    if (!literal_types[index] || actual.type == VT_F64) literal_types[index] = actual.type;
                } else if (infer_value && !bindings->types[index]) {
                    bindings->types[index] = actual.type;
                    if (!evaluated && callback_type(actual.type) && argument.token.kind == V_NAME &&
                        (next.token.kind == ',' || next.token.kind == ')') &&
                        (!p->core || find_local(p, argument.token.text) < 0)) {
                        int id = find_function(p, current_module(p), argument.token.text, VT_VOID);
                        if (id >= 0) bindings->callback_sources[index] = (uint16_t)(id + 1);
                    }
                }
            }
            while (argument.token.kind && argument.token.kind != ',' && argument.token.kind != ')') {
                int k = argument.token.kind;
                if (k == '[' || k == '(' || k == '{') v_skip_group(&argument, k);
                else v_advance(&argument);
            }
            if (argument.token.kind != ',') break;
            v_advance(&argument);
        }
        if (parameter.token.kind != ',') break;
        v_advance(&parameter);
    }
    /* The result of a comparison does not describe its operands. */
    if (expected && argument.token.kind == ')') {
        VLexer after = argument;
        v_advance(&after);
        if (precedence(infix_kind(&after)) == 3) expected = VT_VOID;
    }
    VLexer result = generic->parameters;
    bool contextual = expected && (p->bindings || option_type(expected)) && v_skip_group(&result, '(');
    VType payload = option_type(expected) ? record_of(expected)->fields[0].type : expected;
    if (contextual) {
        bool wrapped = result.token.kind == '?' && option_type(expected);
        if (result.token.kind == '?' || result.token.kind == '!') v_advance(&result);
        if (wrapped && result.token.kind == V_NAME) {
            int index = parameter_index(&bindings->params, result.token.text);
            VType base = numeric_base(payload);
            if (index >= generic->receiver_params && literal_types[index] &&
                (floating(base) || (integer_width(base) && literal_types[index] == VT_INT)))
                literal_types[index] = payload;
        }
    }
    for (uint8_t i = generic->receiver_params; i < bindings->params.count; i++)
        if (!bindings->types[i]) bindings->types[i] = literal_types[i];
    if (contextual && p->bindings) infer_type_component(bindings, generic->module, result, payload);

    /* A cloned call can inherit its caller's type arguments. Delay this
     * until actual specialization so nested calls can use parameter types. */
    for (uint8_t i = generic->receiver_params; i < bindings->params.count; i++) {
        if (bindings->types[i]) continue;
        if (!p->bindings || depth || evaluated) return false;
        const VTypeBindings *caller = &type_bindings.data[p->bindings - 1];
        int pos = parameter_index(&caller->params, bindings->params.names[i]);
        if (pos < 0) pos = i - generic->receiver_params;
        if (pos >= caller->params.count || !caller->types[pos]) return false;
        bindings->types[i] = caller->types[pos];
    }
    return true;
}

#include "comptime_types.inc"

static bool bind_receiver_types(VType receiver, const VGenericFunction *generic, VTypeBindings *bindings);

static int find_generic_function(uint16_t module, CfStr name, VType receiver, CfStr owner) {
    CfStr receiver_name = {0};
    const VRecord *record = record_type(receiver) ? record_of(receiver) : NULL;
    VType collection = VT_VOID;
    if (alias_type(receiver)) {
        const VNamedType *alias = alias_of(receiver);
        receiver_name = alias->generic ? generic_records.data[alias->generic - 1].name : cf_str_cstr(alias->name);
    }
    else if (pointer_type(receiver)) {
        const char *name = type_name(receiver);
        if (CF_CSTR_PREFIX(name, "&C.")) receiver_name = cf_str_cstr(name + 1);
    }
    else if (array_type(receiver) || map_type(receiver)) collection = receiver;
    else if (record) receiver_name = record->generic
        ? generic_records.data[record->generic - 1].name : cf_str_cstr(record->name);
    int match = -1;
    for (size_t index = 0; index < generic_functions.count; index++) {
        const VGenericFunction *candidate = &generic_functions.data[index];
        if (candidate->module == module && cf_str_eq(candidate->name, name) &&
            candidate->collection_receiver == collection &&
            cf_str_eq(candidate->receiver, receiver_name) && cf_str_eq(candidate->owner, owner)) {
            if (pointer_type(receiver) && !alias_type(receiver) && !candidate->exact_receiver) continue;
            if (candidate->exact_receiver) {
                if (candidate->exact_receiver == receiver) return (int)index;
                continue;
            }
            VTypeBindings bindings = {.params = candidate->type_params};
            if (!bind_receiver_types(receiver, candidate, &bindings)) continue;
            if (match < 0) match = (int)index;
            for (unsigned j = 0; j < candidate->receiver_params; j++)
                if (candidate->component[j] != V_DIRECT_ARG) match = (int)index;
        }
    }
    return match;
}

static int specialize_interface_method(VParser *p, uint16_t module, CfStr name, VType receiver) {
    int index = find_generic_function(module, name, receiver, (CfStr){0});
    if (index < 0) return -1;
    const VGenericFunction *generic = &generic_functions.data[index];
    /* An interface conversion has no call arguments for inference. */
    if (generic->receiver_params != generic->type_params.count ||
        (!generic->public && module != current_module(p))) return -1;
    return specialize_function(p, module, (VToken){name, V_NAME, line(p)}, receiver, false);
}

static void specialize_reflected_methods(VParser *p, VType type) {
    if (!record_type(type) || !record_of(type)->generic) return;
    const VRecord *record = record_of(type);
    CfStr name = generic_records.data[record->generic - 1].name;
    for (size_t i = 0; i < generic_functions.count; i++) {
        const VGenericFunction *generic = &generic_functions.data[i];
        if (generic->module == record->module && cf_str_eq(generic->receiver, name))
            specialize_interface_method(p, record->module, generic->name, type);
    }
}

static bool bind_receiver_types(VType receiver, const VGenericFunction *generic, VTypeBindings *bindings) {
    if (!generic->receiver_params) return true;
    uint16_t id = alias_type(receiver) ? alias_of(receiver)->bindings :
                  record_type(receiver) ? record_of(receiver)->bindings : 0;
    if (!id) return false;
    const VTypeBindings *source = &type_bindings.data[id - 1];
    for (uint8_t i = 0; i < generic->receiver_params; i++) {
        uint8_t slot = generic->receiver_slots[i];
        if (slot >= source->params.count) return false;
        VType actual = source->types[slot];
        if (generic->component[i] == V_ARRAY_ITEM) {
            if (!array_type(actual) || array_of(actual).length) return false;
            actual = array_of(actual).element;
        } else if (generic->component[i] == V_MAP_KEY || generic->component[i] == V_MAP_VALUE) {
            if (!map_type(actual)) return false;
            actual = array_of(record_of(actual)->fields[generic->component[i] == V_MAP_VALUE].type).element;
        }
        bindings->types[i] = actual;
    }
    return true;
}

static VType inference_call_result(VParser *p, uint16_t module, VToken name, VType receiver,
                                   VLexer arguments, unsigned depth) {
    int function = find_function(p, module, name.text, receiver);
    VType base = receiver;
    while (function < 0 && alias_type(base) && (record_type(base) || array_type(base))) {
        base = alias_of(base)->aliased;
        int base_module = method_module(base);
        if (base_module >= 0)
            function = find_function(p, (uint16_t)base_module, name.text, base);
    }
    if (function >= 0) return functions[function].result;
    if (depth >= V_MAX_DEPTH) return VT_VOID;
    int id = find_generic_function(module, name.text, receiver, (CfStr){0});
    if (id < 0) return VT_VOID;
    VGenericFunction generic = generic_functions.data[id];
    if (!generic.public && module != current_module(p)) return VT_VOID;
    VLexer result = generic.parameters;
    if (!v_skip_group(&result, '(') || result.token.kind == '{') return VT_VOID;
    VTypeBindings bindings = {.params = generic.type_params};
    if (result.token.kind == V_NAME && parameter_index(&bindings.params, result.token.text) < 0) {
        VType builtin = builtin_type(result.token);
        if (builtin) return builtin;
    }
    if (!bind_receiver_types(receiver, &generic, &bindings)) return VT_VOID;
    v_advance(&arguments);
    if (!infer_call_bindings(p, &generic, arguments, &bindings, VT_VOID, depth, NULL, 0)) return VT_VOID;
    VLexer saved = p->lex;
    uint16_t file = p->file, caller_bindings = p->bindings;
    const char *path = g_cf.diagnostic_file;
    p->file = generic.file;
    g_cf.diagnostic_file = p->program->files[p->file].path;
    p->bindings = save_type_bindings(&bindings, name.line);
    p->lex = result;
    VType type = parse_return_type(p);
    p->lex = saved;
    p->file = file;
    p->bindings = caller_bindings;
    g_cf.diagnostic_file = path;
    return type;
}

static int specialize_qualified_function(VParser *p, uint16_t module, VToken name, VType receiver,
                                         CfStr owner, bool explicit_types, VType callback) {
    int index = find_generic_function(module, name.text, receiver, owner);
    if (index < 0) return -1;
    VGenericFunction declaration = generic_functions.data[index];
    const VGenericFunction *generic = &declaration;
    if (!generic->public && module != current_module(p))
        cf_die(name.line, "V: generic function '%.*s' is private", CF_STR_FMT(name.text));
    VTypeBindings bindings = {.params = generic->type_params};
    if (!bind_receiver_types(receiver, generic, &bindings))
        cf_die(name.line, "V: generic method requires a specialized receiver");
    if (explicit_types) {
        if (generic->explicit_count) {
            /* V accepts both method arguments alone and a complete
             * specialization including the receiver's type arguments. */
            VTypeBindings explicit = {.params = generic->type_params};
            parse_type_arguments(p, &explicit, generic->explicit_count);
            for (uint8_t i = 0; i < explicit.params.count; i++) {
                uint8_t slot = explicit.params.count == generic->explicit_count ? generic->explicit_slots[i] : i;
                if (bindings.types[slot] && bindings.types[slot] != explicit.types[i])
                    cf_die(name.line, "V: explicit type arguments do not match the receiver");
                bindings.types[slot] = explicit.types[i];
            }
        } else {
            VTypeBindings explicit = {.params = generic->type_params};
            parse_type_arguments(p, &explicit, 0);
            if (memcmp(explicit.types, bindings.types, bindings.params.count * sizeof(*bindings.types)))
                cf_die(name.line, "V: explicit type arguments do not match the receiver");
        }
    } else if (callback) {
        infer_callback_bindings(&bindings, module, generic->parameters, callback);
        for (unsigned i = 0; i < bindings.params.count; i++)
            if (!bindings.types[i]) cf_die(name.line, "V: cannot infer callback type arguments");
    } else if (generic->receiver_params < bindings.params.count) {
        /* A method on a concrete alias can inherit its underlying
         * specialization even when the receiver has no explicit slots. */
        VLexer parameters = generic->parameters;
        v_advance(&parameters);
        if (alias_type(receiver) && !generic->receiver_params && bindings.params.count == 1 &&
            parameters.token.kind == ')') {
            VType base = underlying(receiver);
            if (array_type(base)) bindings.types[0] = array_of(base).element;
            else if (record_type(base) && record_of(base)->bindings) {
                const VTypeBindings *source = &type_bindings.data[record_of(base)->bindings - 1];
                if (source->params.count == 1) bindings.types[0] = source->types[0];
            }
        }
        VLexer argument = p->lex;
        if (owner.len && argument.token.kind == '(') v_advance(&argument);
        VType expected = expected_expression_type(p);
        if (!infer_call_bindings(p, generic, argument, &bindings, expected, 0, NULL, 0))
            cf_die(name.line, "V: generic function '%.*s' requires type arguments", CF_STR_FMT(name.text));
    }
    for (uint32_t i = 0; i < g_cf.core_count; i++) {
        const VFunction *function = &functions[i];
        if (function->generic == index + 1 && function->receiver == receiver &&
            !memcmp(type_bindings.data[function->bindings - 1].types, bindings.types,
                    bindings.params.count * sizeof(*bindings.types)) &&
            !memcmp(type_bindings.data[function->bindings - 1].callback_sources, bindings.callback_sources,
                    bindings.params.count * sizeof(*bindings.callback_sources))) return (int)i;
    }
    VLexer after = p->lex;
    uint16_t file = p->file, caller_bindings = p->bindings;
    const char *path = g_cf.diagnostic_file;
    uint16_t binding_id = save_type_bindings(&bindings, name.line);
    check_type_constraints(p, &bindings, generic->file, binding_id, name.line);
    p->bindings = binding_id;
    p->lex = generic->declaration;
    p->file = generic->file;
    g_cf.diagnostic_file = p->program->files[p->file].path;
    uint16_t id = register_function(p, generic->public, generic->attrs, (uint16_t)(index + 1));
    if (functions[id].receiver != receiver)
        cf_die(name.line, "V: generic receiver does not match the method declaration");
    p->lex = after;
    p->file = file;
    p->bindings = caller_bindings;
    g_cf.diagnostic_file = path;
    return id;
}

#include "directives.inc"

static void register_global_collection_initializer(VParser *p, VGlobal *global) {
    VLexer expression = p->lex;
    bool constructor = kind(p) == V_NAME || fixed_array_type_followed_by(expression, '{');
    if (peek(p) == ']') {
        VLexer after = expression;
        v_advance(&after);
        int at = after.token.line;
        v_advance(&after);
        constructor = after.token.line == at && type_starts(after.token.kind);
    }
    if (constructor) {
        if (p->declaring_records) {
            skip_alias_target(p);
        } else {
            VType type = parse_type(p);
            if (global->type && underlying(global->type) != type)
                cf_die(global->line, "V: global collection initializer must match the declared type");
            if (!global->type) global->type = type;
        }
        if (kind(p) != '{') cf_die(line(p), "V: expected '{' after global collection type");
        bool empty = peek(p) == '}';
        if (!v_skip_group(&p->lex, '{'))
            cf_die(global->line, "V: unterminated global collection initializer");
        if (empty) return;
    } else {
        if (!v_skip_group(&p->lex, '['))
            cf_die(global->line, "V: unterminated global array literal");
        take(p, '!');
    }
    global->expression = expression;
}

static VToken cinit_name(VParser *p, const char *what) {
    VToken prefix = expect(p, V_NAME, "'C' in a C initializer");
    if (!cf_str_eq(prefix.text, CF_STR_LIT("C")))
        cf_die(prefix.line, "V: expected a C-qualified %s", what);
    expect(p, '.', "'.' after C");
    VToken name = expect(p, V_NAME, what);
    if (!c_symbol(name.text)) cf_die(name.line, "V: invalid C identifier");
    return name;
}

static bool global_address_initializer(VLexer *lex) {
    if (lex->token.kind != '&') return false;
    VLexer after = *lex;
    v_advance(&after);
    /* In &map[K]V{} the brackets belong to the type, not a subscript. */
    if (after.token.kind == V_NAME && cf_str_eq(after.token.text, CF_STR_LIT("map"))) return false;
    VToken root;
    bool field = false;
    if (!scan_address_path(&after, &root, &field, 0) || after.token.kind == '{') return false;
    *lex = after;
    return true;
}

static bool global_call_initializer(VLexer lex) {
    if (lex.token.kind != V_NAME || constant_cast_type(lex.token)) return false;
    v_advance(&lex);
    return lex.token.kind == '(' || type_application_followed_by(lex, '(');
}

static void register_global(VParser *p, bool cinit, bool c_extern) {
    /* An optional `volatile` may precede the name (Vinix's Limine request
     * globals use `@[cinit] __global ( volatile name = ... )`). */
    bool volatile_global = false;
    if (kind(p) == V_NAME && cf_str_eq(token(p).text, CF_STR_LIT("volatile"))) {
        volatile_global = true;
        v_advance(&p->lex);
    }
    /* `@[c_extern] __global C.symbol Type`: the object lives outside this
     * program (lwIP/uACPI state in Vinix); register a reference to it. */
    if (c_extern) {
        if (cinit) cf_die(line(p), "V: c_extern and cinit attributes cannot combine on a global");
        VToken symbol = cinit_name(p, "extern variable name");
        VType type = 0;
        if (p->declaring_records) skip_alias_target(p);
        else type = parse_type(p);
        if (kind(p) == '=') cf_die(line(p), "V: c_extern global '%.*s' cannot have an initializer",
                                  CF_STR_FMT(symbol.text));
        if (!p->declaring_records) {
            if (find_global(current_module(p), symbol.text))
                cf_die(symbol.line, "V: duplicate global '%.*s'", CF_STR_FMT(symbol.text));
            VGlobal *data = V_RESERVE(globals, globals.count + 1, symbol.line,
                                      "V: cannot allocate global variables");
            data[globals.count++] = (VGlobal){.name = symbol.text, .line = symbol.line, .file = p->file,
                                              .module = current_module(p), .type = type,
                                              .volatile_cell = volatile_global, .c_extern = true};
        }
        return;
    }
    /* `__global C.Name &Type` and `__global C.Name = C.init` spell the
     * C-qualified type where a V global spells its name. Rewind so the C
     * token reaches parse_type, then read the real name. */
    VLexer before = p->lex;
    VToken name = expect(p, V_NAME, "a global variable name");
    bool c_typed_global = !cinit && cf_str_eq(name.text, CF_STR_LIT("C")) && kind(p) == '.';
    if (c_typed_global) {
        p->lex = before;
        VType type = parse_type(p);
        name = expect(p, V_NAME, "a global variable name");
        VGlobal cglobal = {.name = name.text, .line = name.line, .file = p->file,
                           .module = current_module(p), .type = type};
        if (!p->declaring_records) {
            if (find_global(cglobal.module, name.text))
                cf_die(name.line, "V: duplicate global '%.*s'", CF_STR_FMT(name.text));
            VGlobal *data = V_RESERVE(globals, globals.count + 1, name.line,
                                      "V: cannot allocate global variables");
            data[globals.count++] = cglobal;
        }
        return;
    }
    VGlobal global = {.name = name.text, .line = name.line, .file = p->file, .module = current_module(p),
                      .volatile_cell = volatile_global};
    if (cinit && kind(p) != '=') {
        global.c_type = cinit_name(p, "type name");
        expect(p, '=', "'=' in a C-initialized global");
        global.c_initializer = cinit_name(p, "initializer name");
        if (!p->declaring_records) global.type = pointer_tag(global.c_type, 1, true, VT_VOID);
    } else {
        bool result = line(p) == name.line && take(p, '!');
        bool typed = result || (line(p) == name.line && type_starts(kind(p)));
        if (typed) {
            global.shared = kind(p) == V_NAME && cf_str_eq(token(p).text, CF_STR_LIT("shared"));
            if (global.shared) v_advance(&p->lex);
            if (p->declaring_records) skip_alias_target(p);
            else {
                global.type = parse_type(p);
                if (result) global.type = result_tag(global.type, name.line);
            }
        }
        if (take(p, '=')) {
            VLexer initializer = p->lex;
            if (global_address_initializer(&p->lex)) {
                global.expression = initializer;
                /* &Type(args) leaves the lexer at the call suffix; consume
                 * it so the next __global entry is not mistaken for it. */
                skip_initializer_suffix(p, name.line);
            } else if (kind(p) == '[' || (kind(p) == V_NAME && cf_str_eq(token(p).text, CF_STR_LIT("map")) && peek(p) == '[')) {
                register_global_collection_initializer(p, &global);
            } else if (take(p, V_MATCH)) {
                global.expression = initializer;
                skip_branch_condition(p);
                skip_block(&p->lex);
                skip_initializer_suffix(p, name.line);
            } else if (kind(p) == '&' && peek(p) == '[') {
                global.expression = initializer;
                v_advance(&p->lex);
                if (peek(p) == ']' || fixed_array_type_followed_by(p->lex, '{')) {
                    skip_alias_target(p);
                    skip_block(&p->lex);
                } else {
                    if (!v_skip_group(&p->lex, '[')) cf_die(name.line, "V: unterminated global array literal");
                    take(p, '!');
                }
                skip_initializer_suffix(p, name.line);
            } else if (kind(p) == '&' && peek(p) == '(') {
                global.expression = p->lex;
                v_advance(&p->lex);
                skip_initializer_suffix(p, name.line);
            } else if (kind(p) == V_UNSAFE) {
                global.expression = p->lex;
                v_advance(&p->lex);
                skip_block(&p->lex);
                if (!p->lex.newline_before && (kind(p) == '+' || kind(p) == '-')) {
                    v_advance(&p->lex);
                    p->scanning_static = true;
                    parse_static_value(p, name.text);
                    p->scanning_static = false;
                }
            } else if (!typed && kind(p) == '?') {
                if (p->declaring_records) skip_alias_target(p);
                else global.type = parse_type(p);
                expect(p, '(', "'(' in global option initializer");
                VToken none = expect(p, V_NAME, "none as a global option initializer");
                if (!cf_str_eq(none.text, CF_STR_LIT("none")))
                    cf_die(none.line, "V: expected none as a global option initializer");
                expect(p, ')', "')' after none");
                global.initial.type = VT_NONE;
            } else if (typed && kind(p) == V_NAME && cf_str_eq(token(p).text, CF_STR_LIT("none"))) {
                v_advance(&p->lex);
                if (result) global.expression = initializer;
                else global.initial.type = VT_NONE;
            } else if (kind(p) == '{') {
                global.expression = initializer;
                skip_block(&p->lex);
            } else if (kind(p) == V_FN) {
                global.expression = initializer;
                skip_alias_target(p);
                skip_block(&p->lex);
            } else if (global_call_initializer(p->lex)) {
                VLexer start = p->lex;
                VToken target = expect(p, V_NAME, "a global initializer");
                bool direct = kind(p) == '(' && peek(p) == ')';
                if (!v_skip_group(&p->lex, kind(p)))
                    cf_die(name.line, "V: unterminated global initializer");
                if (direct && ends_expression(kind(p))) global.initializer = target;
                else {
                    global.expression = start;
                    skip_initializer_suffix(p, name.line);
                }
            } else {
                VLexer expr = p->lex;
                p->scanning_static = true;
                VStaticValue scanned = parse_static_value(p, name.text);
                p->scanning_static = false;
                if (!result && scanned.type && scanned.type != VT_STRING) {
                    p->lex = expr;
                    global.initial = parse_static_value(p, name.text);
                } else {
                    global.expression = expr;
                    if (!p->lex.newline_before) skip_initializer_suffix(p, name.line);
                }
            }
        } else if (!typed) {
            cf_die(name.line, "V: a global needs a type or an initializer");
        }
    }
    if (p->declaring_records) {
        if (global.initial.type && !global.expression.token.kind && !global.initializer.kind) {
            VLiteralGlobal *entry = V_RESERVE(literal_globals, literal_globals.count + 1, name.line,
                                              "V: cannot allocate global variables");
            entry[literal_globals.count++] = (VLiteralGlobal){global.module, name.text, global.initial};
        }
        return;
    }
    if (find_global(global.module, name.text))
        cf_die(name.line, "V: duplicate global '%.*s'", CF_STR_FMT(name.text));
    VGlobal *data = V_RESERVE(globals, globals.count + 1, name.line, "V: cannot allocate global variables");
    data[globals.count++] = global;
}

/* The first statement starts an implicit main extending to EOF. Keep the
 * original source positions and use the ordinary function body passes. */
static void register_script(VParser *p) {
    VToken first = token(p);
    if (g_cf.main_core_id >= 0)
        cf_die(first.line, "V: cannot use script statements with an explicit main");
    VLexer body = {.next = first.text.ptr, .token = {cf_str(first.text.ptr, 0), '{', first.line},
                   .close_script = true};
    p->lex = body;
    skip_declared_body(p);
    if (p->lex.close_script || kind(p)) cf_die(line(p), "V: unexpected '}' in script");
    if (p->declaring_records) return;

    if (g_cf.core_count == MAX_CORES) cf_die(first.line, "V: too many functions for the script entry point");
    uint32_t id = g_cf.core_count++;
    IPCore *core = &g_cf.cores[id];
    cf_reset_core(core);
    strcpy(core->name, "main");
    core->ret_type = abi_type(VT_INT);
    functions[id] = (VFunction){.name = CF_STR_LIT("main"), .name_line = first.line,
                                .body = body, .file = p->file, .result = VT_VOID};
    index_function(id);
    g_cf.main_core_id = (int32_t)id;
}

static void register_declarations(VParser *p, bool allow_script) {
    while (kind(p) && kind(p) != '}') {
        if (kind(p) == V_CT_EVAL && peek(p) == '(') {
            /* Evaluate once, after all modules and forward callees are known. */
            if (!p->declaring_records) {
                VComptimeStatement *items = V_RESERVE(comptime_statements, comptime_statements.count + 1,
                                                       line(p), "V: cannot collect compile-time statements");
                items[comptime_statements.count++] = (VComptimeStatement){p->lex, p->file};
            }
            v_advance(&p->lex);
            if (!v_skip_group(&p->lex, '(')) cf_die(line(p), "V: unterminated $comptime call");
            take(p, ';');
            continue;
        }
        if (kind(p) == V_IMPORT) {
            v_skip_imports(&p->lex);
            continue;
        }
        if (take(p, V_CT_MATCH)) {
            comptime_match(p, NULL, true);
            continue;
        }
        if (take(p, V_CT_IF)) {
            comptime_control(p, NULL, true);
            continue;
        }
        if (kind(p) == '#') {
            register_directive(p);
            continue;
        }
        VLexer attributes = p->lex;
        VAttributes attrs = declaration_attributes(p);
        if (take(p, V_MODULE)) {
            VToken module = expect(p, V_NAME, "a module name");
            if (!cf_str_eq(module.text, p->program->modules[current_module(p)].name))
                cf_die(module.line, "V: conflicting module name");
            continue;
        }
        /* `@[use_once]` may sit before a C directive, which carries the
         * declaration itself. Its metadata has no meaning for the netlist. */
        if (kind(p) == '#') {
            register_directive(p);
            continue;
        }
        bool public = take(p, V_PUB);
        if (kind(p) == V_NAME && cf_str_eq(token(p).text, CF_STR_LIT("comptime")) && peek(p) == V_FN) {
            v_advance(&p->lex);
            attrs.comptime = true;
        }
        bool foreign = foreign_declaration(p->lex);
        bool foreign_record = foreign_record_declaration(p->lex);
        bool global = kind(p) == V_NAME && cf_str_eq(token(p).text, CF_STR_LIT("__global"));
        if (attrs.params && kind(p) != V_STRUCT)
            cf_die(line(p), "V: params attribute requires a struct");
        if (attrs.noinit && kind(p) != V_STRUCT)
            cf_die(line(p), "V: noinit attribute requires a struct");
        if (attrs.layout.size && (foreign_record || kind(p) != V_STRUCT))
            cf_die(line(p), "V: size applies to non-empty, non-generic V structs");
        if (attrs.layout.pack && kind(p) != V_STRUCT && kind(p) != V_UNION)
            cf_die(line(p), "V: pack attribute requires a struct or union");
        if (attrs.layout.alignment && (foreign_record || (kind(p) != V_STRUCT && kind(p) != V_UNION)))
            cf_die(line(p), "V: aligned attribute requires a V struct or union");
        if (attrs.heap && kind(p) != V_STRUCT && kind(p) != V_INTERFACE)
            cf_die(line(p), "V: heap attribute requires a struct or interface");
        if (attrs.flag && kind(p) != V_ENUM)
            cf_die(line(p), "V: flag attribute requires an enum");
        if (attrs.allow_multiple_enum_values && kind(p) != V_ENUM)
            cf_die(line(p), "V: _allow_multiple_values attribute requires an enum");
        if (attrs.json_as_number && kind(p) != V_ENUM)
            cf_die(line(p), "V: json_as_number attribute requires an enum");
        if (attrs.c_typedef && !foreign_record)
            cf_die(line(p), "V: typedef attribute requires a foreign C struct");
        if (attrs.cinit && !global)
            cf_die(line(p), "V: cinit attribute requires a global variable");
        bool type_declaration = kind(p) == V_NAME && cf_str_eq(token(p).text, CF_STR_LIT("type"));
        if (attrs.markused && kind(p) != V_CONST && kind(p) != V_STRUCT && kind(p) != V_FN && !type_declaration && !global)
            cf_die(line(p), "V: markused requires a constant, struct, type, function, or global declaration");
        if (attrs.c_extern && !foreign && !global)
            cf_die(line(p), "V: c_extern is currently supported on C functions and globals");
        if (attrs.c_name.len && !foreign)
            cf_die(line(p), "V: c attribute is currently supported on C functions");
        if (attrs.noalloc && kind(p) != V_FN)
            cf_die(line(p), "V: noalloc requires a function");
        if (attrs.nosuspend && !foreign)
            cf_die(line(p), "V: nosuspend is currently supported on C declarations");
        if (attrs.noreturn && kind(p) != V_FN)
            cf_die(line(p), "V: noreturn attribute requires a function");
        if (attrs.trusted && kind(p) != V_FN)
            cf_die(line(p), "V: trusted attribute requires a function");
        if ((foreign || kind(p) != V_FN) &&
            ((attrs.export_name.len && !global) || attrs.inline_hint || attrs.no_inline || attrs.direct_array_access ||
             attrs.unsafe_call || attrs.manualfree || attrs.no_profile || attrs.no_trace ||
             attrs.conditional || attrs.ignore_overflow || attrs.comptime || (kind(p) != V_INTERFACE && kind(p) != V_ENUM &&
             kind(p) != V_STRUCT &&
             (attrs.deprecated.present || attrs.deprecated.deadline.len))))
            cf_die(line(p), "V: function attributes require a V function");
        if (foreign) register_foreign(p, attrs.c_extern, attrs.noreturn, attrs.c_name);
        else if (foreign_record) register_foreign_record(p, attrs.c_typedef);
        else if (type_declaration) {
            v_advance(&p->lex);
            register_alias(p, public, attrs.metadata);
        }
        else if (take(p, V_ENUM)) register_enum(p, public, attrs.flag, attrs.allow_multiple_enum_values, attributes);
        else if (take(p, V_INTERFACE)) register_interface(p, public, attrs.heap, attrs.metadata);
        else if (take(p, V_CONST)) register_constant(p, public, attrs.markused);
        else if (global) {
            v_advance(&p->lex);
            if (take(p, '(')) {
                while (!take(p, ')')) register_global(p, attrs.cinit, attrs.c_extern);
            } else {
                register_global(p, attrs.cinit, attrs.c_extern);
            }
        }
        else if ((kind(p) == V_STRUCT || kind(p) == V_UNION) && p->declaring_records)
            register_record(p, public, attrs.params, attrs.noinit, attrs.heap, attrs.layout, attrs.metadata);
        else if (kind(p) == V_FN && register_comptime_function(p, public, attrs.comptime, attrs.inactive)) {
            continue;
        }
        else if (kind(p) == V_FN && !p->declaring_records) {
            if (!register_generic_function(p, public, attrs)) register_function(p, public, attrs, 0);
        }
        else if (kind(p) == V_FN) skip_function_body(p);
        else if (kind(p) == V_STRUCT || kind(p) == V_UNION) {
            while (kind(p) && kind(p) != '{' && kind(p) != '}') v_advance(&p->lex);
            if (kind(p) != '{') cf_die(line(p), "V: expected a declaration body");
            skip_block(&p->lex);
        } else if (allow_script && attributes.token.text.ptr == token(p).text.ptr) {
            register_script(p);
        } else {
            cf_die(line(p), "V: expected a function, type, or constant declaration");
        }
    }
}

/* A shorthand lambda gets its ABI from the destination callback. Omitted
 * trailing parameters still occupy their normal argument slots. */
static VCallback lambda_signature(VParser *p, VType expected, CfStr *names) {
    VCallback signature = *callback_of(expected);
    if (signature.variadic) cf_die(line(p), "V: variadic lambda parameters are unsupported");
    for (unsigned i = 0; i < signature.count; i++) names[i] = CF_STR_LIT("_");
    if (!take(p, V_OR)) {
        expect(p, '|', "'|' before lambda parameters");
        unsigned i = 0;
        do {
            if (i == signature.count) cf_die(line(p), "V: too many lambda parameters");
            /* The callback type determines which arguments are passed by reference. */
            take(p, V_MUT);
            names[i++] = expect(p, V_NAME, "a lambda parameter name").text;
        } while (take(p, ','));
        expect(p, '|', "'|' after lambda parameters");
    }
    return signature;
}

static uint16_t register_function_literal(VParser *p, int at, VType expected) {
    bool shorthand = expected && !take(p, V_FN);
    uint32_t capture_start = (uint32_t)closure_captures.count;
    uint32_t capture_alignment = 8;
    const VComptimeField *bindings = NULL;
    uint32_t capture_size = read_closure_captures(p, capture_start, &capture_alignment, &bindings);
    uint16_t capture_count = (uint16_t)(closure_captures.count - capture_start);
    /* A closure in a specialized function can list the enclosing type
     * parameters after its captures. They need no runtime storage. */
    if (take(p, '[')) {
        VTypeParams types = type_parameter_names(p);
        for (uint8_t i = 0; i < types.count; i++) {
            if (!bound_type(p, types.names[i]) || types.constraints[i].token.kind)
                cf_die(at, "V: expected a bound closure type parameter '%.*s'", CF_STR_FMT(types.names[i]));
        }
    }
    CfStr names[MAX_CALL_ARGS + 1] = {0};
    VParameterMask references = {0}, shared_params = {0};
    VCallback signature = shorthand ? lambda_signature(p, expected, names + 1)
                                   : parse_callback_signature(p, names + 1, false, &references, &shared_params);
    if (!shorthand && kind(p) != '{') cf_die(line(p), "V: expected a callback body");
    if (expected && !shorthand && !signature.variadic) {
        const VCallback *target = callback_of(expected);
        if (!signature.result && result_type(target->result) && !result_payload_type(target->result))
            signature.result = target->result;
        /* Keep the explicit prefix for type checking. Omitted arguments must
         * precede hidden result owners and closure captures in the ABI. */
        while (!target->variadic && signature.count < target->count) {
            unsigned i = signature.count++;
            names[i + 1] = CF_STR_LIT("_");
            signature.params[i] = target->params[i];
            if (parameter_bit(target->mutable_params, i)) set_parameter_bit(&signature.mutable_params, i);
        }
    }
    if (g_cf.core_count == MAX_CORES) cf_die(at, "V: too many functions");
    uint32_t id = g_cf.core_count++;
    IPCore *core = &g_cf.cores[id];
    cf_reset_core(core);
    snprintf(core->name, sizeof(core->name), ".Lcf_v_lambda_%u", id);
    core->is_static = true;
    uint8_t hidden = indirect_result(signature.result);
    bool owns = owns_array_result(signature.result);
    core->ret_type = abi_type(hidden ? VT_VOID : signature.result);
    unsigned native_count = signature.count + hidden + owns + (capture_count != 0);
    if (native_count > MAX_CALL_ARGS) cf_die(at, "V: too many closure parameters");
    core->num_params = (uint8_t)native_count;
    core->param_offset = cf_reserve_param_types(core->num_params);
    if (hidden) g_cf.param_types[core->param_offset] = abi_type(signature.result);
    for (uint8_t i = 0; i < signature.count; i++) {
        VType type = signature.params[i];
        if (parameter_bit(signature.mutable_params, i) && uses_mutable_cell(type)) type = VT_POINTER;
        g_cf.param_types[core->param_offset + hidden + i] = abi_type(type);
    }
    if (owns) g_cf.param_types[core->param_offset + hidden + signature.count] = abi_type(VT_POINTER);
    if (capture_count) g_cf.param_types[core->param_offset + native_count - 1] = abi_type(VT_POINTER);
    core->body_param_offset = cf_save_body_params(names + (hidden ? 0 : 1), core->num_params);
    VFunction *function = &functions[id];
    *function = (VFunction){.name = cf_str_cstr(core->name), .body = p->lex, .file = p->file,
                            .result = signature.result, .param_count = signature.count,
                            .capture_start = capture_start, .capture_size = capture_size,
                            .capture_alignment = capture_alignment,
                            .capture_count = capture_count, .comptime_captures = bindings,
                            .reference_params = references, .shared_params = shared_params,
                            .mutable_params = signature.mutable_params, .variadic = signature.variadic,
                            .bindings = p->bindings};
    memcpy(function->params, signature.params, signature.count * sizeof(*signature.params));
    if (shorthand) {
        /* Leave the argument or field separator for the enclosing parser. */
        while (kind(p) && kind(p) != ',' && kind(p) != ')' && kind(p) != '}' && kind(p) != ']') {
            if (kind(p) == V_NAME && peek(p) == ':') break;
            if (kind(p) == '(' || kind(p) == '[' || kind(p) == '{') {
                if (!v_skip_group(&p->lex, kind(p))) cf_die(at, "V: unterminated lambda body");
            } else v_advance(&p->lex);
        }
        function->expression_end = token(p).text.ptr;
        if (function->body.token.text.ptr == function->expression_end) cf_die(at, "V: expected a lambda body");
    } else skip_block(&p->lex);
    return (uint16_t)id;
}

static VValue parse_function_literal(VParser *p, int at, VType expected) {
    uint16_t outer = p->bindings;
    if (!outer && alias_type(expected) && alias_of(expected)->bindings)
        p->bindings = alias_of(expected)->bindings;
    uint16_t id = register_function_literal(p, at, expected);
    p->bindings = outer;
    VValue code = function_reference(p, id, (VToken){functions[id].name, V_FN, at});
    return capture_closure(p, &functions[id], code, at);
}
