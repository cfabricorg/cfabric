/* Type annotations and native ABI types. */
static uint8_t parse_type(TsParser *p, bool allow_void, bool native_spec, bool allow_int32);
static uint8_t parse_type_elem(TsParser *p, bool allow_void, bool native_spec, bool allow_int32,
                               uint8_t *elem_out);

/* An import("path").Name in an erased declaration has no runtime edge.
 * Skip delimiters without the executable body's reference discovery. */
static void skip_type_group(TsParser *p, int open, int close) {
    expect(p, open, open == '{' ? "'{' before members" : "'(' before parameters");
    unsigned depth = 1;
    while (p->lex.token.kind) {
        int kind = p->lex.token.kind;
        if (kind == open) depth++;
        if (kind == close && !--depth) break;
        advance(&p->lex);
    }
    expect(p, close, close == '}' ? "'}' after members" : "')' after parameters");
}

/* A declaration like Array<Array<bigint>>=[] ends its type immediately
 * before '='. Consume just one '>' and lex the suffix in its own context. */
static void close_type_arguments(TsParser *p) {
    if (*p->lex.token.text.ptr != '>')
        ts_die(p->lex.token.line, "expected '>' after type arguments");
    p->lex.next = p->lex.token.text.ptr + 1;
    advance(&p->lex);
}

/* Look past generic parameters without consuming relational operators
 * following an identifier such as async. The parser validates the types. */
static bool generic_parameters_ahead(TsLexer *lex) {
    unsigned depth = 1, braces = 0;
    advance(lex);
    while (lex->token.kind) {
        int kind = lex->token.kind;
        if (kind == '{') braces++;
        if (kind == '}') {
            if (!braces) return false;
            braces--;
        }
        if (!braces && (kind == ';' || kind == TS_AND || kind == TS_OR ||
                        kind == '+' || kind == '/' || kind == '*' || kind == '%')) return false;
        if (lex->token.kind == '<') depth++;
        if (lex->token.kind == '>' || lex->token.kind == TS_SHR || lex->token.kind == TS_USHR) {
            unsigned count = lex->token.text.len;
            if (count > depth) return false;
            depth -= count;
        }
        advance(lex);
        if (!depth) return lex->token.kind == '(';
    }
    return false;
}

static void erased_type_arguments(TsParser *p) {
    if (!take(p, '<')) return;
    bool saved = p->syntax_only;
    p->syntax_only = true;
    enter(p);
    do { parse_type(p, true, false, false); } while (take(p, ',') && *p->lex.token.text.ptr != '>');
    close_type_arguments(p);
    p->depth--;
    p->syntax_only = saved;
}

static void call_type_arguments(TsParser *p) {
    if (p->lex.token.kind != '<') return;
    TsLexer look = p->lex;
    if (generic_parameters_ahead(&look)) erased_type_arguments(p);
}

static void definite_assignment(TsParser *p) {
    if (p->lex.token.kind == '!' && peek_kind(p) == ':') advance(&p->lex);
}

static void assertion_type(TsParser *p) {
    if (!take(p, TS_CONST)) parse_type(p, false, false, false);
    close_type_arguments(p);
}

/* Type parameters are lexical. Keep their source names for lowering the
 * body and any callbacks later, without changing unrelated scalar ABIs. */
typedef struct {
    CfStr name;
    uint32_t outer;
} TsTypeParam;
static TsTypeParam type_params[MAX_CORES];
static uint32_t type_param_count;
static TsToken forward_types[MAX_CORES];

static void type_parameters(TsParser *p, bool bind) {
    if (!take(p, '<')) return;
    bool syntax = p->syntax_only;
    p->syntax_only = true;
    do {
        TsToken name = name_token(p);
        if (bind) {
            if (type_param_count == MAX_CORES)
                ts_die(name.line, "too many type parameters");
            type_params[type_param_count] = (TsTypeParam){name.text, p->type_params};
            p->type_params = ++type_param_count;
        }
        if (take(p, TS_EXTENDS)) parse_type(p, false, false, false);
        if (take(p, '=')) parse_type(p, false, false, false);
    } while (take(p, ',') && *p->lex.token.text.ptr != '>');
    close_type_arguments(p);
    p->syntax_only = syntax;
}

/* An overload signature contributes no runtime binding. Only erase it
 * when another declaration with the same name immediately follows. */
static bool take_overload(TsParser *p, TsToken name) {
    if (p->lex.token.kind != '(' && p->lex.token.kind != '<') return false;
    TsLexer saved = p->lex;
    bool syntax = p->syntax_only;
    p->syntax_only = true;
    type_parameters(p, false);
    skip_type_group(p, '(', ')');
    if (take(p, ':')) parse_type(p, true, false, false);
    p->syntax_only = syntax;
    if (take(p, ';')) {
        TsLexer next = p->lex;
        if (next.token.kind == TS_EXPORT) advance(&next);
        if (next.token.kind == TS_FUNCTION) {
            advance(&next);
            if (cf_str_eq(next.token.text, name.text)) return true;
        }
    }
    p->lex = saved;
    return false;
}

/* Bit 0 selects sets, bit 1 selects weak keys. */
static int collection_kind(CfStr name) {
    if (cf_str_eq(name, CF_STR_LIT("Map"))) return 0;
    if (cf_str_eq(name, CF_STR_LIT("Set"))) return 1;
    if (cf_str_eq(name, CF_STR_LIT("WeakMap"))) return 2;
    if (cf_str_eq(name, CF_STR_LIT("WeakSet"))) return 3;
    return -1;
}

static void collection_type_arguments(TsParser *p, int kind) {
    if (!take(p, '<')) return;
    enter(p);
    parse_type(p, false, false, false);
    if (!(kind & 1)) {
        expect(p, ',', "',' before map value type");
        parse_type(p, false, false, false);
    }
    close_type_arguments(p);
    p->depth--;
}

static bool error_name(CfStr name) {
    return cf_str_eq(name, CF_STR_LIT("Error")) || cf_str_eq(name, CF_STR_LIT("TypeError")) ||
           cf_str_eq(name, CF_STR_LIT("ReferenceError")) || cf_str_eq(name, CF_STR_LIT("RangeError")) ||
           cf_str_eq(name, CF_STR_LIT("SyntaxError")) || cf_str_eq(name, CF_STR_LIT("URIError"));
}

static uint8_t type_atom(TsParser *p, bool allow_void, bool native_spec, bool allow_int32) {
    TsToken tok = p->lex.token;
    if (allow_void && take(p, TS_VOID)) return TY_VOID;
    if (!native_spec && take(p, TS_THIS)) return TS_TYPE_ANY;
    if (!native_spec && take(p, TS_TEMPLATE_HEAD)) {
        enter(p);
        do { parse_type(p, false, false, false); } while (take(p, TS_TEMPLATE_MIDDLE));
        expect(p, TS_TEMPLATE_END, "'}' in template literal type");
        p->depth--;
        return TS_TYPE_STRING;
    }
    if (!native_spec && tok.kind == TS_TEMPLATE_END && *tok.text.ptr == '`') {
        advance(&p->lex);
        return TS_TYPE_STRING;
    }
    if (!native_spec && peek_kind(p) == TS_NAME && take_word(p, CF_STR_LIT("infer"))) {
        name_token(p);
        return TS_TYPE_ANY;
    }
    if (!native_spec && take(p, TS_TYPEOF)) {
        if (take(p, TS_IMPORT)) {
            expect(p, '(', "'(' after typeof import");
            expect(p, TS_STRING, "module path in import type");
            expect(p, ')', "')' after import type");
        } else if (!take(p, TS_THIS)) name_token(p);
        while (take(p, '.')) name_token(p);
        erased_type_arguments(p);
        return TS_TYPE_ANY;
    }
    if (!native_spec && take_word(p, CF_STR_LIT("keyof"))) {
        enter(p);
        type_atom(p, false, false, false);
        p->depth--;
        return TS_TYPE_ANY;
    }
    if (!native_spec && tok.kind == '<') {
        enter(p);
        bool syntax = p->syntax_only;
        p->syntax_only = true;
        syntax_parameters(p);
        expect(p, TS_ARROW, "'=>' after generic function parameters");
        parse_type(p, true, false, false);
        p->syntax_only = syntax;
        p->depth--;
        return TS_TYPE_ANY;
    }
    if (!native_spec && tok.kind == '(') {
        enter(p);
        TsLexer start = p->lex;
        /* In a grouped function return type the following arrow belongs
         * to the enclosing expression, not to the parameter list. */
        bool grouped = peek_kind(p) == '(';
        skip_type_group(p, '(', ')');
        uint8_t result = TS_TYPE_ANY;
        if (!grouped && take(p, TS_ARROW)) {
            /* The callback's own signature is lowered at its declaration.
             * Its annotation may name interfaces declared later in the file. */
            bool syntax = p->syntax_only;
            p->syntax_only = true;
            parse_type(p, true, false, false);
            p->syntax_only = syntax;
        } else {
            p->lex = start;
            advance(&p->lex);
            result = parse_type(p, allow_void, false, false);
            expect(p, ')', "')' after parenthesized type");
        }
        p->depth--;
        return result;
    }
    if (!native_spec && take(p, '[')) {
        enter(p);
        while (p->lex.token.kind != ']') {
            bool rest = take(p, TS_SPREAD);
            bool named = false;
            if (p->lex.token.kind == TS_NAME) {
                TsLexer saved = p->lex;
                advance(&p->lex);
                if (!rest) take(p, '?');
                named = take(p, ':');
                if (!named) p->lex = saved;
            }
            parse_type(p, false, false, false);
            if (!named && !rest) take(p, '?');
            if (!take(p, ',')) break;
        }
        expect(p, ']', "']' after tuple type");
        p->depth--;
        return TS_TYPE_ANY;
    }
    if (!native_spec && tok.kind == '{') {
        if (p->syntax_only) syntax_members(p);
        else skip_type_group(p, '{', '}');
        return TS_TYPE_ANY;
    }
    if (!native_spec && take(p, TS_IMPORT)) {
        expect(p, '(', "'(' after import in type");
        expect(p, TS_STRING, "module path in import type");
        expect(p, ')', "')' after import type");
        while (take(p, '.')) name_token(p);
        return TS_TYPE_ANY;
    }
    if (!native_spec) {
        if (take(p, '-')) {
            if (take(p, TS_BIGINT)) return TS_TYPE_BIGINT;
            expect(p, TS_NUM, "a numeric literal after '-' in a type");
            return TY_F64;
        }
        if (take(p, TS_UNDEFINED) || take(p, TS_NULL)) return TS_TYPE_ANY;
        if (take(p, TS_STRING)) return TS_TYPE_STRING;
        if (take(p, TS_NUM)) return TY_F64;
        if (take(p, TS_BIGINT)) return TS_TYPE_BIGINT;
        if (take(p, TS_TRUE) || take(p, TS_FALSE)) return TY_BOOL;
    }
    if (take(p, TS_NAME)) {
        if (p->syntax_only) {
            while (take(p, '.')) name_token(p);
            if (take(p, '<')) {
                enter(p);
                do { parse_type(p, true, false, false); } while (take(p, ',') && *p->lex.token.text.ptr != '>');
                close_type_arguments(p);
                p->depth--;
            }
            return TS_TYPE_ANY;
        }
        if (!native_spec)
            for (uint32_t i = p->type_params; i; i = type_params[i-1].outer)
                if (cf_str_eq(tok.text, type_params[i-1].name)) return TS_TYPE_ANY;
        if (cf_str_eq(tok.text, CF_STR_LIT("number"))) return TY_F64;
        if (cf_str_eq(tok.text, CF_STR_LIT("boolean"))) return TY_BOOL;
        if (cf_str_eq(tok.text, CF_STR_LIT("string"))) return TS_TYPE_STRING;
        if (!native_spec && cf_str_eq(tok.text, CF_STR_LIT("bigint"))) return TS_TYPE_BIGINT;
        const TsBinding *binding = find_binding(p->file, tok.text);
        if (binding && binding->kind == TS_HANDLE_TYPE) return TS_TYPE_HANDLE;
        if (!native_spec) {
            if (!binding && cf_str_eq(tok.text, CF_STR_LIT("NodeJS")) && take(p, '.')) {
                TsToken key = name_token(p);
                if (cf_str_eq(key.text, CF_STR_LIT("ProcessEnv")) ||
                    cf_str_eq(key.text, CF_STR_LIT("Platform"))) return TS_TYPE_ANY;
                ts_die(key.line, "unsupported NodeJS type '%.*s'", CF_STR_FMT(key.text));
            }
            if (!binding && cf_str_eq(tok.text, CF_STR_LIT("ReturnType")) && take(p, '<')) {
                /* A named function already has a concrete return ABI. Other
                 * callable types (including indexed access) stay structural. */
                TsLexer start = p->lex;
                uint8_t result = TS_TYPE_ANY;
                if (take(p, TS_TYPEOF) && p->lex.token.kind == TS_NAME && peek_kind(p) == '>') {
                    const TsBinding *fn = find_binding(p->file, p->lex.token.text);
                    if (fn && fn->kind == TS_FUNC) result = g_cf.cores[fn->id].ret_type.base;
                }
                p->lex = start;
                enter(p);
                parse_type(p, false, false, false);
                close_type_arguments(p);
                p->depth--;
                if (result == TS_TYPE_HANDLE)
                    ts_die(tok.line, "NativeHandle requires a direct binding");
                return result == TY_VOID && !allow_void ? TS_TYPE_ANY : result;
            }
            if (!binding && (cf_str_eq(tok.text, CF_STR_LIT("Readonly")) ||
                             cf_str_eq(tok.text, CF_STR_LIT("NonNullable"))) && take(p, '<')) {
                enter(p);
                uint8_t inner = parse_type(p, false, false, false);
                close_type_arguments(p);
                p->depth--;
                if (inner == TS_TYPE_HANDLE)
                    ts_die(tok.line, "NativeHandle requires a direct binding");
                return inner;
            }
            if (binding && binding->kind == TS_TYPE && binding->id) return binding->id;
            if (binding && binding->kind == TS_NAMESPACE && take(p, '.')) {
                TsToken key = name_token(p);
                const TsBinding *item = find_export(binding->id, key.text);
                if (item && item->kind == TS_TYPE && item->id) return item->id;
                if (item && (item->kind == TS_TYPE || item->kind == TS_CLASS_DECL || item->kind == TS_ENUM_OBJECT))
                    return TS_TYPE_ANY;
                ts_die(key.line, "unknown exported type '%.*s'", CF_STR_FMT(key.text));
            }
            int kind = collection_kind(tok.text);
            if (cf_str_eq(tok.text, CF_STR_LIT("ReadonlyMap"))) kind = 0;
            if (cf_str_eq(tok.text, CF_STR_LIT("ReadonlySet"))) kind = 1;
            if (kind >= 0) {
                collection_type_arguments(p, kind);
                return TS_TYPE_ANY;
            }
            bool record = cf_str_eq(tok.text, CF_STR_LIT("Record"));
            bool pair = record || cf_str_eq(tok.text, CF_STR_LIT("Pick")) || cf_str_eq(tok.text, CF_STR_LIT("Omit")) ||
                        (!binding && (cf_str_eq(tok.text, CF_STR_LIT("Extract")) || cf_str_eq(tok.text, CF_STR_LIT("Exclude"))));
            bool promise = cf_str_eq(tok.text, CF_STR_LIT("Promise"));
            if (pair || promise || cf_str_eq(tok.text, CF_STR_LIT("Array")) ||
                cf_str_eq(tok.text, CF_STR_LIT("Partial")) || cf_str_eq(tok.text, CF_STR_LIT("Required")) ||
                cf_str_eq(tok.text, CF_STR_LIT("Iterable")) ||
                cf_str_eq(tok.text, CF_STR_LIT("ReadonlyArray"))) {
                enter(p);
                expect(p, '<', "'<' before type arguments");
                parse_type(p, promise, false, false);
                if (pair) {
                    expect(p, ',', "',' before second type argument");
                    parse_type(p, false, false, false);
                }
                close_type_arguments(p);
                p->depth--;
                return TS_TYPE_ANY;
            }
            bool iterator = cf_str_eq(tok.text, CF_STR_LIT("Generator")) ||
                            cf_str_eq(tok.text, CF_STR_LIT("AsyncGenerator")) ||
                            cf_str_eq(tok.text, CF_STR_LIT("Iterator")) ||
                            cf_str_eq(tok.text, CF_STR_LIT("IterableIterator")) ||
                            cf_str_eq(tok.text, CF_STR_LIT("AsyncIterableIterator"));
            if (iterator && p->lex.token.kind != '<') return TS_TYPE_ANY;
            if ((iterator || (binding && (binding->kind == TS_TYPE || binding->kind == TS_CLASS_DECL))) && take(p, '<')) {
                enter(p);
                do { parse_type(p, true, false, false); } while (take(p, ','));
                close_type_arguments(p);
                p->depth--;
                return TS_TYPE_ANY;
            }
            if (cf_str_eq(tok.text, CF_STR_LIT("DataView")) || cf_str_eq(tok.text, CF_STR_LIT("ArrayBuffer")) ||
                cf_str_eq(tok.text, CF_STR_LIT("RegExpExecArray")) ||
                cf_str_eq(tok.text, CF_STR_LIT("URL")) || cf_str_eq(tok.text, CF_STR_LIT("Buffer")) ||
                cf_str_eq(tok.text, CF_STR_LIT("Function")) || cf_str_eq(tok.text, CF_STR_LIT("ErrorOptions")) || error_name(tok.text) ||
                cf_str_eq(tok.text, CF_STR_LIT("Uint8Array")) || cf_str_eq(tok.text, CF_STR_LIT("RegExp")) ||
                cf_str_eq(tok.text, CF_STR_LIT("object")) || cf_str_eq(tok.text, CF_STR_LIT("any")) ||
                cf_str_eq(tok.text, CF_STR_LIT("never")) || cf_str_eq(tok.text, CF_STR_LIT("unknown")) ||
                (binding && (binding->kind == TS_TYPE || binding->kind == TS_CLASS_DECL ||
                             binding->kind == TS_ENUM_OBJECT))) return TS_TYPE_ANY;
            if (!binding && p->registering) {
                if (p->forward_count == MAX_CORES)
                    ts_die(tok.line, "too many forward type references");
                forward_types[p->forward_count++] = tok;
                return TS_TYPE_ANY;
            }
        }
        if (allow_int32 && cf_str_eq(tok.text, CF_STR_LIT("Int32"))) return TY_I32;
    }
    ts_die(tok.line, "unsupported type '%.*s'", CF_STR_FMT(tok.text));
}

/* Structural types share the boxed representation of objects and JSON.
 * The native module ABI requires a single concrete type. */
static uint8_t parse_type_elem(TsParser *p, bool allow_void, bool native_spec, bool allow_int32,
                               uint8_t *elem_out) {
    if (elem_out) *elem_out = TY_VOID;
    if (native_spec) return type_atom(p, allow_void, true, allow_int32);
    /* A type predicate is a boolean return. Its narrowing target has no ABI. */
    if (allow_void && (p->lex.token.kind == TS_NAME || p->lex.token.kind == TS_THIS)) {
        TsLexer start = p->lex;
        advance(&p->lex);
        if (take_word(p, CF_STR_LIT("is"))) {
            bool syntax = p->syntax_only;
            p->syntax_only = true;
            enter(p);
            parse_type(p, false, false, false);
            p->depth--;
            p->syntax_only = syntax;
            return TY_BOOL;
        }
        p->lex = start;
    }
    uint8_t result = TY_VOID;
    bool compound = take(p, '|') || take(p, '&'), first = true;
    do {
        bool readonly = take_word(p, CF_STR_LIT("readonly"));
        bool tuple = p->lex.token.kind == '[';
        uint8_t type = type_atom(p, allow_void, false, false);
        uint8_t arm_elem = TY_VOID;
        if (type == TS_TYPE_HANDLE && (compound || p->lex.token.kind == '|' ||
                                       p->lex.token.kind == '&' || p->lex.token.kind == '['))
            ts_die(p->lex.token.line, "NativeHandle requires a direct binding");
        if (readonly && !tuple && p->lex.token.kind != '[')
            ts_die(p->lex.token.line, "expected an array type after readonly");
        while (take(p, '[')) {
            if (!take(p, ']')) {
                enter(p);
                parse_type(p, false, false, false);
                expect(p, ']', "']' in indexed access type");
                p->depth--;
            }
            if (type == TY_F64 || type == TY_BOOL || type == TS_TYPE_STRING ||
                type == TS_TYPE_BIGINT)
                arm_elem = type;
            else
                arm_elem = TY_VOID;
            type = TS_TYPE_ANY;
        }
        /* Literal alternatives such as 8 | 16 | 32 have one native ABI. */
        result = first || result == type ? type : TS_TYPE_ANY;
        if (elem_out) {
            if (first) *elem_out = arm_elem;
            else if (*elem_out != arm_elem) *elem_out = TY_VOID;
        }
        first = false;
        compound = true;
    } while (take(p, '|') || take(p, '&'));
    if (take(p, TS_EXTENDS)) {
        /* Either branch may be selected at instantiation. */
        enter(p);
        bool syntax = p->syntax_only;
        p->syntax_only = true;
        parse_type(p, true, false, false);
        expect(p, '?', "'?' in conditional type");
        parse_type(p, true, false, false);
        expect(p, ':', "':' in conditional type");
        parse_type(p, true, false, false);
        p->syntax_only = syntax;
        p->depth--;
        if (elem_out) *elem_out = TY_VOID;
        return TS_TYPE_ANY;
    }
    return result;
}

static uint8_t parse_type(TsParser *p, bool allow_void, bool native_spec, bool allow_int32) {
    return parse_type_elem(p, allow_void, native_spec, allow_int32, NULL);
}

static const char *type_name(uint8_t type) {
    switch (type) {
    case TY_BOOL: return "boolean";
    case TY_F64: case TS_TYPE_INT: return "number";
    case TS_TYPE_STRING: case TS_TYPE_CONCAT: return "string";
    case TS_TYPE_ANY: return "any";
    case TS_TYPE_BIGINT: return "bigint";
    case TS_TYPE_HANDLE: return "NativeHandle";
    default: return "void";
    }
}

static void require_type(int line, uint8_t expected, uint8_t actual) {
    if (expected != actual)
        ts_die(line, "expected %s, got %s", type_name(expected), type_name(actual));
}

static bool managed_type(uint8_t type) {
    return type == TS_TYPE_STRING || type == TS_TYPE_ANY || type == TS_TYPE_BIGINT;
}

static CType abi_type(uint8_t type) {
    return (CType){.base = type, .ptr_depth = managed_type(type) || type == TS_TYPE_PARTS || type == TS_TYPE_HANDLE};
}

static uint8_t literal_type(int kind) {
    switch (kind) {
    case TS_NUM: return TY_F64;
    case TS_BIGINT: return TS_TYPE_BIGINT;
    case TS_TRUE: case TS_FALSE: return TY_BOOL;
    case TS_STRING: return TS_TYPE_STRING;
    case TS_NULL: case TS_UNDEFINED: return TS_TYPE_ANY;
    default: return TY_VOID;
    }
}

/* Modifier words are contextual. Keep readonly() and readonly: T as names. */
static bool class_modifiers(TsParser *p) {
    bool found = false;
    while (p->lex.token.kind == TS_NAME || p->lex.token.kind == TS_UNSUPPORTED) {
        CfStr word = p->lex.token.text;
        if (!cf_str_eq(word, CF_STR_LIT("public")) && !cf_str_eq(word, CF_STR_LIT("private")) &&
            !cf_str_eq(word, CF_STR_LIT("protected")) && !cf_str_eq(word, CF_STR_LIT("readonly")) &&
            !cf_str_eq(word, CF_STR_LIT("override"))) break;
        int next = peek_kind(p);
        if (next != TS_NAME && next != TS_UNSUPPORTED && next != TS_DELETE && next != '[') break;
        advance(&p->lex);
        found = true;
    }
    return found;
}

static void class_implements(TsParser *p) {
    if (!cf_str_eq(p->lex.token.text, CF_STR_LIT("implements"))) return;
    advance(&p->lex);
    do { parse_type(p, false, false, false); } while (take(p, ','));
}

/* Class field annotations do not affect the object ABI. Validate their
 * syntax without requiring forward-declared names to be bound already. */
static void class_annotation(TsParser *p, bool method) {
    if (!take(p, ':')) return;
    bool syntax = p->syntax_only;
    p->syntax_only = true;
    parse_type(p, method, false, false);
    p->syntax_only = syntax;
}

/* Abstract and ambient members emit no property at runtime. */
static bool erased_member(TsParser *p) {
    if (p->lex.token.kind != TS_NAME || peek_kind(p) != TS_NAME ||
        !(take_word(p, CF_STR_LIT("abstract")) || take_word(p, CF_STR_LIT("declare")))) return false;
    class_modifiers(p);
    name_token(p);
    take(p, '?');
    bool method = p->lex.token.kind == '(';
    if (method) skip_type_group(p, '(', ')');
    class_annotation(p, method);
    syntax_end(p);
    return true;
}

static uint32_t register_expression_initializer(TsParser *p, uint32_t owner, CfStr *names,
                                                CType *params, uint8_t count, uint8_t result);

static uint8_t parse_signature(TsParser *p, TsToken name, CfStr *names, CType *params,
                               uint8_t *count_out, bool native_spec, bool allow_int32, bool *rest,
                               uint16_t *properties, uint8_t *elems) {
    uint8_t count = 0;
    uint32_t first_default = default_count;
    expect(p, '(', "'(' after function name");
    if (!take(p, ')')) {
        do {
            if (count >= TS_MAX_PARAMS)
                ts_die(name.line, "a function can have at most %d parameters", TS_MAX_PARAMS);
            bool spread = !native_spec && take(p, TS_SPREAD);
            if (properties && !spread && class_modifiers(p)) *properties |= 1u << count;
            TsToken param = name_token(p);
            for (uint8_t i = 0; i < count; i++)
                if (cf_str_eq(names[i], param.text))
                    ts_die(param.line, "duplicate parameter '%.*s'", CF_STR_FMT(param.text));
            names[count] = param.text;
            bool optional = !native_spec && take(p, '?');
            uint8_t type = TY_VOID;
            uint8_t elem = TY_VOID;
            if (take(p, ':')) type = parse_type_elem(p, false, native_spec, allow_int32, &elem);
            else if (native_spec)
                ts_die(param.line, "expected ':' before parameter type");
            else if (p->lex.token.kind != '=') type = TS_TYPE_ANY;
            if (optional) elem = TY_VOID;
            if (type == TS_TYPE_HANDLE && (optional || p->lex.token.kind == '='))
                ts_die(param.line, "NativeHandle requires an explicit argument");
            if (spread) {
                if (optional || type != TS_TYPE_ANY || p->lex.token.kind != ')')
                    ts_die(param.line, "rest parameter must be a final array parameter");
                *rest = true;
            } else if (optional || (!native_spec && take(p, '='))) {
                if (default_count == MAX_CORES)
                    ts_die(param.line, "too many parameter defaults");
                uint8_t parameter = 0;
                uint32_t initializer = 0;
                TsToken fallback = {.kind = TS_UNDEFINED, .line = param.line};
                if (optional) {
                    type = TS_TYPE_ANY;
                } else {
                    fallback = p->lex.token;
                    uint8_t inferred = literal_type(fallback.kind);
                    int next = peek_kind(p);
                    if (fallback.kind == TS_NAME)
                        while (parameter < count && !cf_str_eq(fallback.text, names[parameter])) parameter++;
                    bool single = next == ',' || next == ')';
                    if (single && fallback.kind == TS_NAME && parameter < count) {
                        advance(&p->lex);
                        inferred = params[parameter].base;
                    } else if (single && inferred != TY_VOID) {
                        advance(&p->lex);
                    } else if ((fallback.kind == '{' && next == '}') ||
                               (fallback.kind == '[' && next == ']')) {
                        advance(&p->lex);
                        advance(&p->lex);
                        inferred = TS_TYPE_ANY;
                    } else {
                        /* Resolve module constants and named callbacks where
                         * declared, even if the caller shadows their names. */
                        inferred = type == TY_VOID ? TS_TYPE_ANY : type;
                        initializer = register_expression_initializer(p, 0, names, params, count, inferred);
                    }
                    if (type == TY_VOID) type = inferred;
                    else if (type != TS_TYPE_ANY) require_type(fallback.line, type, inferred);
                }
                defaults[default_count++] = (TsDefault){fallback, parameter, initializer};
            } else if (default_count != first_default) {
                ts_die(param.line, "required parameter after optional parameter");
            }
            if (elems) elems[count] = type == TS_TYPE_ANY ? elem : TY_VOID;
            params[count++] = abi_type(type);
        } while (take(p, ',') && p->lex.token.kind != ')');
        expect(p, ')', "')' after parameters");
    }
    *count_out = count;
    if (!native_spec && p->lex.token.kind == '{') return TS_TYPE_ANY;
    expect(p, ':', "':' before return type");
    return parse_type(p, true, native_spec, allow_int32);
}
