/* Object pointers are erased in C IR, so instance selectors must agree on
 * their ABI across interfaces. Class methods are keyed by class as well. */
static char objc_classes[128][64], objc_parent[128][64];
static struct {
    CfObjcMethod method;
    char selector[128], arguments[MAX_CALL_ARGS + 1];
} objc_methods[512];
static unsigned objc_class_count, objc_method_count;

static bool objc_class(Token *token) {
    if (token->kind != TOK_IDENT) return false;
    CfStr name = tok_name(token);
    if (cf_str_eq(name, CF_STR_LIT("NSValue"))) return true;
    if (cf_str_eq(name, CF_STR_LIT("NSString")) || cf_str_eq(name, CF_STR_LIT("NSNumber")) ||
        cf_str_eq(name, CF_STR_LIT("NSArray")) || cf_str_eq(name, CF_STR_LIT("NSObject"))) return true;
    if (cf_str_eq(name, CF_STR_LIT("NSDictionary")) || cf_str_eq(name, CF_STR_LIT("NSMutableDictionary")) ||
        cf_str_eq(name, CF_STR_LIT("NSMutableArray"))) return true;
    for (unsigned i = 0; i < objc_class_count; i++)
        if (cf_str_eq(name, cf_str_cstr(objc_classes[i]))) return true;
    return false;
}

static const CfObjcMethod *objc_method(const char *selector, const char *cls) {
    static const CfObjcMethod collection[] = {
        {"dictionaryWithObjects:forKeys:count:", "NSDictionary", '@', "@@Q", false},
        {"dictionary", "NSMutableDictionary", '@', "", false},
        {"array", "NSMutableArray", '@', "", false},
        {"objectAtIndexedSubscript:", NULL, '@', "Q", false},
        {"objectForKeyedSubscript:", NULL, '@', "@", false},
        {"setObject:atIndexedSubscript:", NULL, 'v', "@Q", false},
        {"setObject:forKeyedSubscript:", NULL, 'v', "@@", false},
        {"countByEnumeratingWithState:objects:count:", NULL, 'Q', "@@Q", false},
        {"valueWithPoint:", "NSValue", '@', "P", false},
        {"valueWithRect:", "NSValue", '@', "R", false},
        {"valueWithSize:", "NSValue", '@', "S", false},
        {"valueWithRange:", "NSValue", '@', "G", false},
        {"pointValue", NULL, 'P', "", false},
        {"rectValue", NULL, 'R', "", false},
        {"sizeValue", NULL, 'S', "", false},
        {"rangeValue", NULL, 'G', "", false},
        {"dealloc", NULL, 'v', "", false},
        {"addObject:", NULL, 'v', "@", false},
        {"objectForKey:", NULL, '@', "@", false},
        {"numberWithUnsignedLong:", "NSNumber", '@', "Q", false},
        {"boolValue", NULL, 'B', "", false},
    };
    for (unsigned i = 0; i < sizeof(collection)/sizeof(*collection); i++) {
        const CfObjcMethod *m = collection + i;
        if (!strcmp(m->selector, selector) &&
            (cls ? m->class_name && !strcmp(cls, m->class_name) : !m->class_name)) return m;
    }
    const CfObjcMethod *builtin = cf_objc_method(selector, cls);
    if (builtin) return builtin;
    if (cls && (!strcmp(selector, "alloc") || !strcmp(selector, "new") || !strcmp(selector, "class")))
        return cf_objc_method(selector, "NSObject");
    for (unsigned i = 0; i < objc_method_count; i++) {
        const CfObjcMethod *m = &objc_methods[i].method;
        if (strcmp(selector, m->selector)) continue;
        if (cls ? m->class_name && !strcmp(cls, m->class_name) : !m->class_name) return m;
    }
    if (cls) {
        for (unsigned i = 0; i < objc_class_count; i++)
            if (!strcmp(cls, objc_classes[i]) && objc_parent[i][0])
                return objc_method(selector, objc_parent[i]);
    }
    return NULL;
}

static char objc_decl_type(void) {
    expect_tok(TOK_LPAREN, "'(' before Objective-C type");
    CType t = cf_parse_type_name();
    expect_tok(TOK_RPAREN, "')' after Objective-C type");
    if (t.ptr_depth) return '@';
    if (ty_is_struct(t)) {
        if (t.base == cf_objc_named_type("NSPoint").base) return 'P';
        if (t.base == cf_objc_named_type("NSSize").base) return 'S';
        if (t.base == cf_objc_named_type("NSRect").base) return 'R';
        if (t.base == cf_objc_named_type("NSRange").base) return 'G';
    }
    switch (t.base) {
    case TY_VOID: return 'v';
    case TY_I64: return 'q';
    case TY_U64: return 'Q';
    case TY_U8: return 'B';
    case TY_I32: return 'i';
    case TY_U32: return 'I';
    case TY_F64: return 'd';
    case TY_F32: return 'f';
    default: cf_die(cur_line(), "unsupported Objective-C method type");
    }
    return 0;
}

/* AUDIT[ORANGE] OBJC-13 (source): erased object types -> 1 global selector table; no categories/@class */
static void objc_interface(void) {
    cf_token_pos++;
    bool supplement = tok_is_ident_eq(cur_tok(), CF_STR_LIT("__cf_methods"));
    if (!supplement && !tok_is_ident_eq(cur_tok(), CF_STR_LIT("interface")))
        cf_die(cur_line(), "expected @interface");
    cf_token_pos++;
    char *cls = NULL;
    if (supplement) {
        for (unsigned j = 0; j < objc_class_count; j++)
            if (tok_is_ident_eq(cur_tok(), cf_str_cstr(objc_classes[j]))) cls = objc_classes[j];
        if (!cls) cf_die(cur_line(), "undeclared Objective-C implementation");
        cf_token_pos++;
    } else {
        if (objc_class_count == 128) cf_die(cur_line(), "too many Objective-C interfaces");
        objc_parent[objc_class_count][0] = 0;
        cls = objc_classes[objc_class_count++];
        objc_identifier(cls, 64);
        cf_declare_objc_class(cf_str_cstr(cls));
    }
    if (peek_kind() == TOK_COLON) {
        cf_token_pos++;
        if (supplement || !objc_class(cur_tok()) || tok_is_ident_eq(cur_tok(), cf_str_cstr(cls)))
            cf_die(cur_line(), "unknown or recursive Objective-C superclass");
        objc_identifier(objc_parent[objc_class_count - 1], 64);
    }
    while (peek_kind() == TOK_PLUS || peek_kind() == TOK_MINUS) {
        if (objc_method_count == 512) cf_die(cur_line(), "too many Objective-C methods");
        const char *receiver = peek_kind() == TOK_PLUS ? cls : NULL;
        cf_token_pos++;
        char result = objc_decl_type();
        char *sel = objc_methods[objc_method_count].selector;
        char *args = objc_methods[objc_method_count].arguments;
        unsigned n = 0;
        size_t used = 0;
        do {
            objc_identifier(sel + used, 128 - used);
            if (peek_kind() != TOK_COLON) {
                if (n) cf_die(cur_line(), "expected ':' in Objective-C method");
                break;
            }
            cf_token_pos++;
            used = strlen(sel);
            if (used >= 127 || n >= MAX_CALL_ARGS - 2) cf_die(cur_line(), "Objective-C method too long");
            sel[used++] = ':';
            sel[used] = 0;
            args[n++] = objc_decl_type();
            if (args[n - 1] == 'v') cf_die(cur_line(), "void Objective-C argument");
            expect_tok(TOK_IDENT, "Objective-C parameter name");
        } while (peek_kind() == TOK_IDENT);
        bool variadic = n && peek_kind() == TOK_COMMA;
        if (variadic) {
            cf_token_pos++;
            expect_tok(TOK_ELLIPSIS, "'...' after method parameters");
        }
        args[n] = 0;
        expect_tok(TOK_SEMI, "';' after Objective-C method");
        const CfObjcMethod *prior = objc_method(sel, receiver);
        if (prior && (prior->result != result || prior->variadic != variadic || strcmp(prior->arguments, args)))
            cf_die(cur_line(), "conflicting Objective-C signature for '%s'", sel);
        objc_methods[objc_method_count++].method = (CfObjcMethod){sel, receiver, result, args, variadic};
    }
    expect_tok(TOK_OBJC_AT, "@end after Objective-C methods");
    if (!tok_is_ident_eq(cur_tok(), CF_STR_LIT("end"))) cf_die(cur_line(), "expected @end");
    cf_token_pos++;
}
