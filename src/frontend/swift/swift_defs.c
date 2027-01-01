#include "swift_internal.h"
#include "swift_c_import.inc"



int sw_dispatch_uptime_expr(SwiftParser *p) {
    if ((!p->imports_foundation && !p->imports_dispatch) || !cf_target_darwin() ||
        (g_cf.cli_flags & CLI_VERILOG) || p->lex.t.kind != SW_ID) return 0;
    if (strcmp(p->lex.t.text, "DispatchTime")) {
        int i = 0;
        while (i < p->module_alias_count && strcmp(p->module_alias_names[i], p->lex.t.text)) i++;
        if (i == p->module_alias_count || p->module_alias_types[i] < 0 ||
            p->types[p->module_alias_types[i]].kind != SW_T_DISPATCH_TIME) return 0;
    }
    sw_next(&p->lex);
    sw_expect_sym(p, ".");
    sw_expect_word(p, "now");
    sw_expect_sym(p, "(");
    sw_expect_sym(p, ")");
    sw_expect_sym(p, ".");
    sw_expect_word(p, "uptimeNanoseconds");
    return 1;
}

int sw_environment_expr(SwiftParser *p) {
    if (!p->imports_foundation || !cf_target_darwin() || (g_cf.cli_flags & CLI_VERILOG) ||
        p->lex.t.kind != SW_ID || strcmp(p->lex.t.text, "ProcessInfo")) return 0;
    sw_next(&p->lex);
    sw_expect_sym(p, ".");
    sw_expect_word(p, "processInfo");
    sw_expect_sym(p, ".");
    sw_expect_word(p, "environment");
    return 1;
}

static void sw_skip_parameters(SwiftParser *p);

static int sw_encoding_protocol(const char *name) {
    return !strcmp(name, "Codable") || !strcmp(name, "Encodable");
}

const char *sw_delegate_protocol(const char *name) {
    if (!strcmp(name, "URLProtocolClient")) return "NSURLProtocolClient";
    if (!strcmp(name, "URLSessionDelegate")) return "NSURLSessionDelegate";
    if (!strcmp(name, "URLSessionTaskDelegate")) return "NSURLSessionTaskDelegate";
    if (!strcmp(name, "URLSessionDataDelegate")) return "NSURLSessionDataDelegate";
    return NULL;
}

SwProtocol *sw_protocol_requirement(SwiftParser *p, const char *name, int line) {
    SwProtocol *pr = sw_protocol_find(p, name);
    if (!pr && (!strcmp(name, "Sequence") || !strcmp(name, "Collection") || !strcmp(name, "RandomAccessCollection") ||
                (p->imports_foundation && (!strcmp(name, "DataProtocol") || !strcmp(name, "ContiguousBytes"))))) {
        pr = sw_new_protocol(p, name, line);
        if (strcmp(name, "ContiguousBytes")) {
            strcpy(pr->assoc_names[pr->nassocs++], "Element");
        }
        return pr;
    }
    if (!pr && p->imports_foundation && cf_target_darwin() && sw_delegate_protocol(name)) {
        pr = sw_new_protocol(p, name, line);
        pr->decl_line = line;
        pr->class_only = 1;
        if (!strcmp(name, "URLProtocolClient")) return pr;
        const char *base = !strcmp(name, "URLSessionDataDelegate") ? "URLSessionTaskDelegate" :
                           !strcmp(name, "URLSessionTaskDelegate") ? "URLSessionDelegate" : "Sendable";
        SwProtocol *parent = sw_protocol_requirement(p, base, line);
        if (!parent) parent = sw_new_protocol(p, base, line);
        pr->parents[pr->nparents++] = (int)(parent - p->protocols);
        return pr;
    }
    int localized = p->imports_foundation && !strcmp(name, "LocalizedError");
    int error = !strcmp(name, "Error");
    if (pr || (!error && !localized && strcmp(name, "Identifiable"))) return pr;
    pr = sw_new_protocol(p, name, line);
    pr->decl_line = line;
    if (error) return pr;
    if (localized) {
        SwProtocol *parent = sw_protocol_requirement(p, "Error", line);
        pr->parents[pr->nparents++] = (int)(parent - p->protocols);
        static const char *names[] = {"errorDescription", "failureReason", "recoverySuggestion", "helpAnchor"};
        for (unsigned i = 0; i < sizeof(names) / sizeof(*names); i++) {
            SwProtoProp *prop = &pr->props[pr->nprops++];
            strcpy(prop->name, names[i]);
            prop->type = sw_type_intern(p, SW_T_OPTIONAL, 0, SW_TYPE_STRING);
            prop->default_nil = 1;
        }
        return pr;
    }
    strcpy(pr->assoc_names[pr->nassocs++], "ID");
    SwProtoProp *id = &pr->props[pr->nprops++];
    strcpy(id->name, "id");
    id->type = sw_type_intern(p, SW_T_ASSOC, (int)(pr - p->protocols), 0);
    return pr;
}

void sw_parse_proto_list(SwiftParser *p, int *protos, int *nproto,
                                const char *kind, const char *name, int line) {
    for (;;) {
        int unchecked = sw_accept_sym(p, "@");
        if (unchecked) sw_expect_word(p, "unchecked");
        if (p->lex.t.kind != SW_ID)
            sw_die(p->lex.t.line, "expected a protocol name after ':'");
        char pname[48];
        int pline = p->lex.t.line;
        cf_str_copy(pname, sizeof(pname), p->lex.t.text);
        sw_next(&p->lex);
        if (!strcmp(pname, "Swift") && sw_accept_sym(p, ".")) {
            sw_expect_word(p, "Error");
            strcpy(pname, "Error");
        }
        if (unchecked && strcmp(pname, "Sendable"))
            sw_die(pline, "only @unchecked Sendable is supported");
        int async_iteration = !strcmp(pname, "AsyncSequence") || !strcmp(pname, "AsyncIteratorProtocol");
        if (async_iteration && strcmp(kind, "struct"))
            sw_die(pline, "%s requires a struct in this subset", pname);
        int derived = async_iteration || !strcmp(pname, "Decodable") || !strcmp(pname, "Equatable") || sw_encoding_protocol(pname) ||
                      (!strcmp(kind, "struct") && (!strcmp(pname, "ExpressibleByStringLiteral") ||
                       !strcmp(pname, "ExpressibleByIntegerLiteral") || !strcmp(pname, "Comparable") ||
                       !strcmp(pname, "RawRepresentable") || !strcmp(pname, "Hashable") ||
                       !strcmp(pname, "CustomStringConvertible") || !strcmp(pname, "OptionSet")));
        SwEnum *en = !strcmp(kind, "enum") ? sw_enum_find(p, name) : NULL;
        int raw = en && en->string_raw;
        if (en && (!strcmp(pname, "Decodable") || !strcmp(pname, "Codable"))) en->decodable = 1;
        if (raw && !strcmp(pname, "CodingKey")) {
            en->coding_key = 1;
            derived = 1;
        }
        if (!strcmp(pname, "CaseIterable")) {
            if (!en && strcmp(kind, "struct")) sw_die(pline, "CaseIterable requires a struct or enum");
            if (en) en->case_iterable = 1;
            derived = 1;
        } else if (en && sw_encoding_protocol(pname)) en->codable = 1;
        else if (en && !strcmp(pname, "Decodable")) derived = 1;
        else if (en && !strcmp(pname, "Equatable")) en->equatable = 1;
        else if (en && !strcmp(pname, "Hashable")) en->hashable = en->equatable = derived = 1;
        else if (derived && !raw && strcmp(kind, "struct") && strcmp(kind, "protocol") &&
                 (strcmp(kind, "class") || strcmp(pname, "Equatable")))
            sw_die(pline, "%s synthesis requires a struct", pname);
        SwProtocol *pr = sw_protocol_requirement(p, pname, pline);
        if (!pr) {
            if (!strcmp(kind, "class") &&
                (sw_class_find(p, pname) || sw_struct_find(p, pname) ||
                 sw_enum_find(p, pname)))
                sw_die(pline, "class inheritance is not in the subset");
            /* Reserve a stable index for a protocol declared later in this
             * compilation unit. Missing definitions fail before validation. */
            pr = sw_new_protocol(p, pname, pline);
            if (!derived && strcmp(pname, "Sendable") && strcmp(pname, "Error")) pr->unresolved_line = pline;
        }
        int pi = (int)(pr - p->protocols);
        for (int i = 0; i < *nproto; i++)
            if (protos[i] == pi)
                sw_die(pline, "duplicate conformance to '%s'", pname);
        if (*nproto == SW_MAX_PROTOCOLS)
            sw_die(pline, "too many protocol conformances in %s '%s'", kind, name);
        protos[(*nproto)++] = pi;
        if (!sw_accept_sym(p, ",")) break;
    }
    (void)line;
}



int sw_labeled_method(SwFunc *methods, char (*names)[16][48], int count, const char *name, int arity, char labels[][48]) {
    for (int i = 0; i < count; i++) {
        if (methods[i].nparams != arity || strcmp(methods[i].name, name)) continue;
        int j = 0;
        while (j < arity && !strcmp(names[i][j], labels[j])) j++;
        if (j == arity) return i;
    }
    return -1;
}

int sw_protocol_witness(SwProtocol *pr, SwFunc *req, SwFunc *methods, char (*labels)[16][48], int count) {
    if (req->is_generic) return sw_methods_find(methods, count, req->name, req->nparams);
    return sw_labeled_method(methods, labels, count, req->name, req->nparams, pr->method_labels[req - pr->methods]);
}

int sw_methods_find(SwFunc *methods, int nmethods, const char *name, int arity) {
    for (int i = 0; i < nmethods; i++)
        if (methods[i].nparams == arity && !strcmp(methods[i].name, name)) return i;
    return -1;
}



void sw_parse_typealias(SwiftParser *p, int *naliases,
                        char names[][48], int *types, int limit) {
    int line = p->lex.t.line;
    sw_next(&p->lex);                       /* typealias */
    if (p->lex.t.kind != SW_ID)
        sw_die(line, "expected a type alias name");
    char aname[48];
    cf_str_copy(aname, sizeof(aname), p->lex.t.text);
    sw_next(&p->lex);
    sw_expect_sym(p, "=");
    SwLexer look = p->lex;
    int bare = look.t.kind == SW_ID;
    if (bare) {
        sw_next(&look);
        bare = look.t.kind != SW_SYM || (!strcmp(look.t.text, ";") || !strcmp(look.t.text, "}") ||
               !strcmp(look.t.text, "@") || !strcmp(look.t.text, "#"));
    }
    if (!naliases) {
        if (bare && sw_gen_type_find(p, p->lex.t.text)) p->lex = look;
        else (void)sw_parse_type(p);
        (void)sw_accept_sym(p, ";");
        return;
    }
    for (int i = 0; i < *naliases; i++)
        if (!strcmp(names[i], aname))
            sw_die(line, "duplicate typealias '%s'", aname);
    if (*naliases == limit)
        sw_die(line, "too many typealiases");
    int idx = *naliases;
    SwGenericType *gt = p->generic_type_decl >= 0 ? &p->gen_types[p->generic_type_decl] : NULL;
    int member = gt && naliases == &gt->naliases && look.t.kind == SW_SYM && !strcmp(look.t.text, "<");
    SwStruct *sd = sw_is_struct(p, p->type_scope) ? &p->structs[p->types[p->type_scope].ref] : NULL;
    if (sd && naliases == &sd->naliases && p->lex.t.kind == SW_ID &&
        look.t.kind == SW_SYM && !strcmp(look.t.text, ".")) {
        types[idx] = sw_stored_type(p, &sd->deferred_aliases[idx], aname);
    } else if ((member || naliases == &p->module_alias_count) && p->lex.t.kind == SW_ID &&
        sw_named_type(p, p->lex.t.text) < 0 && (bare || !sw_gen_type_find(p, p->lex.t.text)) &&
        strcmp(p->lex.t.text, "any") &&
        strcmp(p->lex.t.text, "Set") && strcmp(p->lex.t.text, "Task") &&
        strcmp(p->lex.t.text, "CheckedContinuation") &&
        strcmp(p->lex.t.text, "ContinuousClock")) {
        /* The target may be a generic declared in a later source file. */
        if (member) gt->alias_rhs[idx] = (SwSave){p->lex.pos, p->lex.line, p->lex.t};
        else {
            p->module_alias_bare[idx] = bare;
            p->module_alias_rhs[idx] = p->lex;
        }
        sw_next(&p->lex);
        if (sw_accept_sym(p, "<")) {
            int depth = 1;
            while (depth) {
                if (p->lex.t.kind == SW_EOF) sw_die(line, "unterminated type arguments");
                if (sw_accept_sym(p, "<")) depth++;
                else if (sw_accept_sym(p, ">")) depth--;
                else sw_next(&p->lex);
            }
        }
        while (sw_accept_sym(p, "?") || sw_accept_sym(p, "!") || sw_accept_sym(p, "??")) {}
        types[idx] = -1;
    } else {
        types[idx] = sw_parse_type(p);
    }
    (void)sw_accept_sym(p, ";");
    (*naliases)++;
    snprintf(names[idx], sizeof(names[0]), "%s", aname);
}



SwStaticLet *sw_static_let(SwiftParser *p, int owner, const char *name) {
    for (int i = 0; i < p->nstatic_lets; i++) {
        SwStaticLet *item = &p->static_lets[i];
        if (item->owner == owner && !strcmp(item->name, name)) return item;
    }
    return NULL;
}

static int sw_task_local_decl(SwiftParser *p, int owner, int declare) {
    SwLexer look = p->lex;
    sw_next(&look);
    if (look.t.kind != SW_ID || strcmp(look.t.text, "TaskLocal")) return 0;
    p->lex = look;
    sw_next(&p->lex);
    if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "package")) sw_next(&p->lex);
    else sw_access_modifier(p);
    sw_expect_word(p, "static");
    sw_expect_word(p, "var");
    SwToken member = p->lex.t;
    if (member.kind != SW_ID || strlen(member.text) >= 48)
        sw_die(member.line, "expected task-local property name");
    sw_next(&p->lex);
    int type = sw_accept_sym(p, ":") ? sw_parse_type(p) : -1;
    int64_t initial = 0;
    if (sw_accept_sym(p, "=")) {
        SwToken literal = p->lex.t;
        if (literal.kind == SW_ID && !strcmp(literal.text, "nil") && sw_is_optional(p, type)) {
            initial = 0;
        } else if (literal.kind == SW_ID && (!strcmp(literal.text, "true") || !strcmp(literal.text, "false"))
                   && (type < 0 || type == SW_TYPE_BOOL)) {
            type = SW_TYPE_BOOL;
            initial = !strcmp(literal.text, "true");
        } else if (literal.kind == SW_INT && (type < 0 || type == SW_TYPE_INT)) {
            type = SW_TYPE_INT;
            initial = literal.value;
        } else sw_die(member.line, "unsupported task-local default");
        sw_next(&p->lex);
    } else if (!sw_is_optional(p, type)) {
        sw_die(member.line, "non-optional task-local property needs a default");
    }
    (void)sw_accept_sym(p, ";");
    if (declare) {
        if (sw_static_let(p, owner, member.text)) sw_die(member.line, "duplicate task-local property");
        if (p->nstatic_lets == SW_MAX_STATIC_LETS) sw_die(member.line, "too many static properties");
        SwStaticLet *item = &p->static_lets[p->nstatic_lets++];
        item->owner = owner;
        item->type = type;
        item->task_local = 1;
        item->literal.value = initial;
        item->literal.line = member.line;
        strcpy(item->name, member.text);
    }
    return 1;
}

/* Validate at declaration and replay on use. Only the declaring type's
 * constants are visible here, regardless of locals at the use site. */
int sw_static_strings(SwiftParser *p, int owner, SwToken *items) {
    int n = 0;
    sw_next(&p->lex);
    while (p->lex.t.kind != SW_SYM || strcmp(p->lex.t.text, "]")) {
        SwToken value = p->lex.t;
        if (n == SW_MAX_ARRAY) sw_die(value.line, "too many static array elements");
        if (value.kind == SW_ID) {
            SwStaticLet *ref = sw_static_let(p, owner, value.text);
            if (!ref || ref->task_local || ref->type != SW_TYPE_STRING)
                sw_die(value.line, "expected a static String constant");
            value = ref->literal;
        }
        if (value.kind != SW_STR || value.interp)
            sw_die(value.line, "expected a constant String array element");
        if (items) items[n] = value;
        n++;
        sw_next(&p->lex);
        if (!sw_accept_sym(p, ",")) break;
    }
    if (p->lex.t.kind != SW_SYM || strcmp(p->lex.t.text, "]"))
        sw_die(p->lex.t.line, "expected ']' after static array");
    return n;
}

/* A static map has no local captures. Emit its transform before the
 * accessor so returns inside the closure cannot exit the cache initializer. */
static unsigned sw_static_transform(SwiftParser *p, SwStaticLet *item, SwStaticLet *source) {
    int line = item->literal.line;
    if (p->types[source->type].kind != SW_T_VALUE_ARRAY || p->types[item->type].kind != SW_T_VALUE_ARRAY)
        sw_die(line, "static map requires value arrays");
    sw_next(&p->lex);
    sw_expect_sym(p, ".");
    sw_expect_word(p, "map");
    SwToken open = p->lex.t;
    sw_expect_sym(p, "{");
    char params[16][48] = {{0}};
    if (p->lex.t.kind != SW_ID || strlen(p->lex.t.text) >= sizeof(params[0]))
        sw_die(line, "expected a named map parameter");
    strcpy(params[0], p->lex.t.text);
    sw_next(&p->lex);
    if (p->lex.t.kind != SW_ID || strcmp(p->lex.t.text, "in")) sw_die(line, "expected 'in' after map parameter");
    p->lex.t = open; /* Resume the function body just after 'in'. */
    int types[16] = {p->types[source->type].inner};
    int width = sw_type_nvals(p, types[0]);
    int result = p->types[item->type].inner;
    if (width > MAX_CALL_ARGS || width > SW_MAX_WIRES || sw_type_nvals(p, result) > SW_MAX_WIRES)
        sw_die(line, "map element exceeds the wire limit");
    if (g_cf.core_count >= MAX_CORES) sw_die(line, "too many initializer cores");
    unsigned body = g_cf.core_count++;
    char name[48];
    snprintf(name, sizeof(name), "__swift_map_%u", body);
    sw_emit_free_function_body(p, name, name, body, params, types, 1, result, width, 0, 1, line, NULL);
    return body;
}

static SwVal sw_static_map(SwiftParser *p, SwStaticLet *source, unsigned body, int type, int line) {
    SwVal input = sw_static_value(p, source, line);
    int in = sw_type_nvals(p, p->types[input.type].inner);
    int elem = p->types[type].inner;
    int out = sw_type_nvals(p, elem);
    uint16_t words = sw_node(OP_MUL, FLAG_PURE, 0, input.w[1], sw_const(out), WIRE_NONE, 0);
    uint16_t base = sw_field_arena_alloc_words(p, words, line);
    unsigned slot = sw_new_slot(p->core);
    sw_write_slot(slot, sw_const(0));
    uint32_t loop = cf_new_label(line), done = cf_new_label(line);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, loop);
    uint16_t idx = sw_read_slot(slot);
    uint16_t more = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, idx, input.w[1], WIRE_NONE, 0);
    sw_node(OP_BRZ, 0, 0, more, WIRE_NONE, WIRE_NONE, done);
    uint16_t pos = sw_node(OP_MUL, FLAG_PURE, 0, idx, sw_const(in), WIRE_NONE, 0);
    uint16_t src = sw_array_elem_addr(p, input.w[0], pos, line);
    uint16_t args[MAX_CALL_ARGS];
    for (int j = 0; j < in; j++)
        args[j] = sw_node(OP_MEM_LD, FLAG_PURE, sw_mem_aux_i64(), src, WIRE_NONE, WIRE_NONE, j * 8);
    SwVal value = sw_call_flat(p, body, args, in, elem, NULL, 0, line);
    value = sw_copy_aggregate_field(p, value, elem, line);
    pos = sw_node(OP_MUL, FLAG_PURE, 0, idx, sw_const(out), WIRE_NONE, 0);
    uint16_t dst = sw_array_elem_addr(p, base, pos, line);
    for (int j = 0; j < out; j++)
        sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), dst, WIRE_NONE, value.w[j], j * 8);
    sw_write_slot(slot, sw_node(OP_ADD, FLAG_PURE, 0, idx, sw_const(1), WIRE_NONE, 0));
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, loop);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
    return (SwVal){.type = type, .n = 2, .w = {base, input.w[1]}};
}

static void sw_emit_function_body(SwiftParser *p, const char *func_name,
                                       const char *core_name, unsigned core_id,
                                       char params[][48], int ptypes[],
                                       unsigned nparams, int ret_type, int flat,
                                       unsigned inout_mask, int has_result, int line, SwInitializer *initializer, int expression, int c_callback);

/* Both capture discovery and emission must agree on where the body starts. */
static int sw_named_closure_parameters(SwLexer scan) {
    while (scan.t.kind == SW_ID) {
        sw_next(&scan);
        if (scan.t.kind == SW_ID && !strcmp(scan.t.text, "in")) return 1;
        if (scan.t.kind != SW_SYM || strcmp(scan.t.text, ",")) break;
        sw_next(&scan);
    }
    return 0;
}

/* A noncapturing static closure has stable identity. Its value is the
 * function address, and evaluating the property never runs the body. */
static void sw_emit_static_closure(SwiftParser *p, SwStaticLet *item) {
    SwType type = p->types[item->type];
    int line = item->literal.line;
    if (type.kind != SW_T_CALLBACK && type.kind != SW_T_C_CALLBACK &&
        type.kind != SW_T_INOUT_CALLBACK && type.kind != SW_T_MAIN_CALLBACK)
        sw_die(line, "static closure requires a function type");
    int types[16], count = 0, width = 0;
    char params[16][48] = {{0}};
    int arg = type.ref - 1;
    int local_function = 0;
    for (int i = 0; i < p->default_closure_count; i++)
        if (p->default_closures[i].core == item->init_core)
            local_function = p->default_closures[i].local_function;
    if (local_function) {
        SwGenMethod fn = {0};
        sw_local_signature(p, &fn, line);
        count = fn.nparams;
        for (int i = 0; i < count; i++) {
            strcpy(params[i], fn.pnames[i]);
            types[i] = fn.ptypes[i];
            width += sw_value_arg_count(sw_type_nvals(p, types[i]));
        }
    } else if (arg < 0 && !strcmp(p->lex.t.text, "{")) {
        SwLexer scan = p->lex;
        sw_next(&scan);
        if (!strcmp(scan.t.text, "[")) {
            sw_next(&scan);
            if (!strcmp(scan.t.text, "weak")) {
                while (scan.t.kind != SW_EOF && strcmp(scan.t.text, "]")) sw_next(&scan);
                sw_next(&scan);
                if (strcmp(scan.t.text, "in")) sw_die(line, "expected in after weak capture");
                scan.t = p->lex.t;
                p->lex = scan;
            }
        }
    } else if (arg >= 0) {
        SwLexer start = p->lex;
        SwToken open = p->lex.t;
        sw_expect_sym(p, "{");
        if (sw_accept_sym(p, "[")) {
            sw_expect_word(p, "weak");
            sw_expect_word(p, "self");
            sw_expect_sym(p, "]");
        }
        int named = sw_named_closure_parameters(p->lex);
        SwLexer body = p->lex;
        for (;;) {
            if (count == 16) sw_die(line, "too many closure parameters");
            if (!named) snprintf(params[count], 48, "$%d", count);
            else {
                if (p->lex.t.kind != SW_ID || strlen(p->lex.t.text) >= sizeof(params[0]))
                    sw_die(line, "expected named closure parameters");
                if (!strcmp(p->lex.t.text, "_")) snprintf(params[count], 48, "__ignored_%d", count);
                else strcpy(params[count], p->lex.t.text);
                sw_next(&p->lex);
            }
            SwType part = p->types[arg];
            types[count] = part.kind == SW_T_PARAM_LIST ? part.ref : arg;
            width += sw_value_arg_count(sw_type_nvals(p, types[count++]));
            if (part.kind != SW_T_PARAM_LIST) break;
            if (named) sw_expect_sym(p, ",");
            arg = part.inner;
        }
        if (named && (p->lex.t.kind != SW_ID || strcmp(p->lex.t.text, "in")))
            sw_die(line, "expected 'in' after closure parameters");
        if (!named) {
            int depth = 1, shorthand = 0;
            while (depth && body.t.kind != SW_EOF) {
                if (body.t.kind == SW_STR && body.t.interp) {
                    for (int i = body.t.raw_pos; i + 1 < body.pos; i++)
                        if (body.src[i] == '$' && body.src[i + 1] >= '0' && body.src[i + 1] <= '9')
                            shorthand = 1;
                }
                if (body.t.kind == SW_SYM) {
                    if (!strcmp(body.t.text, "{")) depth++;
                    if (!strcmp(body.t.text, "}")) depth--;
                    if (!strcmp(body.t.text, "$")) shorthand = 1;
                }
                sw_next(&body);
            }
            if (!shorthand) sw_die(line, "expected named closure parameters");
            /* Re-read the first token following the opening brace. */
            p->lex = start;
        }
        p->lex.t = open;
    }
    for (int i = 0; i < p->default_closure_count; i++) {
        if (p->default_closures[i].core != item->init_core || !p->default_closures[i].count) continue;
        if (count == 16) sw_die(line, "too many closure parameters");
        strcpy(params[count], "__closure_environment");
        types[count++] = SW_TYPE_INT;
        width++;
        break;
    }
    if (width > MAX_CALL_ARGS) sw_die(line, "too many flattened closure arguments");
    char name[48];
    snprintf(name, sizeof(name), "__swift_closure_%u", item->init_core);
    int owner = p->static_owner, isolated = p->in_main_actor;
    p->static_owner = item->owner;
    p->in_main_actor = type.kind == SW_T_MAIN_CALLBACK || item->main_actor;
    int result = type.inner;
    if (p->types[result].kind == SW_T_EFFECT_RESULT) result = p->types[result].inner;
    sw_emit_function_body(p, name, name, item->init_core, params, types, count, type.inner,
                          type.kind == SW_T_C_CALLBACK ? count : width, type.kind == SW_T_INOUT_CALLBACK,
                          p->types[result].kind != SW_T_UNIT, line, NULL, 0, type.kind == SW_T_C_CALLBACK);
    p->static_owner = owner;
    p->in_main_actor = isolated;
}

/* Each constructed constant has a private accessor. The frontend executes
 * calls inline, so one state word suffices: 0 fresh, -1 evaluating, 1 ready.
 * Return the cache address rather than borrowing the shared return buffer. */
static void sw_emit_static_init(SwiftParser *p, SwStaticLet *item) {
    int line = item->literal.line;
    int n = sw_type_nvals(p, item->type);
    char name[48];
    snprintf(name, sizeof(name), "__swift_static_%u", item->init_core);
    uint32_t size = 8 * (n + 1);
    uint32_t off = sw_global_alloc(p, name, size, 8, (CType){.base = TY_I64});
    memset(g_cf.data_arena + off, 0, size);

    IPCore *saved = p->core;
    int owner = p->static_owner;
    p->static_owner = item->owner;
    unsigned body = 0;
    SwStaticLet *source = item->map_source[0] ? sw_static_let(p, item->owner, item->map_source) : NULL;
    if (item->map_source[0] && !source) sw_die(line, "unknown static map source");
    if (source) body = sw_static_transform(p, item, source);
    else if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "{")) {
        /* Emit the closure first so all its returns reach the cache store. */
        if (g_cf.core_count >= MAX_CORES) sw_die(line, "too many initializer cores");
        body = g_cf.core_count++;
        snprintf(name, sizeof(name), "__swift_init_body_%u", body);
        sw_emit_free_function_body(p, name, name, body, NULL, NULL, 0,
                                   item->type, 0, 0, 1, line, NULL);
        sw_expect_sym(p, "(");
        sw_expect_sym(p, ")");
    }
    IPCore *core = &g_cf.cores[item->init_core];
    cf_reset_core(core);
    snprintf(core->name, sizeof(core->name), "__swift_init_%u", item->init_core);
    core->is_static = core->is_defined = true;
    core->ret_type = (CType){.base = TY_I64};
    core->start_node = g_cf.node_count;
    p->core = core;
    uint8_t aux = sw_mem_aux_i64();
    uint16_t base = sw_glob_addr(off);
    uint16_t state = sw_node(OP_MEM_LD, 0, aux, base, WIRE_NONE, WIRE_NONE, 0);
    uint32_t fresh = cf_new_label(line), ready = cf_new_label(line);
    sw_node(OP_BRZ, 0, 0, state, WIRE_NONE, WIRE_NONE, fresh);
    uint16_t done = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, state, sw_const(1), WIRE_NONE, 0);
    sw_node(OP_BRNZ, 0, 0, done, WIRE_NONE, WIRE_NONE, ready);
    sw_node(OP_BREAKPOINT, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, 0);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, fresh);
    sw_node(OP_MEM_ST, 0, aux, base, WIRE_NONE, sw_const(-1), 0);
    SwCleanup scope;
    sw_cleanup_begin(p, &scope);
    SwVal value = source ? sw_static_map(p, source, body, item->type, line)
                       : body ? sw_call_flat(p, body, NULL, 0, item->type, NULL, 0, line)
                       : item->type == SW_TYPE_BOOL || sw_is_option_set(p, item->type) || p->types[item->type].kind == SW_T_SET ||
                         p->types[item->type].kind == SW_T_VALUE_ARRAY || p->types[item->type].kind == SW_T_ATTRIBUTE_KEY ||
                         (sw_is_enum(p, item->type) && p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "."))
                           ? sw_typed_expr(p, item->type) : sw_expr(p, sw_is_range(p, item->type) ? 1 : 6);
    if (p->types[item->type].kind == SW_T_SET || p->types[item->type].kind == SW_T_DICT)
        value = sw_convert(p, value, item->type, line);
    if (value.string_literal && (sw_is_struct(p, item->type) || p->types[item->type].kind == SW_T_CHARACTER))
        value = sw_convert(p, value, item->type, line);
    if (value.type == SW_TYPE_EMPTY_ARRAY || sw_is_array(p, item->type)) {
        value = sw_convert(p, value, item->type, line);
        value.type = item->type; /* [Int] literals carry their own capacity. */
    }
    if (value.type != item->type || value.n != n)
        sw_die(line, "static let initializer type mismatch");
    /* The cache owns its payload for the process lifetime, independently
     * of temporary owners created while evaluating the initializer. */
    sw_retain_value(p, value, line);
    for (int i = 0; i < n; i++)
        sw_node(OP_MEM_ST, 0, aux, base, WIRE_NONE, value.w[i], 8 * (i + 1));
    sw_cleanup_end(p, &scope, line);
    sw_node(OP_MEM_ST, 0, aux, base, WIRE_NONE, sw_const(1), 0);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, ready);
    sw_node(OP_RET, 0, 0, sw_glob_addr(off), WIRE_NONE, WIRE_NONE, 0);
    core->end_node = g_cf.node_count;
    sw_batch_boundary();
    p->static_owner = owner;
    p->core = saved;
}

/* Static constants have no instance offsets or initializer parameters. */
/* Fold a literal sign before checking the contextual type. The magnitude
 * of Int.min is lexed as unsigned and must never be negated as int64_t. */
/* Defaults are stored as literal bits, bypassing expression conversion. */
void sw_contextual_number(SwToken *token, int type) {
    if (type != SW_TYPE_DOUBLE || (token->kind != SW_INT && token->kind != SW_UINT)) return;
    double number = token->kind == SW_UINT ? (double)(uint64_t)token->value : (double)token->value;
    memcpy(&token->value, &number, sizeof(number));
    token->kind = SW_DOUBLE;
}

static int sw_integer_field_type(SwiftParser *p, int type, SwToken token) {
    if (type < 0) return SW_TYPE_INT;
    SwTKind kind = p->types[type].kind;
    if (kind == SW_T_C_CHAR) {
        if (token.value < INT8_MIN || token.value > INT8_MAX) sw_die(token.line, "integer literal overflows Int8");
        return type;
    }
    if (kind == SW_T_INT32 && (token.value < INT32_MIN || token.value > INT32_MAX))
        sw_die(token.line, "integer literal overflows Int32");
    if (kind == SW_T_UINT8 || kind == SW_T_UINT16 || kind == SW_T_UINT32) {
        uint64_t limit = kind == SW_T_UINT8 ? UINT8_MAX : kind == SW_T_UINT16 ? UINT16_MAX : UINT32_MAX;
        if ((uint64_t)token.value > limit) sw_die(token.line, "integer literal overflows unsigned type");
        return type;
    }
    return kind == SW_T_UINT64 || kind == SW_T_INT64 || kind == SW_T_INT32 ? type : SW_TYPE_INT;
}

static void sw_negative_literal(SwiftParser *p, int type) {
    SwToken *t = &p->lex.t;
    if (t->kind == SW_DOUBLE) {
        t->value ^= INT64_MIN;
        return;
    }
    if (type >= 0 && p->types[type].kind == SW_T_UINT64)
        sw_die(t->line, "negative literal cannot initialize an unsigned field");
    if (t->kind == SW_UINT) {
        if (t->value != INT64_MIN) sw_die(t->line, "integer literal is too large for Int");
        t->kind = SW_INT;
    } else if (t->kind == SW_INT) t->value = -t->value;
    else sw_die(t->line, "expected numeric literal after '-'");
}

/* Keep literal arithmetic in the static table so use sites need neither
 * a cache nor an initializer call. Leave the lexer on the last operand. */
/* Infer labeled numeric tuples without emitting code during collection.
 * The initializer core replays the expression and checks conversions. */
static int sw_static_numeric_tuple(SwiftParser *p, int line) {
    SwLexer start = p->lex;
    if (!sw_accept_sym(p, "(")) return -1;
    char labels[SW_MAX_STRUCT_FIELDS][48];
    int types[SW_MAX_STRUCT_FIELDS], count = 0;
    do {
        if (count == SW_MAX_STRUCT_FIELDS) sw_die(line, "tuple has too many elements");
        sw_tuple_label(p, labels, count);
        if (!labels[count][0]) break;
        (void)sw_accept_sym(p, "-");
        if (p->lex.t.kind != SW_INT && p->lex.t.kind != SW_DOUBLE) {
            if (!count) break; /* Parenthesized arithmetic starts with a name or another '('. */
            sw_die(line, "expected numeric literal in static tuple");
        }
        types[count] = p->lex.t.kind == SW_INT ? SW_TYPE_INT : SW_TYPE_DOUBLE;
        sw_next(&p->lex);
        if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "as")) {
            sw_next(&p->lex);
            types[count] = sw_parse_type(p);
        }
        count++;
        if (count > 1 && sw_accept_sym(p, ")")) return sw_tuple_type(p, types, labels, count, line);
    } while (sw_accept_sym(p, ","));
    p->lex = start;
    return -1;
}

/* Keep the lexer on the final operand. Use raw bits for shifts and
 * bitwise operators, and check arithmetic in the declared integer type. */
static uint64_t sw_static_integer(SwiftParser *p, int owner, int min_prec, int uns) {
    int line = p->lex.t.line;
    sw_nest_enter(p, line);
    uint64_t lhs;
    if (sw_accept_sym(p, "(")) {
        lhs = sw_static_integer(p, owner, 6, uns);
        sw_next(&p->lex);
        if (p->lex.t.kind != SW_SYM || strcmp(p->lex.t.text, ")")) sw_die(line, "expected ')'");
    } else if (p->lex.t.kind == SW_ID) {
        SwStaticLet *item = sw_static_let(p, owner, p->lex.t.text);
        if (!item || item->init_core || item->main_actor || item->type < 0 ||
            (uns ? p->types[item->type].kind != SW_T_UINT64 : item->type != SW_TYPE_INT))
            sw_die(line, "expected a static integer constant of the same type");
        lhs = item->literal.value;
    } else {
        if (!uns && sw_accept_sym(p, "-")) sw_negative_literal(p, SW_TYPE_INT);
        if (p->lex.t.kind != SW_INT && !(uns && p->lex.t.kind == SW_UINT))
            sw_die(line, "expected integer literal in static expression");
        lhs = p->lex.t.value;
    }
    int shifted = 0;
    for (;;) {
        SwLexer look = p->lex;
        sw_next(&look);
        if (look.t.kind != SW_SYM || look.t.text[1]) break;
        char op = look.t.text[0];
        int shift = (op == '<' || op == '>') && look.src[look.pos] == op;
        int prec = shift ? 8 : sw_precedence(look.t.text);
        if (prec < min_prec) break;
        if (shift && shifted) sw_die(line, "consecutive shifts require parentheses");
        shifted = shift;
        if (shift) look.pos++;
        p->lex = look;
        sw_next(&p->lex);
        uint64_t rhs = sw_static_integer(p, owner, prec + 1, uns);
        int overflow = 0;
        if (shift) {
            if (!uns && (int64_t)rhs < 0) {
                op = op == '<' ? '>' : '<';
                rhs = 0 - rhs;
            }
            if (op == '<') lhs = rhs >= 64 ? 0 : lhs << rhs;
            else if (uns) lhs = rhs >= 64 ? 0 : lhs >> rhs;
            else lhs = (int64_t)lhs >> (rhs >= 64 ? 63 : rhs);
        } else if (!uns && strchr("+-*/%", op)) {
            int64_t a = (int64_t)lhs, b = (int64_t)rhs, result;
            if (op == '+') overflow = __builtin_add_overflow(a, b, &result);
            else if (op == '-') overflow = __builtin_sub_overflow(a, b, &result);
            else if (op == '*') overflow = __builtin_mul_overflow(a, b, &result);
            else {
                if (!b) sw_die(line, "division by zero in static expression");
                if (a == INT64_MIN && b == -1) sw_die(line, "overflow in static expression");
                result = op == '/' ? a / b : a % b;
            }
            lhs = result;
        } else switch (op) {
        case '+': overflow = __builtin_add_overflow(lhs, rhs, &lhs); break;
        case '-': overflow = __builtin_sub_overflow(lhs, rhs, &lhs); break;
        case '*': overflow = __builtin_mul_overflow(lhs, rhs, &lhs); break;
        case '&': lhs &= rhs; break;
        case '|': lhs |= rhs; break;
        case '^': lhs ^= rhs; break;
        case '/': case '%':
            if (!rhs) sw_die(line, "division by zero in static expression");
            lhs = op == '/' ? lhs / rhs : lhs % rhs;
            break;
        default: sw_die(line, "unsupported static operator");
        }
        if (overflow) sw_die(line, "overflow in static expression");
    }
    sw_nest_leave(p);
    return lhs;
}

static void sw_static_function(SwiftParser *p, int owner, const char *name, int declare) {
    if (declare) sw_declare_function(p, name);
    else {
        int saved = p->static_owner;
        p->static_owner = owner;
        sw_function(p, name);
        (void)sw_accept_sym(p, ";");
        p->static_owner = saved;
    }
}

/* An explicit result type lets us postpone closure inference until
 * the complete initializer is emitted. Leave other postfix tokens alone. */
static int sw_static_transform_suffix(SwiftParser *p) {
    SwLexer look = p->lex;
    if (look.t.kind != SW_SYM || strcmp(look.t.text, ".")) return 0;
    sw_next(&look);
    if (look.t.kind != SW_ID || (strcmp(look.t.text, "map") && strcmp(look.t.text, "reduce"))) return 0;
    int reduce = !strcmp(look.t.text, "reduce");
    sw_next(&look);
    if (!reduce && (look.t.kind != SW_SYM || strcmp(look.t.text, "{"))) return 0;
    p->lex = look;
    if (reduce) sw_skip_parameters(p);
    sw_skip_block(p);
    return 1;
}

/* Infer a qualified collection's map result from a leading constructor.
 * The initializer core still type checks the whole closure. */
static int sw_static_member_map(SwiftParser *p, int *annotation) {
    SwLexer look = p->lex;
    sw_next(&look);
    if (look.t.kind != SW_SYM || strcmp(look.t.text, ".")) return 0;
    sw_next(&look);
    if (look.t.kind != SW_ID) return 0;
    sw_next(&look);
    SwLexer suffix = look;
    if (look.t.kind != SW_SYM || strcmp(look.t.text, ".")) return 0;
    sw_next(&look);
    if (look.t.kind != SW_ID || strcmp(look.t.text, "map")) return 0;
    sw_next(&look);
    if (look.t.kind != SW_SYM || strcmp(look.t.text, "{")) return 0;
    if (*annotation < 0) {
        sw_next(&look);
        if (look.t.kind != SW_ID || sw_named_type(p, look.t.text) < 0) return 0;
        SwLexer saved = p->lex;
        p->lex = look;
        int elem = sw_parse_type(p);
        int call = p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "(");
        p->lex = saved;
        if (!call) return 0;
        *annotation = sw_array_type(p, elem, look.t.line);
    }
    p->lex = suffix;
    return sw_static_transform_suffix(p);
}

/* Empty collections have a zero base and count. Main actor isolation
 * serializes updates to this shared storage. */
static int sw_static_storage(SwiftParser *p, int owner, int declare) {
    if (!p->in_main_actor || (g_cf.cli_flags & CLI_VERILOG) ||
        p->lex.t.kind != SW_ID || strcmp(p->lex.t.text, "var")) return 0;
    SwLexer start = p->lex;
    sw_next(&p->lex);
    SwToken member = p->lex.t;
    if (member.kind != SW_ID || strlen(member.text) >= 48) { p->lex = start; return 0; }
    sw_next(&p->lex);
    int annotated = sw_accept_sym(p, ":");
    int type = SW_TYPE_BOOL;
    uint64_t initial = 0;
    if (!annotated || (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "Bool"))) {
        if (annotated) sw_next(&p->lex);
        if (!sw_accept_sym(p, "=") || p->lex.t.kind != SW_ID ||
            (strcmp(p->lex.t.text, "true") && strcmp(p->lex.t.text, "false"))) {
            p->lex = start;
            return 0;
        }
        initial = !strcmp(p->lex.t.text, "true");
        sw_next(&p->lex);
    } else {
        if (p->lex.t.kind != SW_SYM || strcmp(p->lex.t.text, "[")) {
            p->lex = start;
            return 0;
        }
        SwLexer look = p->lex;
        int depth = 1;
        sw_next(&look);
        while (depth && look.t.kind != SW_EOF) {
            if (look.t.kind == SW_SYM && !strcmp(look.t.text, "[")) depth++;
            if (look.t.kind == SW_SYM && !strcmp(look.t.text, "]")) depth--;
            sw_next(&look);
        }
        if (look.t.kind != SW_SYM || strcmp(look.t.text, "=")) { p->lex = start; return 0; }
        type = sw_parse_type(p);
        int dict = p->types[type].kind == SW_T_DICT;
        if (!dict && p->types[type].kind != SW_T_VALUE_ARRAY) sw_die(member.line, "expected a static collection");
        sw_expect_sym(p, "=");
        sw_expect_sym(p, "[");
        if (dict) sw_expect_sym(p, ":");
        sw_expect_sym(p, "]");
    }
    (void)sw_accept_sym(p, ";");
    if (declare) {
        if (sw_static_let(p, owner, member.text)) sw_die(member.line, "duplicate static variable '%s'", member.text);
        if (p->nstatic_lets >= SW_MAX_STATIC_LETS) sw_die(member.line, "too many static members");
        SwStaticLet *item = &p->static_lets[p->nstatic_lets++];
        item->owner = owner;
        item->type = type;
        item->main_actor = item->mutable_storage = 1;
        strcpy(item->name, member.text);
        char name[48];
        snprintf(name, sizeof(name), "__swift_static_var_%d", p->nstatic_lets);
        item->offset = sw_global_alloc(p, name, type == SW_TYPE_BOOL ? 8 : 16, 8, (CType){.base = TY_I64});
        if (initial) {
            memcpy(g_cf.data_arena + item->offset, &initial, 8);
            cf_record_global_initializer((GlobalInit){.data_off = item->offset,
                .mem_kind = MEM_I64, .sym_kind = INIT_VALUE, .val = initial});
        }
    }
    return 1;
}

static int sw_static_member(SwiftParser *p, int owner, const char *name, int declare) {
    int unsafe_var = 0;
    if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "nonisolated") &&
        (sw_is_enum(p, owner) || sw_is_struct(p, owner))) {
        sw_next(&p->lex);
        sw_expect_sym(p, "(");
        sw_expect_word(p, "unsafe");
        sw_expect_sym(p, ")");
        sw_access_modifier(p);
        SwLexer start = p->lex;
        sw_expect_word(p, "static");
        unsafe_var = p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "var") &&
                     !p->in_main_actor && !(g_cf.cli_flags & CLI_VERILOG);
        if (!unsafe_var && (p->lex.t.kind != SW_ID || strcmp(p->lex.t.text, "let")))
            sw_die(p->lex.t.line, "nonisolated(unsafe) requires a static constant or string variable");
        p->lex = start;
    }
    if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "@")) {
        SwLexer look = p->lex;
        sw_next(&look);
        if (strcmp(look.t.text, "MainActor") || (g_cf.cli_flags & CLI_VERILOG))
            return sw_task_local_decl(p, owner, declare);
        sw_next(&look);
        if (strcmp(look.t.text, "static")) return 0;
        sw_next(&look);
        if (strcmp(look.t.text, "func") && strcmp(look.t.text, "var")) return 0;
        p->lex = look;
        int saved = p->in_main_actor;
        unsigned first = p->func_count;
        p->in_main_actor = 1;
        if (!sw_static_storage(p, owner, declare)) sw_static_function(p, owner, name, declare);
        if (declare && p->func_count > first) p->funcs[first].main_actor = 1;
        p->in_main_actor = saved;
        return 1;
    }
    if (p->lex.t.kind != SW_ID || strcmp(p->lex.t.text, "static")) return 0;
    sw_next(&p->lex);
    if (sw_static_storage(p, owner, declare)) return 1;
    if (!unsafe_var && p->lex.t.kind == SW_ID && (!strcmp(p->lex.t.text, "func") || !strcmp(p->lex.t.text, "var"))) {
        sw_static_function(p, owner, name, declare);
        return 1;
    }
    sw_expect_word(p, unsafe_var ? "var" : "let");
    SwToken member = p->lex.t;
    if (member.kind != SW_ID || strlen(member.text) >= 48)
        sw_die(member.line, "expected a static constant name of at most 47 characters");
    sw_next(&p->lex);
    int annotation = -1;
    SwToken deferred = {0};
    int deferred_array = 0;
    if (sw_accept_sym(p, ":")) {
        /* A named result type may be declared in a later file. */
        SwLexer look = p->lex;
        int array = look.t.kind == SW_SYM && !strcmp(look.t.text, "[");
        if (array) sw_next(&look);
        SwToken element = look.t;
        if (element.kind == SW_ID) sw_next(&look);
        if (array && look.t.kind == SW_SYM && !strcmp(look.t.text, "]")) sw_next(&look);
        else if (array) element.kind = SW_EOF;
        if (element.kind == SW_ID && look.t.kind == SW_SYM && !strcmp(look.t.text, "=") &&
            (!strcmp(element.text, "Self") || sw_named_type(p, element.text) < 0)) {
            deferred = element;
            deferred_array = array;
            p->lex = look;
        } else {
            annotation = sw_parse_type(p);
        }
    }
    sw_expect_sym(p, "=");
    if (!declare) {
        SwStaticLet *item = sw_static_let(p, owner, member.text);
        if (!item) sw_die(member.line, "missing static initializer");
        if (item->init_core) {
            if (item->stored_closure) sw_emit_static_closure(p, item);
            else sw_emit_static_init(p, item);
            (void)sw_accept_sym(p, ";");
            return 1;
        }
    }
    /* The initializer core replays the full expression, including try!.
     * Infer the declaration from the underlying call. */
    if (declare && p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "try")) {
        SwLexer look = p->lex;
        sw_next(&look);
        if (look.t.kind == SW_SYM && !strcmp(look.t.text, "!")) {
            sw_next(&look);
            SwLexer callee = look;
            if (look.t.kind == SW_ID) {
                sw_next(&look);
                if (look.t.kind == SW_SYM && !strcmp(look.t.text, "(")) p->lex = callee;
            }
        }
    }
    int minus = sw_accept_sym(p, "-");
    sw_contextual_number(&p->lex.t, annotation);
    if (minus) sw_negative_literal(p, annotation);
    SwToken literal = p->lex.t;
    if (unsafe_var && literal.kind != SW_STR)
        sw_die(member.line, "nonisolated(unsafe) requires a static constant or string variable");
    int type = SW_TYPE_INT;
    int array = literal.kind == SW_SYM && !strcmp(literal.text, "[");
    int raw_map = 0, bare = 0, stored_closure = 0;
    if (!minus && literal.kind == SW_ID && !strcmp(literal.text, "MemoryLayout") &&
        !sw_gen_type_find(p, literal.text)) {
        sw_next(&p->lex);
        literal.value = sw_memory_layout(p, literal.line);
        literal.kind = SW_INT;
        bare = 1;
    }
    int failable_url = 0;
    if (p->imports_foundation && literal.kind == SW_ID && !strcmp(literal.text, "URL")) {
        SwLexer look = p->lex;
        sw_next(&look);
        if (look.t.kind == SW_SYM && !strcmp(look.t.text, "(")) {
            sw_next(&look);
            failable_url = look.t.kind == SW_ID && !strcmp(look.t.text, "string");
        }
    }
    if (!minus && literal.kind == SW_ID) {
        SwLexer start = p->lex;
        sw_next(&p->lex);
        if (!strcmp(literal.text, "allCases") && sw_is_enum(p, owner))
            raw_map = sw_raw_case_map(p, &p->enums[p->types[owner].ref]);
        else if (sw_accept_sym(p, ".") && p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "allCases")) {
            /* The nested enum may follow this constant. Validate the
             * projection when the initializer is emitted with full types. */
            sw_next(&p->lex);
            raw_map = sw_raw_case_map(p, NULL);
        }
        if (!raw_map) p->lex = start;
    }
    char map_source[48] = {0};
    if (!minus && annotation >= 0 && literal.kind == SW_SYM && !strcmp(literal.text, "(")) {
        SwLexer start = p->lex;
        sw_skip_parameters(p);
        bare = sw_static_transform_suffix(p);
        if (!bare) p->lex = start;
    }
    if (!raw_map && !minus && literal.kind == SW_ID) {
        SwLexer look = p->lex;
        sw_next(&look);
        if (look.t.kind == SW_SYM && !strcmp(look.t.text, ".")) {
            sw_next(&look);
            if (look.t.kind == SW_ID && !strcmp(look.t.text, "map")) {
                sw_next(&look);
                if (look.t.kind == SW_SYM && !strcmp(look.t.text, "{")) {
                    if (strlen(literal.text) >= sizeof(map_source)) sw_die(member.line, "map source name too long");
                    strcpy(map_source, literal.text);
                    p->lex = look;
                    sw_skip_block(p);
                }
            }
        }
    }
    if (!bare && !minus && !map_source[0] && !raw_map && literal.kind == SW_ID)
        bare = sw_static_member_map(p, &annotation);
    char inferred_member[48] = {0};
    int factory = 0;
    int environment_flag = !minus && !deferred.line && sw_environment_expr(p);
    if (environment_flag) {
        sw_expect_sym(p, "[");
        if (p->lex.t.kind != SW_STR || p->lex.t.interp) sw_die(member.line, "expected literal environment key");
        sw_next(&p->lex);
        sw_expect_sym(p, "]");
        if (!sw_accept_sym(p, "==") && !sw_accept_sym(p, "!="))
            sw_die(member.line, "expected environment comparison");
        if (p->lex.t.kind != SW_STR || p->lex.t.interp) sw_die(member.line, "expected literal environment value");
        sw_next(&p->lex);
    }
    if (!bare && !environment_flag && !raw_map && !map_source[0] && literal.kind == SW_ID && !minus && !deferred.line) {
        SwLexer look = p->lex;
        sw_next(&look);
        /* A bare sibling reference uses the same deferred type lookup as
         * Owner.member, including forward references and cycle detection. */
        SwStaticLet *number = sw_static_let(p, owner, literal.text);
        if (p->imports_foundation && cf_target_darwin() && !strcmp(literal.text, "try") &&
            look.t.kind == SW_SYM && !strcmp(look.t.text, "?")) {
            p->lex = look;
            sw_next(&p->lex);
            sw_expect_word(p, "NSRegularExpression");
            int regex = sw_type_intern(p, SW_T_OPTIONAL, 0, sw_named_type(p, "NSRegularExpression"));
            if (annotation >= 0 && annotation != regex) sw_die(literal.line, "static regex type mismatch");
            annotation = regex;
            sw_skip_parameters(p);
            bare = 1;
        } else if (sw_dispatch_uptime_expr(p)) {
            int nanos = sw_type_intern(p, SW_T_UINT64, 0, 0);
            if (annotation >= 0 && annotation != nanos) sw_die(literal.line, "uptimeNanoseconds requires UInt64");
            annotation = nanos;
            bare = 1;
        } else if (number && !number->init_core && number->type >= 0 &&
            (number->type == SW_TYPE_INT || p->types[number->type].kind == SW_T_UINT64) &&
            look.t.kind == SW_SYM && !look.t.text[1] &&
            (strchr("+-*/%&|^", look.t.text[0]) ||
             ((look.t.text[0] == '<' || look.t.text[0] == '>') && look.src[look.pos] == look.t.text[0]))) {
            literal.kind = number->type == SW_TYPE_INT ? SW_INT : SW_UINT;
            if (annotation < 0) annotation = number->type;
        } else if (p->imports_foundation && !strcmp(literal.text, "NSHashTable") &&
            !sw_gen_type_find(p, literal.text) && !strcmp(look.t.text, "<")) {
            int table = sw_parse_type(p);
            if (annotation >= 0 && annotation != table) sw_die(literal.line, "static hash table type mismatch");
            annotation = table;
            sw_expect_sym(p, ".");
            sw_expect_word(p, "weakObjects");
            sw_expect_sym(p, "(");
            sw_expect_sym(p, ")");
            bare = 1;
        } else if ((look.t.kind == SW_ID || (look.t.kind == SW_SYM &&
             (!strcmp(look.t.text, ";") || !strcmp(look.t.text, "}")))) &&
            strcmp(literal.text, "true") && strcmp(literal.text, "false")) {
            if (strlen(literal.text) >= sizeof(inferred_member)) sw_die(member.line, "static name too long");
            strcpy(inferred_member, literal.text);
            snprintf(literal.text, sizeof(literal.text), "%s", name);
        } else if (look.t.kind == SW_SYM && !strcmp(look.t.text, ".")) {
            sw_next(&look);
            if (look.t.kind == SW_ID) {
                SwLexer after = look;
                sw_next(&after);
                int bound = (!strcmp(look.t.text, "min") || !strcmp(look.t.text, "max"))
                    ? sw_named_type(p, literal.text) : -1;
                if (p->imports_appkit && !strcmp(literal.text, "NSCursor")) {
                    int cursor = sw_named_type(p, "NSCursor");
                    if (annotation >= 0 && annotation != cursor) sw_die(literal.line, "static cursor type mismatch");
                    annotation = cursor;
                    p->lex = after;
                    if (after.t.kind == SW_SYM && !strcmp(after.t.text, "(")) sw_skip_parameters(p);
                    bare = 1;
                } else if (bound == SW_TYPE_INT || sw_fixed_integer(p, bound)) {
                    if (annotation >= 0 && annotation != bound)
                        sw_die(literal.line, "static integer bound type mismatch");
                    annotation = bound;
                    /* Replay the expression with its fixed-width type, including
                     * any arithmetic on the bound, in the initializer core. */
                    p->lex = after;
                    while (p->lex.t.kind == SW_SYM && (sw_precedence(p->lex.t.text) == 6 ||
                           sw_precedence(p->lex.t.text) == 7)) {
                        sw_next(&p->lex);
                        if (p->lex.t.kind != SW_INT && p->lex.t.kind != SW_UINT)
                            sw_die(p->lex.line, "expected literal after integer bound operator");
                        sw_next(&p->lex);
                    }
                    bare = 1;
                } else if (after.t.kind != SW_SYM || strcmp(after.t.text, "(")) {
                    cf_str_copy(inferred_member, sizeof(inferred_member), look.t.text);
                    p->lex = look;
                } else if (!strcmp(look.t.text, "init") &&
                           (!strcmp(literal.text, name) || !strcmp(literal.text, "Self"))) {
                    if (annotation >= 0 && annotation != owner) sw_die(literal.line, "static initializer type mismatch");
                    annotation = owner;
                    p->lex = after;
                    sw_skip_parameters(p);
                    bare = 1;
                } else if (!strcmp(literal.text, name) || !strcmp(literal.text, "Self")) {
                    sw_next(&after);
                    if (after.t.kind == SW_SYM && !strcmp(after.t.text, ")")) {
                        cf_str_copy(inferred_member, sizeof(inferred_member), look.t.text);
                        p->lex = after;
                        factory = 1;
                    }
                }
            }
        }
    }
    if (array && !deferred.line && annotation < 0) {
        SwLexer look = p->lex;
        sw_next(&look);
        if (look.t.kind == SW_INT || (look.t.kind == SW_SYM && !strcmp(look.t.text, "-"))) {
            annotation = sw_array_type(p, SW_TYPE_INT, literal.line);
        } else if (look.t.kind == SW_STR || look.t.kind == SW_ID) {
            SwToken first = look.t;
            sw_next(&look);
            if (look.t.kind == SW_SYM && !strcmp(look.t.text, ":"))
                annotation = sw_dict_type(p, SW_TYPE_STRING, SW_TYPE_STRING, literal.line);
            else if (first.kind == SW_ID && look.t.kind == SW_SYM && !strcmp(look.t.text, ".") &&
                     sw_is_enum(p, sw_named_type(p, first.text))) {
                annotation = sw_array_type(p, sw_named_type(p, first.text), literal.line);
            } else if (first.kind == SW_ID) {
                SwStaticLet *ref = sw_static_let(p, owner, first.text);
                if (!ref || ref->type != SW_TYPE_STRING || ref->init_core) {
                    cf_str_copy(inferred_member, sizeof(inferred_member), first.text);
                    deferred_array = 1;
                }
            }
        }
    }
    int concat = 0;
    if (!minus && !map_source[0] && !inferred_member[0] && !raw_map &&
        (literal.kind == SW_STR || literal.kind == SW_ID)) {
        SwLexer look = p->lex;
        sw_next(&look);
        SwStaticLet *source = literal.kind == SW_ID ? sw_static_let(p, owner, literal.text) : NULL;
        if (look.t.kind == SW_SYM && !strcmp(look.t.text, "+") &&
            (literal.kind == SW_STR || (source && source->type >= 0 &&
             (source->type == SW_TYPE_STRING || p->types[source->type].kind == SW_T_VALUE_ARRAY)))) {
            concat = source ? source->type : SW_TYPE_STRING;
            do {
                sw_next(&look);
                if (look.t.kind != SW_STR && look.t.kind != SW_ID)
                    sw_die(look.t.line, "expected string literal or static name after '+'");
                p->lex = look;
                sw_next(&look);
            } while (look.t.kind == SW_SYM && !strcmp(look.t.text, "+"));
        }
    }
    int tuple = !minus && !bare && annotation < 0 && literal.kind == SW_SYM && !strcmp(literal.text, "(")
        ? sw_static_numeric_tuple(p, literal.line) : -1;
    if (tuple >= 0) {
        literal.kind = SW_STATIC_INIT;
        literal.value = p->nstatic_lets;
        type = tuple;
        bare = 1;
    } else if (environment_flag) {
        literal.kind = SW_STATIC_INIT;
        literal.value = p->nstatic_lets;
        type = SW_TYPE_BOOL;
        bare = 1;
    } else if (raw_map || concat) {
        literal.kind = SW_STATIC_INIT;
        literal.value = p->nstatic_lets;
        type = concat ? concat : sw_array_type(p, SW_TYPE_STRING, literal.line);
    } else if (bare && literal.kind == SW_INT) {
        type = SW_TYPE_INT;
    } else if (bare || map_source[0]) {
        literal.kind = SW_STATIC_INIT;
        literal.value = p->nstatic_lets;
        type = annotation;
        if (deferred.line) strcpy(literal.text, deferred.text);
        else if (type < 0) strcpy(inferred_member, map_source);
    } else if (inferred_member[0] && !array) {
        literal.kind = SW_STATIC_INIT;
        literal.value = p->nstatic_lets;
        type = annotation;
    } else if (!minus && array && !deferred.line && annotation < 0 && !inferred_member[0]) {
        type = sw_array_type(p, SW_TYPE_STRING, literal.line);
        literal.kind = SW_STATIC_STRINGS;
        literal.value = owner;
        literal.raw_pos = p->lex.pos;
        if (!sw_static_strings(p, owner, NULL))
            sw_die(literal.line, "empty static array requires a type");
    } else if (literal.kind == SW_DOUBLE) {
        type = SW_TYPE_DOUBLE;
    } else if (literal.kind == SW_UINT || literal.kind == SW_INT ||
               (literal.kind == SW_SYM && !strcmp(literal.text, "("))) {
        if (annotation >= 0 && p->types[annotation].kind == SW_T_UINT64 && !minus) {
            type = annotation;
            literal.kind = SW_UINT;
            literal.value = sw_static_integer(p, owner, 6, 1);
        } else {
            if (literal.kind == SW_UINT) sw_die(literal.line, "integer literal is too large for Int");
            literal.kind = SW_INT;
            literal.value = sw_static_integer(p, owner, 6, 0);
            type = sw_integer_field_type(p, annotation, literal);
            SwLexer look = p->lex;
            sw_next(&look);
            if (look.t.kind == SW_SYM && (!strcmp(look.t.text, "...") || !strcmp(look.t.text, "..<"))) {
                type = sw_type_intern(p, SW_T_RANGE, SW_TYPE_INT, !strcmp(look.t.text, "..."));
                p->lex = look;
                sw_next(&p->lex);
                (void)sw_static_integer(p, owner, 6, 0);
                literal.kind = SW_STATIC_INIT;
                literal.value = p->nstatic_lets;
            }
        }
    } else if (!minus && literal.kind == SW_STR) {
        if (unsafe_var || literal.interp) {
            type = SW_TYPE_STRING;
            literal.kind = SW_STATIC_INIT;
            literal.value = p->nstatic_lets;
        } else if (sw_is_struct(p, annotation) || (annotation >= 0 && p->types[annotation].kind == SW_T_CHARACTER) ||
                   (deferred.line && !deferred_array)) {
            /* The initializer signature may appear after the constant. */
            literal.kind = SW_STATIC_INIT;
            literal.value = p->nstatic_lets;
            if (deferred.line) strcpy(literal.text, deferred.text);
            type = !strcmp(deferred.text, "Self") ? owner : annotation;
        } else type = SW_TYPE_STRING;
    } else if (!minus && literal.kind == SW_ID &&
               (!strcmp(literal.text, "true") || !strcmp(literal.text, "false"))) {
        type = SW_TYPE_BOOL;
        literal.value = !strcmp(literal.text, "true");
    } else {
        int closure = literal.kind == SW_SYM && !strcmp(literal.text, "{");
        int member_init = literal.kind == SW_SYM && !strcmp(literal.text, ".") &&
                          (annotation >= 0 || deferred.line);
        if (minus || (!array && !closure && !member_init && literal.kind != SW_ID))
            sw_die(literal.line, "expected a literal, call or immediate closure in static let");
        if (closure && annotation < 0 && !deferred.line)
            sw_die(literal.line, "static closure initializer requires a result type");
        /* Parse initializer expressions after all files have supplied their types. */
        literal.kind = SW_STATIC_INIT;
        literal.value = p->nstatic_lets;
        if (deferred.line) strcpy(literal.text, deferred.text);
        type = annotation >= 0 ? annotation : !strcmp(literal.text, "Self") ? owner :
               sw_named_type(p, literal.text);
        if (inferred_member[0]) type = -1;
        if (deferred_array && type >= 0) type = sw_array_type(p, type, literal.line);
        SwStaticLet *source = !array && !closure ? sw_static_let(p, owner, literal.text) : NULL;
        const char *method = NULL;
        if (source && source->type >= 0) {
            if (p->types[source->type].kind == SW_T_SET) method = "union";
            if (source->type == SW_TYPE_STRING) method = "replacingOccurrences";
            if (method && annotation < 0) type = source->type;
        }
        if (!array) {
            if (closure) sw_skip_block(p);
            else {
                if (member_init) {
                    sw_next(&p->lex);
                    if (p->lex.t.kind != SW_ID) sw_die(literal.line, "expected enum case");
                }
                sw_next(&p->lex);
            }
        }
        const char *open = array ? "[" : "(";
        const char *close = array ? "]" : ")";
        if (method) {
            sw_expect_sym(p, ".");
            sw_expect_word(p, method);
        }
        stored_closure = closure && (p->lex.t.kind != SW_SYM || strcmp(p->lex.t.text, "("));
        bare = stored_closure || (member_init && (p->lex.t.kind != SW_SYM || strcmp(p->lex.t.text, "(")));
        if (!bare) sw_expect_sym(p, open);
        if (closure && !stored_closure && (p->lex.t.kind != SW_SYM || strcmp(p->lex.t.text, ")")))
            sw_die(literal.line, "static initializer closure takes no arguments");
        int depth = bare ? 0 : 1;
        while (depth) {
            if (p->lex.t.kind == SW_EOF) sw_die(literal.line, "unterminated static initializer");
            if (p->lex.t.kind == SW_SYM) {
                if (!strcmp(p->lex.t.text, open)) depth++;
                if (!strcmp(p->lex.t.text, close)) depth--;
            }
            if (!depth && method) {
                SwLexer look = p->lex;
                sw_next(&look);
                if (look.t.kind == SW_SYM && !strcmp(look.t.text, ".")) {
                    p->lex = look;
                    sw_next(&p->lex);
                    sw_expect_word(p, method);
                    sw_expect_sym(p, "(");
                    depth = 1;
                    continue;
                }
            }
            if (depth) sw_next(&p->lex);
        }
    }
    if (array && literal.kind == SW_STATIC_INIT && (annotation >= 0 || deferred_array) && !bare) {
        SwLexer end = p->lex;
        sw_next(&p->lex);
        bare = sw_static_transform_suffix(p);
        if (!bare && type >= 0 && p->types[type].kind == SW_T_VALUE_ARRAY) {
            while (sw_accept_sym(p, "+")) {
                if (p->lex.t.kind != SW_ID) sw_die(literal.line, "expected array name after '+'");
                int array_call = !strcmp(p->lex.t.text, "Array");
                sw_next(&p->lex);
                if (array_call) sw_skip_parameters(p);
                else if (sw_accept_sym(p, ".")) {
                    if (p->lex.t.kind != SW_ID) sw_die(literal.line, "expected static array member");
                    sw_next(&p->lex);
                    (void)sw_static_transform_suffix(p);
                }
                bare = 1;
            }
        }
        if (!bare) p->lex = end;
    }
    /* Set.union preserves the base type, including a forward reference
     * to another type's static property. Replay arguments in the core. */
    if (!bare && literal.kind == SW_STATIC_INIT && !map_source[0] && !raw_map &&
        (inferred_member[0] || !strcmp(literal.text, "Set") ||
         (type >= 0 && p->types[type].kind == SW_T_SET))) {
        SwLexer look = p->lex;
        sw_next(&look);
        while (look.t.kind == SW_SYM && !strcmp(look.t.text, ".")) {
            sw_next(&look);
            if (look.t.kind != SW_ID || strcmp(look.t.text, "union")) break;
            p->lex = look;
            sw_next(&p->lex);
            sw_skip_parameters(p);
            bare = 1;
            look = p->lex;
        }
    }
    if (!bare && literal.kind == SW_STATIC_INIT && !inferred_member[0] &&
        (failable_url || !strcmp(literal.text, "CodingUserInfoKey")) && p->imports_foundation) {
        sw_next(&p->lex);
        bare = 1;
        if (!sw_accept_sym(p, "!") && annotation < 0)
            type = sw_type_intern(p, SW_T_OPTIONAL, 0, type);
    }
    if (deferred.line && literal.kind != SW_STATIC_INIT)
        sw_die(deferred.line, "unknown type '%s'", deferred.text);
    if (annotation >= 0 && annotation != type)
        sw_die(member.line, "static let initializer type mismatch");
    if (declare) {
        if (sw_static_let(p, owner, member.text))
            sw_die(member.line, "duplicate static constant '%s'", member.text);
        if (p->types[owner].kind == SW_T_ENUM) {
            SwEnum *en = &p->enums[p->types[owner].ref];
            for (int i = 0; i < en->ncases; i++)
                if (!strcmp(en->cases[i].name, member.text))
                    sw_die(member.line, "static constant conflicts with enum case '%s'", member.text);
        }
        if (p->nstatic_lets == SW_MAX_STATIC_LETS)
            sw_die(member.line, "too many static constants");
        SwStaticLet *item = &p->static_lets[p->nstatic_lets++];
        item->owner = owner;
        item->type = type;
        strcpy(item->name, member.text);
        item->literal = literal;
        item->mutable_storage = unsafe_var;
        if (literal.kind == SW_STATIC_INIT) {
            if (g_cf.core_count >= MAX_CORES) sw_die(member.line, "too many initializer cores");
            item->stored_closure = stored_closure;
            item->factory = factory;
            item->deferred_array = deferred_array;
            strcpy(item->inferred_member, inferred_member);
            strcpy(item->map_source, map_source);
            item->init_core = g_cf.core_count++;
        }
    }
    if (!bare && !raw_map && !map_source[0]) sw_next(&p->lex);
    (void)sw_accept_sym(p, ";");
    return 1;
}

/* An enum var must be computed. Reuse the value-method calling convention
 * so a getter sees the same tag and payload as an ordinary method. */
static int sw_enum_getter(SwiftParser *p, SwEnum *en, int declare) {
    if (p->lex.t.kind != SW_ID || strcmp(p->lex.t.text, "var")) return 0;
    sw_next(&p->lex);
    SwToken name = p->lex.t;
    if (name.kind != SW_ID || strlen(name.text) >= 48)
        sw_die(name.line, "expected an enum property name of at most 47 characters");
    sw_next(&p->lex);
    sw_expect_sym(p, ":");
    SwLexer annotation = p->lex;
    int type = -1;
    if (declare && p->lex.t.kind == SW_ID && sw_named_type(p, p->lex.t.text) < 0) {
        sw_next(&p->lex);
        if (!strcmp(p->lex.t.text, "?")) sw_next(&p->lex);
        if (p->lex.t.kind != SW_SYM || strcmp(p->lex.t.text, "{")) p->lex = annotation;
    }
    if (p->lex.pos == annotation.pos) type = sw_parse_type(p);
    int mi = sw_enum_method_index(en, name.text);
    if (declare) {
        if (mi >= 0 || ((en->string_raw || en->double_raw || en->integer_raw) && !strcmp(name.text, "rawValue")) ||
            (en->coding_key && (!strcmp(name.text, "stringValue") || !strcmp(name.text, "intValue"))))
            sw_die(name.line, "duplicate member '%s'", name.text);
        if (en->nmethods == SW_MAX_METHODS || g_cf.core_count >= MAX_CORES)
            sw_die(name.line, "too many methods in enum '%s'", en->name);
        SwFunc *getter = &en->methods[en->nmethods++];
        sw_store_callable(getter, name.text, g_cf.core_count++, NULL, NULL, 0, type, 0);
        getter->is_getter = 1;
        if (type < 0) {
            getter->body_pos = annotation.pos;
            getter->body_line = annotation.line;
            getter->body_tok = annotation.t;
        }
        sw_skip_block(p);
    } else {
        if (mi < 0 || !en->methods[mi].is_getter)
            sw_die(name.line, "undeclared enum property '%s'", name.text);
        sw_emit_value_callable(p, en->name, en->type_id, &en->methods[mi],
                               NULL, NULL, 0, name.line, -1);
    }
    (void)sw_accept_sym(p, ";");
    return 1;
}

/* Capture only the Encodable witness. Other methods named encode still
 * use ordinary method lowering. Resolve the body after layout. */
static int sw_encoder_witness(SwiftParser *p, SwSave *body, char *name, int declare) {
    SwLexer saved = p->lex;
    if (!sw_accept_sym(p, "(") || p->lex.t.kind != SW_ID || strcmp(p->lex.t.text, "to"))
        goto ordinary;
    sw_next(&p->lex);
    if (p->lex.t.kind != SW_ID) goto ordinary;
    SwToken local = p->lex.t;
    sw_next(&p->lex);
    if (!sw_accept_sym(p, ":")) goto ordinary;
    if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "any")) sw_next(&p->lex);
    if (p->lex.t.kind != SW_ID || strcmp(p->lex.t.text, "Encoder")) goto ordinary;
    sw_next(&p->lex);
    sw_expect_sym(p, ")");
    if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "throws")) sw_next(&p->lex);
    if (declare) {
        if (body->line) sw_die(local.line, "duplicate encode(to:) witness");
        cf_str_copy(name, 48, local.text);
        *body = (SwSave){p->lex.pos, p->lex.line, p->lex.t};
    }
    sw_skip_block(p);
    (void)sw_accept_sym(p, ";");
    return 1;
ordinary:
    p->lex = saved;
    return 0;
}

static SwInitializer *sw_append_initializer(SwiftParser *p, SwInitializer **tail) {
    if (p->initializer_count == SW_MAX_STRUCTS)
        sw_die(p->lex.t.line, "too many initializers");
    while (*tail) tail = &(*tail)->next;
    SwInitializer *init = &p->initializers[p->initializer_count++];
    memset(init, 0, sizeof(*init));
    *tail = init;
    return init;
}

static int sw_main_actor_init(SwiftParser *p) {
    if (p->lex.t.kind != SW_SYM || strcmp(p->lex.t.text, "@") || (g_cf.cli_flags & CLI_VERILOG)) return 0;
    SwLexer look = p->lex;
    sw_next(&look);
    if (strcmp(look.t.text, "MainActor")) return 0;
    sw_next(&look);
    if (look.t.kind != SW_ID || strcmp(look.t.text, "init")) return 0;
    p->lex = look;
    return 1;
}

static SwInitializer *sw_declare_initializer(SwiftParser *p, SwInitializer **tail, int line) {
    SwInitializer *init = sw_append_initializer(p, tail);
    init->main_actor = sw_main_actor_init(p);
    if (sw_is_struct(p, p->type_scope) && p->structs[p->types[p->type_scope].ref].main_actor)
        init->main_actor = 1;
    if (g_cf.core_count >= MAX_CORES) sw_die(line, "too many initializers");
    init->core = g_cf.core_count++;
    sw_next(&p->lex);
    init->signature = (SwSave){p->lex.pos, p->lex.line, p->lex.t};
    if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "("))
        sw_skip_parameters(p);
    while (p->lex.t.kind != SW_EOF && !(p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "{")))
        sw_next(&p->lex);
    sw_skip_block(p);
    (void)sw_accept_sym(p, ";");
    return init;
}

static int sw_nested_class(SwiftParser *p, int declare) {
    if (p->lex.t.kind != SW_ID) return 0;
    if (!strcmp(p->lex.t.text, "final")) {
        SwLexer look = p->lex;
        sw_next(&look);
        if (look.t.kind != SW_ID || strcmp(look.t.text, "class")) return 0;
        if (declare) p->final_class = 1;
        p->lex = look;
    }
    if (strcmp(p->lex.t.text, "class")) return 0;
    if (sw_current_def_is_generic_type(p))
        sw_die(p->lex.line, "nested generic classes are unsupported");
    if (declare) sw_class_def(p);
    else sw_class_functions(p);
    return 1;
}

static void sw_enum_members(SwiftParser *p, SwEnum *en, int line, int extension);

static void sw_parse_enum_def(SwiftParser *p, int local) {
    int line = p->lex.t.line;
    sw_next(&p->lex);                       /* enum */
    if (p->lex.t.kind != SW_ID) sw_die(line, "expected an enum name");
    char ename[SW_QUALIFIED_NAME_SIZE];
    const char *owner = local ? NULL : sw_scope_name(p);
    if (local) snprintf(ename, sizeof(ename), "#enum%d", p->enum_count);
    else if (owner) sw_static_name(ename, sizeof(ename), owner, &p->lex.t);
    else cf_str_copy(ename, sizeof(ename), p->lex.t.text);
    if (sw_enum_find(p, ename) || sw_struct_find(p, ename) ||
        sw_class_find(p, ename) || sw_protocol_find(p, ename) ||
        sw_actor_find(p, ename) || sw_gen_type_find(p, ename))
        sw_die(line, "duplicate type '%s'", ename);
    sw_next(&p->lex);
    if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "<")) {
        if (owner || local) sw_die(line, "nested generic enums are unsupported");
        sw_declare_generic_type(p, 2, ename, line);
        return;
    }
    if (p->enum_count == SW_MAX_ENUMS) sw_die(line, "too many enums");
    SwEnum *en = &p->enums[p->enum_count];
    memset(en, 0, sizeof(*en));
    if (!owner && !local && p->internal_enum_line == line)
        en->internal_module = sw_source_owner(line);
    en->decl_line = line;
    en->main_actor = p->main_actor_enum;
    p->main_actor_enum = 0;
    en->pending_layout = 1;
    snprintf(en->name, sizeof(en->name), "%s", ename);
    en->type_id = sw_type_intern(p, SW_T_ENUM, p->enum_count, 0);
    p->enum_count++;
    if (sw_accept_sym(p, ":")) {
        if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "String")) {
            en->string_raw = 1;
            sw_next(&p->lex);
        }
        else if (p->lex.t.kind == SW_ID && (!strcmp(p->lex.t.text, "Double") ||
                 (p->imports_graphics && !strcmp(p->lex.t.text, "CGFloat")))) {
            en->double_raw = 1;
            sw_next(&p->lex);
        }
        else if (p->lex.t.kind == SW_ID && (!strcmp(p->lex.t.text, "Int") ||
                 !strcmp(p->lex.t.text, "UInt8") || !strcmp(p->lex.t.text, "UInt16") ||
                 !strcmp(p->lex.t.text, "UInt32"))) {
            en->integer_raw = 1;
            en->raw_integer_type = sw_named_type(p, p->lex.t.text);
            sw_next(&p->lex);
        }
        if ((!en->string_raw && !en->double_raw && !en->integer_raw) || sw_accept_sym(p, ","))
            sw_parse_proto_list(p, en->protos, &en->nproto, "enum", en->name, line);
    }
    if (owner && p->types[p->type_scope].kind == SW_T_STRUCT && en->coding_key &&
        !strcmp(strrchr(ename, '.') + 1, "CodingKeys"))
        p->structs[p->types[p->type_scope].ref].coding_keys = en->type_id;
    sw_enum_members(p, en, line, 0);
}

void sw_enum_def(SwiftParser *p) {
    sw_parse_enum_def(p, 0);
}

static int sw_enum_access(SwiftParser *p, int declare) {
    if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "private")) {
        SwLexer look = p->lex;
        sw_next(&look);
        if (!strcmp(look.t.text, "(")) {
            p->lex = look;
            sw_expect_sym(p, "(");
            sw_expect_word(p, "set");
            sw_expect_sym(p, ")");
            if (strcmp(p->lex.t.text, "static")) sw_die(p->lex.line, "expected static var");
            return 1;
        }
    }
    if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "@")) {
        SwLexer saved = p->lex;
        sw_next(&p->lex);
        if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "MainActor")) {
            sw_next(&p->lex);
            sw_access_modifier(p);
            SwLexer nested = p->lex;
            if (nested.t.kind == SW_ID && !strcmp(nested.t.text, "final")) sw_next(&nested);
            if (nested.t.kind == SW_ID && !strcmp(nested.t.text, "class")) {
                if (declare) p->main_actor_class = 1;
                return 0;
            }
            if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "enum")) {
                if (declare) p->main_actor_enum = 1;
                return 0;
            }
        }
        p->lex = saved;
    }
    sw_access_modifier(p);
    return 0;
}

static int sw_value_static(SwiftParser *p, int type, const char *name, int isolated, int declare) {
    int saved = p->in_main_actor;
    unsigned first = p->func_count;
    int constants = p->nstatic_lets;
    if (isolated) p->in_main_actor = 1;
    int found = sw_static_member(p, type, name, declare);
    p->in_main_actor = saved;
    if (declare && isolated && found) {
        if (p->func_count > first) p->funcs[first].main_actor = 1;
        if (p->nstatic_lets > constants) p->static_lets[constants].main_actor = 1;
    }
    return found;
}

static void sw_enum_members(SwiftParser *p, SwEnum *en, int line, int extension) {
    int outer = p->type_scope;
    p->type_scope = en->type_id;
    sw_expect_sym(p, "{");
    while (!(p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "}"))) {
        int private_set = sw_enum_access(p, 1);
        if (p->lex.t.kind == SW_EOF)
            sw_die(line, "unterminated enum '%s'", en->name);
        if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "struct")) {
            sw_struct_def(p);
            continue;
        }
        if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "enum")) {
            sw_enum_def(p);
            continue;
        }
        if (sw_nested_class(p, 1)) continue;
        int before = p->nstatic_lets;
        if (sw_value_static(p, en->type_id, en->name, en->main_actor, 1)) {
            if (private_set) {
                if (before == p->nstatic_lets || !p->static_lets[before].mutable_storage)
                    sw_die(line, "private(set) requires a stored static variable");
                p->static_lets[before].private_set = 1;
            }
            continue;
        }
        if (sw_enum_getter(p, en, 1)) continue;
        if (!extension && p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "init")) {
            sw_declare_initializer(p, &en->initializers, line);
            continue;
        }
        if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "typealias")) {
            sw_parse_typealias(p, &en->naliases, en->alias_names,
                               en->alias_types, SW_MAX_TYPEALIASES);
            continue;
        }
        int is_mutating = 0;
        if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "mutating")) {
            is_mutating = 1;
            sw_next(&p->lex);
            if (!(p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "func")))
                sw_die(p->lex.t.line, "expected 'func' after 'mutating' in enum '%s'", en->name);
        }
        if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "func")) {
            int mline = p->lex.t.line;
            sw_next(&p->lex);
            if (p->lex.t.kind != SW_ID)
                sw_die(mline, "expected an enum method name");
            char mname[48];
            cf_str_copy(mname, sizeof(mname), p->lex.t.text);
            sw_next(&p->lex);
            int prior = sw_enum_method_index(en, mname);
            if (prior >= 0 && (en->methods[prior].is_generic || en->methods[prior].is_getter ||
                (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "<"))))
                sw_die(mline, "duplicate method '%s'", mname);
            if (en->nmethods == SW_MAX_METHODS)
                sw_die(mline, "too many methods in enum '%s'", en->name);
            if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "<")) {
                SwFunc *m = &en->methods[en->nmethods++];
                sw_declare_generic_method(p, m, mname, 2, (int)(en - p->enums),
                                          en->nmethods - 1, is_mutating, mline);
                continue;
            }
            if (g_cf.core_count >= MAX_CORES) sw_die(mline, "too many enum methods");
            SwFunc *m = &en->methods[en->nmethods++];
            sw_store_callable(m, mname, g_cf.core_count++, NULL, NULL, 0, 0, 0);
            m->is_mutating = is_mutating;
            en->method_pos[en->nmethods - 1] = p->lex.pos;
            /* Keep the signature until all associated types have layouts. */
            m->body_pos = p->lex.pos;
            m->body_line = p->lex.line;
            m->body_tok = p->lex.t;
            sw_skip_parameters(p);
            sw_parse_generic_skip(p);
            continue;
        }
        if (extension)
            sw_die(p->lex.t.line, "expected a method, property or typealias in enum extension");
        if (p->lex.t.kind != SW_ID || strcmp(p->lex.t.text, "case"))
            sw_die(p->lex.t.line, "expected 'case', 'var' or 'func' in enum");
        sw_next(&p->lex);
        for (;;) {
            if (p->lex.t.kind != SW_ID)
                sw_die(p->lex.t.line, "expected an enum case name");
            char cname[48];
            cf_str_copy(cname, sizeof(cname), p->lex.t.text);
            int cline = p->lex.t.line;
            sw_next(&p->lex);
            if (sw_static_let(p, en->type_id, cname))
                sw_die(cline, "enum case conflicts with static constant '%s'", cname);
            if (en->ncases == SW_MAX_ENUM_CASES)
                sw_die(cline, "too many enum cases");
            SwEnumCase *ec = &en->cases[en->ncases];
            memset(ec, 0, sizeof(*ec));
            ec->value = en->ncases;
            snprintf(ec->name, sizeof(ec->name), "%s", cname);
            if (en->integer_raw) {
                if (sw_accept_sym(p, "=")) {
                    if (sw_accept_sym(p, "-")) sw_negative_literal(p, SW_TYPE_INT);
                    if (p->lex.t.kind != SW_INT) sw_die(cline, "expected integer raw value");
                    ec->raw_bits = p->lex.t.value;
                    sw_next(&p->lex);
                } else if (en->ncases) {
                    int64_t previous = en->cases[en->ncases - 1].raw_bits;
                    if (previous == INT64_MAX) sw_die(cline, "enum raw value overflows Int");
                    ec->raw_bits = previous + 1;
                }
                if (en->raw_integer_type != SW_TYPE_INT &&
                    (ec->raw_bits < 0 || ec->raw_bits > sw_integer_bound(p, en->raw_integer_type, 1)))
                    sw_die(cline, "enum raw value out of range");
                for (int i = 0; i < en->ncases; i++)
                    if (ec->raw_bits == en->cases[i].raw_bits) sw_die(cline, "duplicate enum raw value");
            } else if (en->double_raw) {
                sw_expect_sym(p, "=");
                int negative = sw_accept_sym(p, "-");
                sw_contextual_number(&p->lex.t, SW_TYPE_DOUBLE);
                if (p->lex.t.kind != SW_DOUBLE) sw_die(cline, "expected a floating-point raw value");
                if (negative) sw_negative_literal(p, SW_TYPE_DOUBLE);
                ec->raw_bits = p->lex.t.value;
                double value;
                memcpy(&value, &ec->raw_bits, sizeof(value));
                for (int i = 0; i < en->ncases; i++) {
                    double prior;
                    memcpy(&prior, &en->cases[i].raw_bits, sizeof(prior));
                    if (value == prior) sw_die(cline, "duplicate enum raw value");
                }
                sw_next(&p->lex);
            } else if (en->string_raw) {
                if (sw_accept_sym(p, "=")) {
                    if (p->lex.t.kind != SW_STR || p->lex.t.interp)
                        sw_die(cline, "expected a string literal as the raw value");
                    if (p->lex.t.value > SW_MAX_STRING)
                        sw_die(cline, "enum raw value exceeds the %d-byte limit", SW_MAX_STRING);
                    ec->raw_len = (int)p->lex.t.value;
                    memcpy(ec->raw, p->lex.t.text, ec->raw_len);
                    sw_next(&p->lex);
                } else {
                    ec->raw_len = (int)strlen(cname);
                    strcpy(ec->raw, cname);
                }
                for (int i = 0; i < en->ncases; i++)
                    if (ec->raw_len == en->cases[i].raw_len &&
                        !memcmp(ec->raw, en->cases[i].raw, ec->raw_len))
                        sw_die(cline, "duplicate enum raw value");
            }
            if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "(")) {
                if (en->string_raw || en->double_raw || en->integer_raw) sw_die(cline, "raw enum cases cannot have payloads");
                sw_next(&p->lex);
                while (!(p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, ")"))) {
                    if (ec->nfields == SW_MAX_FIELDS)
                        sw_die(cline, "too many payload fields in '%s'", cname);
                    SwSave save = {p->lex.pos, p->lex.line, p->lex.t};
                    char label[32] = "";
                    if (p->lex.t.kind == SW_ID) {
                        SwToken lab = p->lex.t;
                        sw_next(&p->lex);
                        if (sw_accept_sym(p, ":")) {
                            if (strcmp(lab.text, "_") != 0)
                                cf_str_copy(label, sizeof(label), lab.text);
                        } else {
                            p->lex.pos = save.pos;
                            p->lex.line = save.line;
                            p->lex.t = save.t;
                        }
                    }
                    int fi = ec->nfields++;
                    snprintf(ec->field_names[fi], sizeof(ec->field_names[fi]), "%s", label);
                    ec->field_types[fi] = sw_stored_type(p, &ec->deferred[fi], cname);
                    if (!sw_accept_sym(p, ",")) break;
                }
                sw_expect_sym(p, ")");
                if (ec->nfields > 0) en->has_payload = en->pending_layout = 1;
            }
            for (int i = 0; i < en->ncases; i++) {
                SwEnumCase *other = &en->cases[i];
                if (strcmp(other->name, cname) || other->nfields != ec->nfields) continue;
                int j = 0;
                while (j < ec->nfields && !strcmp(other->field_names[j], ec->field_names[j])) j++;
                if (j == ec->nfields) sw_die(cline, "duplicate enum case '%s'", cname);
            }
            en->ncases++;
            if (!sw_accept_sym(p, ",")) break;
        }
        (void)sw_accept_sym(p, ";");
    }
    sw_expect_sym(p, "}");
    (void)sw_accept_sym(p, ";");
    p->type_scope = outer;
}


int sw_derivable_field(SwiftParser *p, int type, int coding) {
    while (sw_is_optional(p, type)) type = p->types[type].inner;
    switch (p->types[type].kind) {
    case SW_T_INT: case SW_T_UINT64: case SW_T_BOOL: case SW_T_STRING:
    case SW_T_DATE: case SW_T_UUID: case SW_T_ARRAY: return 1;
    case SW_T_DOUBLE: return 1;
    case SW_T_INT32: case SW_T_INT64: case SW_T_UINT8: case SW_T_UINT16: case SW_T_UINT32: return 1;
    case SW_T_FLOAT: return 1;
    case SW_T_RANGE: return coding != SW_DERIVE_ENCODE;
    case SW_T_URL: return 1;
    case SW_T_DATA: return 1;
    case SW_T_CLASS: return !coding && p->classes[p->types[type].ref].equality_core;
    case SW_T_DICT:
        return (!coding || p->types[type].ref == SW_TYPE_STRING) &&
               sw_derivable_field(p, p->types[type].inner, coding);
    case SW_T_ENUM: {
        SwEnum *en = &p->enums[p->types[type].ref];
        if (coding == SW_DERIVE_DECODE) return en->decodable;
        return coding ? en->codable : en->equatable || !en->has_payload;
    }
    case SW_T_SET:
    case SW_T_VALUE_ARRAY: return sw_derivable_field(p, p->types[type].inner, coding);
    case SW_T_STRUCT: {
        SwStruct *nested = &p->structs[p->types[type].ref];
        if (coding == SW_DERIVE_DECODE) return nested->decodable;
        return coding ? nested->codable : nested->equatable;
    }
    default: return 0;
    }
}

/* A later declaration may supply a stored field's type. Keep its spelling
 * until layout, without inserting a provisional type into the type table. */
static int sw_after_type_arguments(SwLexer *look) {
    int depth = 1;
    sw_next(look);
    while (depth > 0 && look->t.kind != SW_EOF) {
        if (look->t.kind == SW_SYM) {
            if (!strcmp(look->t.text, "<")) depth++;
            else if (!strcmp(look->t.text, ">")) depth--;
            else if (!strcmp(look->t.text, ">>")) depth -= 2;
            else if (!strcmp(look->t.text, "}")) break;
        }
        sw_next(look);
    }
    return depth == 0;
}

int sw_stored_type(SwiftParser *p, SwDeferredType *deferred, const char *name) {
    SwLexer look = p->lex;
    /* A tuple can refer to types declared in later files. Replay the entire
     * type, including labels and optional suffixes, during layout. */
    if (p->collecting_declarations && p->generic_type_decl < 0 && !deferred->line &&
        look.t.kind == SW_SYM && !strcmp(look.t.text, "(")) {
        int depth = 1, tuple = 0, unresolved = 0, optionals = 0;
        sw_next(&look);
        while (depth && look.t.kind != SW_EOF) {
            if (look.t.kind == SW_ID) {
                SwLexer next = look;
                sw_next(&next);
                if (!(next.t.kind == SW_SYM && !strcmp(next.t.text, ":")) &&
                    sw_named_type(p, look.t.text) < 0) unresolved = 1;
            } else if (look.t.kind == SW_SYM) {
                if (!strcmp(look.t.text, "(")) depth++;
                else if (!strcmp(look.t.text, ")")) depth--;
                else if (!strcmp(look.t.text, ",") && depth == 1) tuple = 1;
                else if (!strcmp(look.t.text, "}")) break;
            }
            sw_next(&look);
        }
        while (look.t.kind == SW_SYM && !strcmp(look.t.text, "?")) {
            optionals++;
            sw_next(&look);
        }
        if (!depth && tuple && unresolved &&
            (look.t.kind != SW_SYM || !strcmp(look.t.text, ";") || !strcmp(look.t.text, "}") ||
             !strcmp(look.t.text, "@") || !strcmp(look.t.text, ",") || !strcmp(look.t.text, ")"))) {
            strcpy(deferred->name, "(");
            deferred->optionals = optionals;
            deferred->line = p->lex.t.line;
            deferred->application_pos = p->lex.pos;
            deferred->dict_key = -1;
            p->lex = look;
            return -1;
        }
        look = p->lex;
    }
    int bracketed = look.t.kind == SW_SYM && !strcmp(look.t.text, "[");
    int dict_key = -1;
    if (bracketed) sw_next(&look);
    SwToken token = look.t;
    if (token.kind != SW_ID) return sw_parse_type(p);
    sw_next(&look);
    if (bracketed && look.t.kind == SW_SYM && !strcmp(look.t.text, ":")) {
        dict_key = sw_named_type(p, token.text);
        if (dict_key < 0) return sw_parse_type(p);
        sw_next(&look);
        token = look.t;
        if (token.kind != SW_ID) return sw_parse_type(p);
        sw_next(&look);
    }
    if (p->generic_type_decl >= 0) {
        SwGenericType *gt = &p->gen_types[p->generic_type_decl];
        for (int i = 0; i < gt->ntypes; i++)
            if (!strcmp(token.text, gt->tnames[i])) return sw_parse_type(p);
    }
    if (p->imports_foundation && (!strcmp(token.text, "NSMapTable") || !strcmp(token.text, "NSAttributedString"))) return sw_parse_type(p);
    if (sw_simd_width(p, token.text)) return sw_parse_type(p);
    int template_alias = 0;
    if (look.t.kind == SW_SYM && !strcmp(look.t.text, "<"))
        for (int i = 0; i < p->module_alias_count; i++)
            if (p->module_alias_bare[i] && !strcmp(token.text, p->module_alias_names[i])) {
                template_alias = 1;
                break;
            }
    /* A generic specialization can depend on conformances from extensions.
     * Replay its arguments in the layout pass, after collecting extensions. */
    if (!bracketed && p->collecting_declarations && p->generic_type_decl < 0 &&
        !deferred->line && look.t.kind == SW_SYM && !strcmp(look.t.text, "<") &&
        (template_alias || sw_gen_type_find(p, token.text) || p->protocol_decl >= 0)) {
        int complete = sw_after_type_arguments(&look);
        if (complete && (look.t.kind != SW_SYM || !strcmp(look.t.text, ";") || !strcmp(look.t.text, "}") ||
                       (p->protocol_decl >= 0 && !strcmp(look.t.text, "{")) ||
                       !strcmp(look.t.text, "@") || !strcmp(look.t.text, ",") || !strcmp(look.t.text, ")"))) {
            if (strlen(token.text) >= sizeof(deferred->name)) sw_die(token.line, "type name is too long");
            strcpy(deferred->name, token.text);
            deferred->line = token.line;
            deferred->application_pos = p->lex.pos;
            deferred->dict_key = -1;
            p->lex = look;
            return -1;
        }
    }
    /* A known outer type can acquire a nested type in a later extension. */
    int dotted = look.t.kind == SW_SYM && !strcmp(look.t.text, ".") &&
        (sw_enum_find(p, token.text) || sw_struct_find(p, token.text) || sw_class_find(p, token.text));
    int array = bracketed && dict_key < 0;
    if (!strcmp(token.text, "Unicode") || !strcmp(token.text, "ArraySlice") || !strcmp(token.text, "Span") ||
        !strcmp(token.text, "UnsafePointer") || !strcmp(token.text, "UnsafeMutablePointer") ||
        !strcmp(token.text, "any") || !strcmp(token.text, "Range") || !strcmp(token.text, "ClosedRange") ||
        (!dotted && sw_named_type(p, token.text) >= 0) ||
        sw_gen_type_find(p, token.text) || !strcmp(token.text, "ContinuousClock") ||
        !strcmp(token.text, "AsyncStream") || !strcmp(token.text, "AsyncThrowingStream") ||
        ((!strcmp(token.text, "Result") || !strcmp(token.text, "KeyPath")) && look.t.kind == SW_SYM && !strcmp(look.t.text, "<")) ||
        !strcmp(token.text, "CheckedContinuation") || !strcmp(token.text, "Task") || !strcmp(token.text, "Set"))
        return sw_parse_type(p);
    /* The enclosing declaration may be in a later source file. */
    while (look.t.kind == SW_SYM && !strcmp(look.t.text, ".")) {
        sw_next(&look);
        if (look.t.kind != SW_ID) return sw_parse_type(p);
        size_t used = strlen(token.text);
        if (used + 1 + strlen(look.t.text) >= sizeof(deferred->name))
            sw_die(token.line, "type name is too long");
        token.text[used] = '.';
        strcpy(token.text + used + 1, look.t.text);
        sw_next(&look);
    }
    if (strlen(token.text) >= sizeof(deferred->name))
        sw_die(token.line, "type name is too long");
    if (bracketed) {
        if (look.t.kind != SW_SYM || strcmp(look.t.text, "]")) return sw_parse_type(p);
        sw_next(&look);
    }
    p->lex = look;
    int depth = 0;
    while (p->lex.t.kind == SW_SYM && (!strcmp(p->lex.t.text, "?") ||
           !strcmp(p->lex.t.text, "!") || !strcmp(p->lex.t.text, "??"))) {
        depth += (int)strlen(p->lex.t.text);
        if (depth >= SW_MAX_WIRES) sw_die(token.line, "too many nested optionals");
        sw_next(&p->lex);
    }
    if (deferred->line) {
        if (strcmp(deferred->name, token.text) || deferred->optionals != depth ||
            deferred->array != array || deferred->dict_key != dict_key)
            sw_die(token.line, "initializer type differs from field '%s'", name);
    } else {
        strcpy(deferred->name, token.text);
        deferred->line = token.line;
        deferred->optionals = depth;
        deferred->array = array;
        deferred->dict_key = dict_key;
    }
    return -1;
}

int sw_resolve_stored_type(SwiftParser *p, const SwDeferredType *deferred) {
    if (deferred->application_pos) {
        SwLexer saved = p->lex;
        p->lex.pos = deferred->application_pos;
        p->lex.line = deferred->line;
        p->lex.t = (SwToken){.kind = deferred->name[0] == '(' ? SW_SYM : SW_ID, .line = deferred->line};
        strcpy(p->lex.t.text, deferred->name);
        int type = sw_parse_type(p);
        p->lex = saved;
        return type;
    }
    int type = sw_type_lookup(p, deferred->name, deferred->line);
    if (sw_is_protocol(p, type) && p->protocols[p->types[type].ref].nassocs)
        sw_die(deferred->line, "protocol with associated types cannot be stored");
    if (deferred->array) type = sw_array_type(p, type, deferred->line);
    if (deferred->dict_key >= 0)
        type = sw_dict_type(p, deferred->dict_key, type, deferred->line);
    for (int j = 0; j < deferred->optionals; j++)
        type = sw_type_intern(p, SW_T_OPTIONAL, 0, type);
    return type;
}

static int sw_default_constructible(SwiftParser *p, int type) {
    return sw_is_class(p, type) || p->types[type].kind == SW_T_DATE || p->types[type].kind == SW_T_UUID ||
           p->types[type].kind == SW_T_JSON_ENCODER;
}

static void sw_resolve_enum_default(SwiftParser *p, int type, SwToken *token) {
    if (p->types[type].kind != SW_T_ENUM)
        sw_die(token->line, "enum case default requires an enum type");
    SwEnum *en = &p->enums[p->types[type].ref];
    int ci = sw_enum_case_index(p, en, token->text, token->line);
    if (en->cases[ci].nfields)
        sw_die(token->line, "enum default '%s' requires a payload", token->text);
    token->value = en->cases[ci].value;
}

/* Associated values can contain structs whose fields are declared in a
 * later file. Only inline fields contribute to recursive layout. */
void sw_layout_enum(SwiftParser *p, SwEnum *en) {
    if (en->laying_out) sw_die(en->decl_line, "recursive value layout for '%s'", en->name);
    int outer = p->type_scope;
    p->type_scope = en->type_id;
    en->laying_out = 1;
    en->payload_nvals = 0;
    for (int i = 0; i < en->ncases; i++) {
        SwEnumCase *ec = &en->cases[i];
        ec->total_nvals = 0;
        for (int j = 0; j < ec->nfields; j++) {
            if (ec->field_types[j] < 0)
                ec->field_types[j] = sw_resolve_stored_type(p, &ec->deferred[j]);
            ec->field_off[j] = ec->total_nvals;
            ec->total_nvals += sw_type_nvals(p, ec->field_types[j]);
            if (ec->total_nvals >= SW_MAX_WIRES)
                sw_die(en->decl_line, "enum payload exceeds the wire limit");
        }
        if (ec->total_nvals > en->payload_nvals) en->payload_nvals = ec->total_nvals;
    }
    en->pending_layout = en->laying_out = 0;
    p->type_scope = outer;
}

static int sw_static_type(SwiftParser *p, SwStaticLet *item);

void sw_layout_struct(SwiftParser *p, SwStruct *sd) {
    if (sd->laying_out) sw_die(sd->decl_line, "recursive value layout for '%s'", sd->name);
    int outer = p->type_scope;
    p->type_scope = sd->type_id;
    sd->laying_out = 1;
    sd->total_nvals = 0;
    for (int i = 0; i < sd->nfields; i++) {
        int type = sd->fields[i].type;
        SwToken *def = &sd->defaults[i];
        if (def->kind == SW_STATIC_INIT) {
            int inferred = sw_static_type(p, &p->static_lets[def->value]);
            if (type < 0 && !sd->deferred[i].name[0]) type = inferred;
            if (type < 0) type = sw_resolve_stored_type(p, &sd->deferred[i]);
            if (type != inferred) sw_die(def->line, "field initializer type mismatch");
        } else if (type < 0) type = sw_resolve_stored_type(p, &sd->deferred[i]);
        sd->fields[i].type = type;
        if (sd->fields[i].is_weak) {
            int inner = sw_is_optional(p, type) ? p->types[type].inner : -1;
            if (!sw_is_class(p, inner) || p->classes[p->types[inner].ref].nsobject ||
                p->classes[p->types[inner].ref].view_dealloc || p->classes[p->types[inner].ref].url_protocol)
                sw_die(sd->decl_line, "weak requires an optional native Swift class");
        }
        if (sd->fields[i].unsafe_unowned && !sw_is_class(p, type))
            sw_die(sd->decl_line, "unowned(unsafe) struct field requires a class");
        if (def->kind == SW_ENUM_DEFAULT) sw_resolve_enum_default(p, type, def);
        if (def->kind == SW_ID && strcmp(def->text, "nil") && strcmp(def->text, "true") &&
            strcmp(def->text, "false") && !sw_default_constructible(p, type))
            sw_die(def->line, "constructor default requires a class, Date, UUID or JSONEncoder");
        /* Array and dictionary fields store only a base and count. */
        sd->field_off[i] = sd->total_nvals;
        sd->total_nvals += sw_type_nvals(p, type);
    }
    if (sd->total_nvals > SW_MAX_WIRES)
        sw_die(sd->decl_line, "struct '%s' needs %d words, exceeding the flattened wire limit of %d",
               sd->name, sd->total_nvals, SW_MAX_WIRES);
    for (int i = 0; i < sd->nmethods; i++) {
        SwFunc *m = &sd->methods[i];
        if (!m->is_generic && (sw_value_arg_count(sd->total_nvals)) + m->flat_arity > MAX_CALL_ARGS)
            sw_die(sd->decl_line, "too many flattened parameters in method '%s'", m->name);
    }
    sd->pending_layout = sd->laying_out = 0;
    p->type_scope = outer;
}

/* Distinguish an already declared static binding from a constructor,
 * an enum case or a built-in property such as Date.now. */
static SwStaticLet *sw_initializer_constant(SwiftParser *p, const char *name) {
    SwStaticLet *item = sw_static_let(p, p->type_scope, name);
    const char *scope = sw_scope_name(p);
    if (item || !scope) return item;
    char parent[SW_QUALIFIED_NAME_SIZE];
    snprintf(parent, sizeof(parent), "%s", scope);
    char *dot;
    while ((dot = strrchr(parent, '.'))) {
        *dot = 0;
        int type = sw_named_type(p, parent);
        if (type >= 0 && (item = sw_static_let(p, type, name))) return item;
    }
    return NULL;
}

static SwStaticLet *sw_qualified_default(SwiftParser *p, SwStruct *sd) {
    SwLexer look = p->lex;
    int owner = sd && !strcmp(look.t.text, "Self") ? sd->type_id : sw_named_type(p, look.t.text);
    if (owner < 0) return NULL;
    sw_next(&look);
    if (look.t.kind != SW_SYM || strcmp(look.t.text, ".")) return NULL;
    sw_next(&look);
    if (look.t.kind != SW_ID) return NULL;
    return sw_static_let(p, owner, look.t.text);
}

int sw_escaping_attribute(SwiftParser *p) {
    if (p->lex.t.kind != SW_SYM || strcmp(p->lex.t.text, "@")) return 0;
    SwLexer look = p->lex;
    sw_next(&look);
    if (look.t.kind != SW_ID || strcmp(look.t.text, "escaping")) return 0;
    sw_next(&look);
    p->lex = look;
    return 1;
}


void sw_parse_noop(SwiftParser *p, int type, int line) {
    SwType param = p->types[type];
    SwSave body = {p->lex.pos, p->lex.line, p->lex.t};
    sw_expect_sym(p, "{");
    if (param.ref) {
        int arg = param.ref - 1;
        for (;;) {
            if (strcmp(p->lex.t.text, "_")) sw_die(line, "expected ignored callback parameter");
            sw_next(&p->lex);
            if (p->types[arg].kind != SW_T_PARAM_LIST) break;
            arg = p->types[arg].inner;
            sw_expect_sym(p, ",");
        }
        if (p->lex.t.kind != SW_ID || strcmp(p->lex.t.text, "in"))
            sw_die(line, "expected 'in' in callback default");
        body.pos = p->lex.pos;
        body.line = p->lex.line;
        sw_next(&p->lex);
    }
    sw_expect_sym(p, "}");
    p->pending_noop[type] = body;
}

/* Defer string-backed raw values until static members and globals are
 * resolved. The emitted initializer still checks the result type. */
static int sw_raw_string_default(SwiftParser *p) {
    if (p->lex.t.kind != SW_ID) return 0;
    SwLexer look = p->lex;
    sw_next(&look);
    while (look.t.kind == SW_SYM && !strcmp(look.t.text, ".")) {
        sw_next(&look);
        if (look.t.kind != SW_ID) break;
        int raw = !strcmp(look.t.text, "rawValue");
        sw_next(&look);
        if (raw && !(look.t.kind == SW_SYM && !strcmp(look.t.text, "."))) {
            p->lex = look;
            return 1;
        }
    }
    return 0;
}

int sw_locale_identifier_expr(SwiftParser *p) {
    SwLexer saved = p->lex;
    if (!p->imports_foundation || p->lex.t.kind != SW_ID || strcmp(p->lex.t.text, "Locale")) return 0;
    if (!cf_target_darwin() || (g_cf.cli_flags & CLI_VERILOG))
        sw_die(p->lex.t.line, "Locale.current.identifier requires native macOS");
    sw_next(&p->lex);
    if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "(")) {
        p->lex = saved;
        return 0;
    }
    sw_expect_sym(p, ".");
    sw_expect_word(p, "current");
    sw_expect_sym(p, ".");
    sw_expect_word(p, "identifier");
    return 1;
}

/* Omitted arguments are replayed at the call site. Restrict the saved
 * expression to literals so it cannot capture a caller's local variables. */
static void sw_default_literal(SwiftParser *p) {
    int line = p->lex.t.line;
    sw_nest_enter(p, line);
    if (sw_accept_sym(p, ".")) {
        if (p->lex.t.kind != SW_ID) sw_die(line, "expected enum case");
        sw_next(&p->lex);
        if (sw_accept_sym(p, "(")) {
            sw_default_literal(p);
            sw_expect_sym(p, ")");
        }
    } else if (sw_accept_sym(p, "[")) {
        if (!sw_accept_sym(p, "]")) {
            if (!sw_accept_sym(p, ":")) {
                do {
                    sw_default_literal(p);
                    if (sw_accept_sym(p, ":")) sw_default_literal(p);
                } while (sw_accept_sym(p, ","));
            }
            sw_expect_sym(p, "]");
        }
    } else {
        SwToken *t = &p->lex.t;
        if (!(t->kind == SW_INT || t->kind == SW_DOUBLE || (t->kind == SW_STR && !t->interp) ||
              (t->kind == SW_ID && (!strcmp(t->text, "true") || !strcmp(t->text, "false")))))
            sw_die(line, "expected literal enum payload default");
        sw_next(&p->lex);
    }
    sw_nest_leave(p);
}

static int sw_actor_default_index(SwiftParser *p, int type, SwToken token) {
    SwActor *ac = &p->actors[p->types[type].ref];
    for (int i = 0; i < ac->ninstances; i++)
        if (token.kind == SW_ID && !strcmp(token.text, ac->inst[i].static_name)) return i;
    sw_die(token.line, "unknown static actor instance '%s.%s'", ac->name, token.text);
    return -1;
}

/* Nonempty collections are checked by the expression parser after all
 * element types are known. Leave [] and [:] to the empty default path. */
static int sw_collection_expression(SwiftParser *p, int line) {
    SwLexer look = p->lex;
    sw_next(&look);
    if (look.t.kind == SW_SYM && (!strcmp(look.t.text, "]") || !strcmp(look.t.text, ":"))) return 0;
    int depth = 1;
    while (depth) {
        if (look.t.kind == SW_EOF) sw_die(line, "unterminated collection initializer");
        if (look.t.kind == SW_SYM) {
            if (!strcmp(look.t.text, "[")) depth++;
            if (!strcmp(look.t.text, "]")) depth--;
        }
        sw_next(&look);
    }
    p->lex = look;
    return 1;
}

/* A constructor default is evaluated for each omitted argument. Record
 * its name here so a class declared later can be resolved during layout. */
static int sw_struct_field_type(SwiftParser *p, SwStruct *sd, int i, int declare, SwInitializer *parameter) {
    int annotated = sw_accept_sym(p, ":");
    if (parameter && !annotated) sw_die(p->lex.t.line, "expected initializer parameter type");
    int escaping = parameter && sw_escaping_attribute(p);
    int type = parameter ? sw_parse_type(p) : annotated ? sw_stored_type(p, &sd->deferred[i], sd->fields[i].name) : -1;
    if (escaping && p->types[type].kind != SW_T_CALLBACK && p->types[type].kind != SW_T_MAIN_CALLBACK)
        sw_die(p->lex.t.line, "@escaping requires a function type");
    SwToken *dest = parameter ? &parameter->defaults[i] : &sd->defaults[i];
    if (!sw_accept_sym(p, "=")) {
        if (!annotated) sw_die(p->lex.t.line, "expected a field type or initializer");
        return type;
    }
    if (parameter && p->types[type].kind == SW_T_CALLBACK && p->lex.t.kind == SW_SYM &&
        !strcmp(p->lex.t.text, "{") && cf_target_darwin() && !(g_cf.cli_flags & CLI_VERILOG)) {
        SwType result = p->types[p->types[type].inner];
        if (result.kind != SW_T_EFFECT_RESULT || result.ref != SW_ASYNC || p->types[result.inner].kind != SW_T_UNIT)
            sw_die(p->lex.t.line, "expected an async Void callback default");
        *dest = p->lex.t;
        sw_parse_noop(p, type, dest->line);
        return type;
    }
    int negative = sw_accept_sym(p, "-");
    sw_contextual_number(&p->lex.t, type);
    if (negative) sw_negative_literal(p, type);
    SwToken token = p->lex.t;
    /* A field may read a property of a static value from a later file.
     * Replay the expression after collecting its owner and member types. */
    if (!parameter && declare && annotated && token.kind == SW_ID) {
        SwLexer look = p->lex;
        int members = 0;
        sw_next(&look);
        while (look.t.kind == SW_SYM && !strcmp(look.t.text, ".")) {
            sw_next(&look);
            if (look.t.kind != SW_ID) break;
            members++;
            sw_next(&look);
        }
        if (members >= 2 && (look.t.kind == SW_ID || !strcmp(look.t.text, ";") ||
                            !strcmp(look.t.text, "}") || !strcmp(look.t.text, "@"))) {
            if (g_cf.core_count >= MAX_CORES) sw_die(token.line, "too many field initializers");
            token.kind = SW_FIELD_INIT;
            token.value = g_cf.core_count++;
            *dest = token;
            p->lex = look;
            return type;
        }
    }
    SwStaticLet *binding = token.kind == SW_ID ? sw_qualified_default(p, sd) : NULL;
    int qualified = binding != NULL;
    if (!binding && parameter && token.kind == SW_ID)
        binding = sw_initializer_constant(p, token.text);
    int inferred = -1;
    if (token.kind == SW_DOUBLE) {
        inferred = SW_TYPE_DOUBLE;
    } else if (token.kind == SW_INT || token.kind == SW_UINT) {
        if (token.kind == SW_UINT && (type < 0 || p->types[type].kind != SW_T_UINT64))
            sw_die(token.line, "integer literal is too large for Int");
        inferred = sw_integer_field_type(p, type, token);
    } else if (token.kind == SW_STR && !token.interp) {
        inferred = SW_TYPE_STRING;
    } else if (token.kind == SW_ID && (!strcmp(token.text, "true") || !strcmp(token.text, "false"))) {
        inferred = SW_TYPE_BOOL;
        token.value = !strcmp(token.text, "true");
    } else if (token.kind == SW_ID && !strcmp(token.text, "nil")) {
        if (!annotated || !(type < 0 ? sd->deferred[i].optionals : sw_is_optional(p, type)))
            sw_die(token.line, "nil default requires an optional field type");
        inferred = type;
    } else if (token.kind == SW_SYM && !strcmp(token.text, ".")) {
        sw_next(&p->lex);
        if (!annotated || p->lex.t.kind != SW_ID)
            sw_die(token.line, "expected an enum case with an explicit type");
        token = p->lex.t;
        if (parameter && p->types[type].kind == SW_T_FILE_MANAGER && !strcmp(token.text, "default")) {
            *dest = token;
            sw_next(&p->lex);
            return type;
        }
        if (parameter && sw_is_actor(p, type)) {
            token.value = sw_actor_default_index(p, type, token);
            token.kind = SW_ACTOR_DEFAULT;
            *dest = token;
            sw_next(&p->lex);
            return type;
        }
        if (parameter && sw_is_struct(p, type) && !strcmp(token.text, "init")) {
            token.kind = SW_STRUCT_DEFAULT;
            token.value = p->lex.pos;
            sw_next(&p->lex);
            sw_expect_sym(p, "(");
            sw_expect_sym(p, ")");
            *dest = token;
            return type;
        }
        SwStaticLet *item = parameter ? sw_static_let(p, type, token.text) : NULL;
        if (item && !item->task_local) {
            if (item->type != type) sw_die(token.line, "static default has the wrong type");
            token = item->literal;
        } else {
            token.kind = SW_ENUM_DEFAULT;
            if (parameter && sw_is_enum(p, type)) {
                SwEnum *en = &p->enums[p->types[type].ref];
                int ci = sw_enum_case_index(p, en, token.text, token.line);
                SwEnumCase *ec = &en->cases[ci];
                if (ec->nfields == 1 && !ec->field_names[0][0]) {
                    SwTKind kind = p->types[ec->field_types[0]].kind;
                    if (kind == SW_T_INT || kind == SW_T_DOUBLE || kind == SW_T_BOOL) {
                        sw_next(&p->lex);
                        sw_expect_sym(p, "(");
                        token.kind = SW_ENUM_SCALAR_DEFAULT;
                        if (kind == SW_T_BOOL) {
                            if (p->lex.t.kind != SW_ID || (strcmp(p->lex.t.text, "true") && strcmp(p->lex.t.text, "false")))
                                sw_die(token.line, "expected Boolean enum payload");
                            token.value = !strcmp(p->lex.t.text, "true");
                        } else {
                            int negative = sw_accept_sym(p, "-");
                            sw_contextual_number(&p->lex.t, ec->field_types[0]);
                            if (negative) sw_negative_literal(p, ec->field_types[0]);
                            if (p->lex.t.kind != (kind == SW_T_INT ? SW_INT : SW_DOUBLE))
                                sw_die(token.line, "expected numeric enum payload");
                            token.value = p->lex.t.value;
                        }
                        sw_next(&p->lex);
                        sw_expect_sym(p, ")");
                        *dest = token;
                        return type;
                    }
                    if (kind == SW_T_DICT || kind == SW_T_ARRAY || kind == SW_T_VALUE_ARRAY ||
                        kind == SW_T_SET || kind == SW_T_STRING) {
                        token.kind = SW_ENUM_LITERAL_DEFAULT;
                        token.value = p->lex.pos;
                        sw_next(&p->lex);
                        sw_expect_sym(p, "(");
                        sw_default_literal(p);
                        sw_expect_sym(p, ")");
                        *dest = token;
                        return type;
                    }
                }
            }
            if (parameter) sw_resolve_enum_default(p, type, &token);
        }
        inferred = type;
    } else if (token.kind == SW_SYM && !strcmp(token.text, "[")) {
        if (!parameter && declare && annotated && sw_collection_expression(p, token.line)) {
            if (g_cf.core_count >= MAX_CORES) sw_die(token.line, "too many field initializers");
            token.kind = SW_FIELD_INIT;
            token.value = g_cf.core_count++;
            *dest = token;
            return type;
        }
        sw_next(&p->lex);
        int collection = sw_is_optional(p, type) ? p->types[type].inner : type;
        if (sw_accept_sym(p, ":")) {
            if (!annotated || !(type < 0 ? sd->deferred[i].dict_key >= 0 : p->types[collection].kind == SW_T_DICT))
                sw_die(token.line, "empty dictionary default requires a dictionary field type");
            sw_expect_sym(p, "]");
            if (declare) *dest = token;
            return type;
        }
        if (!annotated || !(type < 0 ? sd->deferred[i].array :
              (sw_is_array(p, collection) || p->types[collection].kind == SW_T_VALUE_ARRAY ||
               p->types[collection].kind == SW_T_SET || sw_is_option_set(p, collection))))
            sw_die(token.line, "empty array default requires an array field type");
        sw_expect_sym(p, "]");
        if (declare) *dest = token;
        return type;
    } else if (binding) {
        if (qualified) {
            sw_next(&p->lex);
            sw_expect_sym(p, ".");
        }
        if (binding->task_local) sw_die(token.line, "expected a static constant");
        token = binding->literal;
        inferred = binding->type;
        if (!parameter && declare && token.kind == SW_STATIC_INIT) {
            /* The constructor or alias may be declared later in the module.
             * Check any explicit annotation when layout resolves both types. */
            *dest = token;
            sw_next(&p->lex);
            return annotated ? type : inferred;
        }
        if (inferred < 0) sw_die(token.line, "unresolved static field default");
    } else if (!parameter && declare && (sw_locale_identifier_expr(p) ||
               ((!annotated || type == SW_TYPE_STRING) && sw_raw_string_default(p)))) {
        if (annotated && type != SW_TYPE_STRING) sw_die(token.line, "field initializer type mismatch");
        if (g_cf.core_count >= MAX_CORES) sw_die(token.line, "too many field initializers");
        token.kind = SW_FIELD_INIT;
        token.value = g_cf.core_count++;
        *dest = token;
        return SW_TYPE_STRING;
    } else if (token.kind == SW_ID) {
        if (!parameter && sw_enum_find(p, token.text)) {
            SwLexer look = p->lex;
            sw_next(&look);
            if (look.t.kind == SW_SYM && !strcmp(look.t.text, ".")) {
                sw_next(&look);
                SwToken member = look.t;
                sw_next(&look);
                if (member.kind == SW_ID && strcmp(look.t.text, "(") && strcmp(look.t.text, ".")) {
                    int owner = sw_enum_find(p, token.text)->type_id;
                    if (annotated && type != owner) sw_die(token.line, "field initializer type mismatch");
                    member.kind = SW_ENUM_DEFAULT;
                    if (declare) *dest = member;
                    p->lex = look;
                    return owner;
                }
            }
        }
        inferred = parameter ? sw_parse_type(p) : sw_stored_type(p, &sd->deferred[i], sd->fields[i].name);
        if (parameter && inferred == type && p->types[type].kind == SW_T_DATA) {
            sw_expect_sym(p, "(");
            if (sw_accept_sym(p, ")")) {
                *dest = (SwToken){.kind = SW_STR, .line = token.line};
                return type;
            }
            if (p->lex.t.kind != SW_STR || p->lex.t.interp)
                sw_die(token.line, "Data default requires a literal UTF-8 view");
            *dest = p->lex.t;
            sw_next(&p->lex);
            sw_expect_sym(p, ".");
            sw_expect_word(p, "utf8");
            sw_expect_sym(p, ")");
            return type;
        }
        if (parameter && type == SW_TYPE_STRING && p->types[inferred].kind == SW_T_UUID) {
            sw_expect_sym(p, "(");
            sw_expect_sym(p, ")");
            sw_expect_sym(p, ".");
            sw_expect_word(p, "uuidString");
            token.kind = SW_UUID_DEFAULT;
            token.value = sw_accept_sym(p, ".");
            if (token.value) {
                sw_expect_word(p, "lowercased");
                sw_expect_sym(p, "(");
                sw_expect_sym(p, ")");
            }
            *dest = token;
            return type;
        }
        if (parameter && !sw_default_constructible(p, inferred))
            sw_die(token.line, "constructor default requires a class, Date, UUID or JSONEncoder");
        if (annotated && type != inferred) sw_die(token.line, "field initializer type mismatch");
        if (!parameter && declare && inferred >= 0 && p->types[inferred].kind == SW_T_DATE &&
            sw_accept_sym(p, ".")) {
            if (p->lex.t.kind != SW_ID) sw_die(token.line, "expected Date property");
            if (g_cf.core_count >= MAX_CORES) sw_die(token.line, "too many field initializers");
            token.kind = SW_FIELD_INIT;
            token.value = g_cf.core_count++;
            *dest = token;
            sw_next(&p->lex);
            return inferred;
        }
        if (!parameter && declare && p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "(")) {
            SwLexer look = p->lex;
            sw_next(&look);
            if (look.t.kind != SW_SYM || strcmp(look.t.text, ")") || sw_is_struct(p, inferred) ||
                (inferred >= 0 && p->types[inferred].kind == SW_T_DATA)) {
                if (g_cf.core_count >= MAX_CORES) sw_die(token.line, "too many field initializers");
                token.kind = SW_FIELD_INIT;
                token.value = g_cf.core_count++;
                *dest = token;
                sw_skip_parameters(p);
                return inferred;
            }
        }
        sw_expect_sym(p, "(");
        sw_expect_sym(p, ")");
        if (declare) *dest = token;
        return inferred;
    } else {
        sw_die(token.line, "unsupported struct field initializer");
    }
    if (annotated && type != inferred) sw_die(token.line, "field initializer type mismatch");
    if (declare) *dest = token;
    sw_next(&p->lex);
    return inferred;
}

/* Resolve initializer signatures once field layouts and static constants
 * are known. A parameter need not share a name or type with a stored field. */
int sw_thrown_type(SwiftParser *p, int line) {
    if (!sw_accept_sym(p, "(")) return 0;
    int error = sw_parse_type(p);
    sw_expect_sym(p, ")");
    SwProtocol *base = sw_protocol_requirement(p, "Error", line);
    if (error != base->type_id && !sw_type_conforms(p, error, (int)(base - p->protocols)))
        sw_die(line, "thrown type must conform to Error");
    return error + 1;
}

static void sw_resolve_initializer(SwiftParser *p, int owner, SwInitializer *init) {
    int ref = p->types[owner].ref;
    SwStruct *sd = sw_is_struct(p, owner) ? &p->structs[ref] : NULL;
    SwInitializer *list = sd ? sd->initializers :
        sw_is_protocol(p, owner) ? p->protocols[ref].init_requirements : p->enums[ref].initializers;
    SwLexer saved = p->lex;
    int outer = p->type_scope;
    p->type_scope = owner;
    SwSave sig = init->signature;
    p->lex.pos = sig.pos;
    p->lex.line = sig.line;
    p->lex.t = sig.t;
    if (sw_accept_sym(p, "?")) {
        if (sw_type_nvals(p, owner) >= SW_MAX_WIRES)
            sw_die(sig.line, "failable initializer result exceeds the wire limit");
        init->failable = 1;
    }
    sw_expect_sym(p, "(");
    while (!sw_accept_sym(p, ")")) {
        int i = init->nparams;
        if (i == SW_MAX_STRUCT_FIELDS) sw_die(sig.line, "too many initializer parameters");
        if (p->lex.t.kind != SW_ID) sw_die(p->lex.t.line, "expected initializer parameter name");
        cf_str_copy(init->labels[i], sizeof(init->labels[i]), p->lex.t.text);
        sw_next(&p->lex);
        const char *local = p->lex.t.kind == SW_ID ? p->lex.t.text : init->labels[i];
        for (int j = 0; j < i; j++)
            if (!strcmp(init->names[j], local))
                sw_die(p->lex.t.line, "duplicate initializer parameter");
        cf_str_copy(init->names[i], sizeof(init->names[i]), local);
        if (p->lex.t.kind == SW_ID) sw_next(&p->lex);
        int type = sw_struct_field_type(p, sd, i, 1, init);
        init->types[i] = type;
        init->nparams++;
        init->flat += sw_type_nvals(p, type);
        if (!sw_accept_sym(p, ",")) {
            sw_expect_sym(p, ")");
            break;
        }
    }
    if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "throws")) {
        if (sw_type_nvals(p, owner) >= SW_MAX_WIRES)
            sw_die(sig.line, "throwing initializer result exceeds the wire limit");
        if (init->failable) sw_die(sig.line, "throwing failable initializers are unsupported");
        init->throwing = 1;
        sw_next(&p->lex);
        init->error_type = sw_thrown_type(p, sig.line);
    }
    /* Keep scalar parameters in registers. Spill the widest remaining
     * operand until the complete initializer fits the call ABI. */
    while (init->flat > MAX_CALL_ARGS) {
        int largest = 1, index = -1;
        for (int i = 0; i < init->nparams; i++) {
            if (init->indirect & (UINT64_C(1) << i)) continue;
            int width = sw_type_nvals(p, init->types[i]);
            if (width > largest) {
                largest = width;
                index = i;
            }
        }
        if (index < 0 || (g_cf.cli_flags & CLI_VERILOG))
            sw_die(sig.line, "too many flattened initializer parameters");
        init->indirect |= UINT64_C(1) << index;
        init->flat -= largest - 1;
    }
    for (SwInitializer *other = list; other != init; other = other->next) {
        if (other->nparams != init->nparams) continue;
        int j = 0;
        while (j < init->nparams && other->types[j] == init->types[j] &&
               !strcmp(other->labels[j], init->labels[j])) j++;
        if (j == init->nparams) sw_die(sig.line, "duplicate %s initializer labels", sd ? "struct" : "enum");
    }
    init->body = (SwSave){p->lex.pos, p->lex.line, p->lex.t};
    p->lex = saved;
    p->type_scope = outer;
}

/* Each path ends by assigning the whole enum. A guard failure must
 * explicitly return, since the success path still initializes self. */
void sw_enum_init_path(SwiftParser *p, int owner, int early) {
    sw_nest_enter(p, p->lex.t.line);
    unsigned scope = p->var_count;
    while (p->lex.t.kind == SW_ID) {
        SwToken tok = p->lex.t;
        if (!strcmp(tok.text, "let") || !strcmp(tok.text, "var") || !strcmp(tok.text, "func")) {
            sw_stmt(p);
            continue;
        }
        int guard = !strcmp(tok.text, "guard");
        if (!guard && strcmp(tok.text, "if")) break;
        sw_next(&p->lex);
        unsigned before = p->var_count;
        uint32_t fail = cf_new_label(tok.line);
        sw_condition_clauses(p, fail);
        if (guard) {
            uint32_t success = cf_new_label(tok.line);
            sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, success);
            sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, fail);
            unsigned bound = p->var_count;
            p->var_count = before;
            sw_expect_word(p, "else");
            sw_expect_sym(p, "{");
            sw_enum_init_path(p, owner, 1);
            sw_expect_sym(p, "}");
            p->var_count = bound;
            sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, success);
            continue;
        }
        SwLexer body = p->lex;
        sw_skip_block(p);
        int has_else = p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "else");
        p->lex = body;
        sw_expect_sym(p, "{");
        sw_enum_init_path(p, owner, early || !has_else);
        sw_expect_sym(p, "}");
        p->var_count = before;
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, fail);
        if (!has_else) continue;
        sw_expect_word(p, "else");
        if (sw_accept_sym(p, "{")) {
            sw_enum_init_path(p, owner, early);
            sw_expect_sym(p, "}");
        } else {
            if (p->lex.t.kind != SW_ID || strcmp(p->lex.t.text, "if"))
                sw_die(p->lex.t.line, "expected if or block after else");
            sw_enum_init_path(p, owner, early);
        }
        goto done;
    }
    int line = p->lex.t.line;
    if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "throw")) {
        sw_stmt(p);
        goto done;
    }
    if (sw_is_optional(p, p->cur_ret_type) && p->lex.t.kind == SW_ID &&
        !strcmp(p->lex.t.text, "return")) {
        sw_next(&p->lex);
        sw_expect_word(p, "nil");
        (void)sw_accept_sym(p, ";");
        sw_emit_return(p, 1, sw_optional_none(p, p->cur_ret_type, line), line);
        goto done;
    }
    if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "switch")) {
        sw_enum_init_switch(p, owner);
        if (early || (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "return"))) {
            sw_expect_word(p, "return");
            (void)sw_accept_sym(p, ";");
        }
        goto done;
    }
    sw_expect_word(p, "self");
    sw_expect_sym(p, "=");
    SwVal value = sw_convert(p, sw_typed_expr(p, owner), owner, line);
    (void)sw_accept_sym(p, ";");
    if (early || (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "return"))) {
        sw_expect_word(p, "return");
        (void)sw_accept_sym(p, ";");
    }
    sw_emit_return(p, 1, value, line);
done:
    p->var_count = scope;
    sw_nest_leave(p);
}

/* Initialization writes directly into the result, without running didSet. */
/* Keep partially initialized storage out of ordinary lookup. Branches
 * share slots, but only fields assigned on every path may be read. */
SwVal sw_initialized_self(SwiftParser *p, int line) {
    SwVar *self = p->initializing_value;
    SwStruct *sd = &p->structs[p->types[self->type].ref];
    for (int i = 0; i < sd->nfields; i++)
        if (!(p->initialized_fields & (UINT64_C(1) << i))) sw_die(line, "uninitialized field '%s'", sd->fields[i].name);
    return sw_read_var(p, self);
}

static void sw_init_store(SwiftParser *p, SwStruct *sd, int i, SwVal value, int line) {
    value = sw_convert(p, value, sd->fields[i].type, line);
    value = sw_copy_aggregate_field(p, value, value.type, line);
    SwVal target = {.type = value.type, .n = value.n, .lv_var = p->initializing_value,
                    .lv_off = sd->field_off[i]};
    sw_store_binding(p, target, value, line);
    p->initialized_fields |= UINT64_C(1) << i;
    p->possible_fields |= UINT64_C(1) << i;
}

int sw_initializer_assignment(SwiftParser *p) {
    SwVar *self = p->initializing_value;
    SwStruct *sd = &p->structs[p->types[self->type].ref];
    SwLexer look = p->lex;
    int line = look.t.line;
    int explicit_self = !strcmp(look.t.text, "self");
    if (explicit_self) {
        sw_next(&look);
        if (look.t.kind == SW_SYM && !strcmp(look.t.text, "=")) {
            p->lex = look;
            sw_next(&p->lex);
            SwVal replacement = sw_convert(p, sw_typed_expr(p, self->type), self->type, line);
            for (int j = 0; j < sd->nfields; j++) {
                if (sd->fields[j].is_let && (p->loop_depth || (p->possible_fields & (UINT64_C(1) << j))))
                    sw_die(line, "constant field '%s' initialized twice", sd->fields[j].name);
                sw_init_store(p, sd, j, sw_struct_field(p, replacement, j), line);
            }
            (void)sw_accept_sym(p, ";");
            return 1;
        }
        if (look.t.kind != SW_SYM || strcmp(look.t.text, ".")) return 0;
        sw_next(&look);
    }
    int i = sw_struct_field_index(sd, look.t.text);
    if (i < 0) return 0;
    sw_next(&look);
    int type = sd->fields[i].type;
    if (look.t.kind == SW_SYM && !strcmp(look.t.text, "[") &&
        (p->types[type].kind == SW_T_DICT || p->types[type].kind == SW_T_VALUE_ARRAY) &&
        (explicit_self || !sw_find_var(p, sd->fields[i].name))) {
        if (sd->fields[i].is_let) sw_die(line, "cannot mutate constant field '%s'", sd->fields[i].name);
        if (!(p->initialized_fields & (UINT64_C(1) << i)))
            sw_die(line, "field '%s' read before initialization", sd->fields[i].name);
        p->lex = look;
        sw_next(&p->lex);
        SwVal key = sw_expr(p, 1);
        sw_expect_sym(p, "]");
        /* Alias just this initialized field. Stored-property observers
         * become active only after initialization completes. */
        SwVal dest = {.type = type, .n = 2, .lv_var = self, .lv_off = sd->field_off[i]};
        for (int j = 0; j < 2; j++) dest.w[j] = sw_read_slot(self->slots[dest.lv_off + j]);
        if (p->types[type].kind == SW_T_VALUE_ARRAY && sw_accept_sym(p, ".")) {
            sw_assign_element_field(p, dest, key, line);
            return 1;
        }
        sw_expect_sym(p, "=");
        SwVal value = sw_typed_expr(p, p->types[type].inner);
        if (p->types[type].kind == SW_T_DICT) sw_dict_access(p, dest, key, &value, line);
        else sw_array_assign_lvalue(p, dest, key, value, line);
        return 1;
    }
    int add = look.t.kind == SW_SYM && !strcmp(look.t.text, "+=");
    if (!add && (look.t.kind != SW_SYM || strcmp(look.t.text, "="))) return 0;
    SwVar *local = explicit_self ? NULL : sw_find_var(p, sd->fields[i].name);
    if (local) {
        if (!local->is_var) sw_die(line, "parameter shadows field '%s', use self.%s",
                                  sd->fields[i].name, sd->fields[i].name);
        return 0;
    }
    if ((p->loop_depth || (p->possible_fields & (UINT64_C(1) << i))) && sd->fields[i].is_let)
        sw_die(line, "constant field '%s' initialized twice", sd->fields[i].name);
    p->lex = look;
    sw_next(&p->lex);
    SwVal value = sw_typed_expr(p, sd->fields[i].type);
    if (add) {
        if (!(p->initialized_fields & (UINT64_C(1) << i)))
            sw_die(line, "field '%s' read before initialization", sd->fields[i].name);
        SwVal previous = sw_struct_field(p, sw_read_var(p, self), i);
        value = sw_binary(p, previous, "+", value, line);
    }
    sw_init_store(p, sd, i, value, line);
    (void)sw_accept_sym(p, ";");
    return 1;
}

/* Locate a direct delegation before emitting field defaults. Statements
 * preparing the arguments may include whole loops and nested closures. */
static int sw_delegation_position(SwLexer look) {
    int depth = 0;
    while (look.t.kind != SW_EOF) {
        if (look.t.kind == SW_SYM) {
            if (!strcmp(look.t.text, "{")) depth++;
            if (!strcmp(look.t.text, "}") && --depth < 0) break;
        } else if (!depth && look.t.kind == SW_ID && !strcmp(look.t.text, "self")) {
            SwLexer member = look;
            sw_next(&member);
            if (member.t.kind == SW_SYM && !strcmp(member.t.text, ".")) {
                sw_next(&member);
                if (member.t.kind == SW_ID && !strcmp(member.t.text, "init")) return look.pos;
            }
        }
        sw_next(&look);
    }
    return -1;
}

static void sw_initializer_body(SwiftParser *p, SwStruct *sd, int line) {
    SwVal result = {.type = sd->type_id, .n = sd->total_nvals};
    SwVar *outer_value = p->initializing_value;
    uint64_t outer_fields = p->initialized_fields, outer_possible = p->possible_fields;
    int saved_owner = p->static_owner;
    p->static_owner = sd->type_id;
    sw_expect_sym(p, "{");
    int delegation = sw_delegation_position(p->lex);
    if (delegation >= 0) {
        while (p->lex.pos < delegation) sw_stmt(p);
        sw_expect_word(p, "self");
        sw_expect_sym(p, ".");
        sw_expect_word(p, "init");
        sw_expect_sym(p, "(");
        result = sw_explicit_init(p, sd->type_id, 1, line);
        (void)sw_accept_sym(p, ";");
        if (sw_accept_sym(p, "}")) {
            p->static_owner = saved_owner;
            sw_emit_return(p, 1, result, line);
            return;
        }
    } else {
        for (int j = 0; j < result.n; j++) result.w[j] = sw_const(0);
    }
    /* After delegation all stored fields exist and instance methods can
     * use self. Do not evaluate the designated initializer's defaults again. */
    sw_add_local(p, delegation >= 0 ? "self" : "$initializing", sd->type_id, result, line);
    p->initializing_value = &p->vars[p->var_count - 1];
    p->initializing_value->is_var = 1;
    p->initialized_fields = p->possible_fields = 0;
    for (int i = 0; i < sd->nfields; i++) {
        if (delegation >= 0) {
            p->initialized_fields |= UINT64_C(1) << i;
            p->possible_fields |= UINT64_C(1) << i;
            continue;
        }
        if (sd->defaults[i].kind == SW_EOF) {
            /* The zeroed storage already represents nil for a mutable
             * optional. A let still needs an explicit assignment. */
            if (!sd->fields[i].is_let && sw_is_optional(p, sd->fields[i].type)) {
                p->initialized_fields |= UINT64_C(1) << i;
                p->possible_fields |= UINT64_C(1) << i;
            }
            continue;
        }
        sw_init_store(p, sd, i, sw_struct_default(p, sd, i, line), line);
    }
    while (!sw_accept_sym(p, "}")) {
        if (p->lex.t.kind == SW_EOF) sw_die(line, "unterminated initializer");
        sw_stmt(p);
    }
    result = sw_initialized_self(p, line);
    p->initializing_value = outer_value;
    p->initialized_fields = outer_fields;
    p->possible_fields = outer_possible;
    p->static_owner = saved_owner;
    sw_emit_return(p, 1, result, line);
}

/* An observer is a hidden mutating method. Its receiver already contains
 * the assigned value and its only explicit parameter is the old field. */
static void sw_did_set(SwiftParser *p, SwStruct *sd, SwClass *cd, int fi, int declare) {
    if (!sw_accept_sym(p, "{")) return;
    int line = p->lex.t.line;
    SwField *field = cd ? &cd->fields[fi] : &sd->fields[fi];
    unsigned *observer = cd ? &cd->did_set[fi] : &sd->did_set[fi];
    if (field->is_let) sw_die(line, "didSet requires a var property");
    sw_expect_word(p, "didSet");
    char params[16][48] = {"oldValue"};
    if (sw_accept_sym(p, "(")) {
        if (p->lex.t.kind != SW_ID) sw_die(line, "expected old value parameter");
        cf_str_copy(params[0], sizeof(params[0]), p->lex.t.text);
        sw_next(&p->lex);
        sw_expect_sym(p, ")");
    }
    if (declare) {
        if (g_cf.core_count >= MAX_CORES) sw_die(line, "too many observer functions");
        *observer = g_cf.core_count++;
        if (sd) p->has_observers = 1;
        sw_skip_block(p);
    } else {
        SwFunc method = {.core = *observer, .is_mutating = sd != NULL, .is_setter = cd != NULL, .ret_type = SW_TYPE_VOID};
        snprintf(method.name, sizeof(method.name), "__didSet_%d", fi);
        int types[16] = {field->type};
        if (cd) sw_emit_class_callable(p, cd, &method, params, types, 1, line, -1);
        else sw_emit_value_callable(p, sd->name, sd->type_id, &method, params, types, 1, line, -1);
    }
    sw_expect_sym(p, "}");
}

/* Internal setters are writable throughout the current compilation unit. */
int sw_member_access(SwiftParser *p) {
    for (int i = 0; i < 2; i++) {
        if (p->lex.t.kind == SW_ID && (!strcmp(p->lex.t.text, "private") ||
                                       !strcmp(p->lex.t.text, "fileprivate") ||
                                       !strcmp(p->lex.t.text, "internal"))) {
            int access = !strcmp(p->lex.t.text, "private") ? SW_SET_PRIVATE :
                         !strcmp(p->lex.t.text, "fileprivate") ? SW_SET_FILE : SW_SET_INTERNAL;
            SwLexer look = p->lex;
            sw_next(&look);
            if (look.t.kind == SW_SYM && !strcmp(look.t.text, "(")) {
                p->lex = look;
                sw_expect_sym(p, "(");
                sw_expect_word(p, "set");
                sw_expect_sym(p, ")");
                if (p->lex.t.kind != SW_ID || strcmp(p->lex.t.text, "var"))
                    sw_die(p->lex.t.line, "setter access requires var");
                return access;
            }
        }
        if (!i) sw_access_modifier(p);
    }
    return SW_SET_DEFAULT;
}

static int sw_struct_callable_token(const SwToken *t) {
    return t->kind == SW_ID && (!strcmp(t->text, "func") || !strcmp(t->text, "subscript"));
}

/* Use a name that cannot collide with an ordinary Swift identifier. */
static void sw_struct_callable_name(SwiftParser *p, char name[48]) {
    int subscript = !strcmp(p->lex.t.text, "subscript");
    sw_next(&p->lex);
    if (subscript) {
        strcpy(name, "[]");
        return;
    }
    if (p->lex.t.kind != SW_ID) sw_die(p->lex.line, "expected a struct method name");
    cf_str_copy(name, 48, p->lex.t.text);
    sw_next(&p->lex);
}

static void sw_declare_struct_getter(SwiftParser *p, SwStruct *sd, const char *fname,
                                     int ftype, SwSave annotation, int property_line) {
    SwLexer look = p->lex;
    sw_next(&look);
    if (sd->nmethods == SW_MAX_STRUCT_METHODS || g_cf.core_count >= MAX_CORES)
        sw_die(property_line, "too many struct methods");
    if (ftype < 0) sd->method_signatures[sd->nmethods] = annotation;
    SwFunc *getter = &sd->methods[sd->nmethods++];
    sw_store_callable(getter, fname, g_cf.core_count++, NULL, NULL, 0, ftype, 0);
    getter->is_mutating = look.t.kind == SW_ID && !strcmp(look.t.text, "mutating");
    getter->is_getter = 1;
    sw_skip_block(p);
    (void)sw_accept_sym(p, ";");
}

static int sw_declare_struct_method(SwiftParser *p, SwStruct *sd) {
    int consuming = p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "consuming");
    if (consuming) {
        sw_next(&p->lex);
        if (p->lex.t.kind != SW_ID || strcmp(p->lex.t.text, "func"))
            sw_die(p->lex.t.line, "expected func after consuming");
    }
    int is_mutating = 0;
    if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "mutating")) {
        is_mutating = 1;
        sw_next(&p->lex);
        sw_access_modifier(p);
        if (!(p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "func")))
            sw_die(p->lex.t.line, "expected 'func' after 'mutating' in struct '%s'", sd->name);
    }
    if (sw_struct_callable_token(&p->lex.t)) {
        int mline = p->lex.t.line;
        char mname[48];
        sw_struct_callable_name(p, mname);
        if (!is_mutating && !strcmp(mname, "encode") && sw_encoder_witness(p, &sd->encoder_body, sd->encoder_name, 1)) return 1;
        int previous = sw_struct_method_index(sd, mname);
        if (!strcmp(mname, "[]") && (previous >= 0 || p->lex.t.kind != SW_SYM || strcmp(p->lex.t.text, "(")))
            sw_die(mline, "expected one non-generic subscript");
        if (previous >= 0) sd->methods[previous].overloaded = 1;
        if (sd->nmethods == SW_MAX_STRUCT_METHODS)
            sw_die(mline, "too many methods in struct '%s'", sd->name);
        if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "<")) {
            if (consuming) sw_die(mline, "generic consuming methods are unsupported");
            sd->method_signatures[sd->nmethods] = (SwSave){p->lex.pos, p->lex.line, p->lex.t};
            SwFunc *m = &sd->methods[sd->nmethods++];
            sw_store_callable(m, mname, 0, NULL, NULL, 0, 0, 0);
            m->is_generic = 1;
            m->gen_index = -1;
            m->is_mutating = is_mutating;
            sw_parse_generic_skip(p);
            return 1;
        }
        if (g_cf.core_count >= MAX_CORES) sw_die(mline, "too many struct methods");
        sd->method_signatures[sd->nmethods] = (SwSave){p->lex.pos, p->lex.line, p->lex.t};
        SwFunc *m = &sd->methods[sd->nmethods++];
        sw_store_callable(m, mname, g_cf.core_count++, NULL, NULL, 0, 0, 0);
        m->is_consuming = consuming;
        m->is_mutating = is_mutating;
        sw_skip_parameters(p);
        while (p->lex.t.kind != SW_EOF && !(p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "{")))
            sw_next(&p->lex);
        sw_skip_block(p);
        (void)sw_accept_sym(p, ";");
        return 1;
    }
    return 0;
}

/* A read-only KeyPath subscript forwarding directly to a property can
 * be resolved statically. Reject custom bodies instead of skipping them. */
static void sw_dynamic_subscript(SwiftParser *p, SwStruct *sd) {
    int line = p->lex.t.line;
    sw_expect_word(p, "subscript");
    sw_expect_sym(p, "<");
    SwToken generic = p->lex.t;
    sw_expect_word(p, generic.text);
    sw_expect_sym(p, ">");
    sw_expect_sym(p, "(");
    sw_expect_word(p, "dynamicMember");
    SwToken key = p->lex.t;
    sw_expect_word(p, key.text);
    sw_expect_sym(p, ":");
    sw_expect_word(p, "KeyPath");
    sw_expect_sym(p, "<");
    int root = sw_parse_type(p);
    if (!sw_is_struct(p, root)) sw_die(line, "dynamic member root must be a struct");
    sw_expect_sym(p, ",");
    sw_expect_word(p, generic.text);
    sw_expect_sym(p, ">");
    sw_expect_sym(p, ")");
    sw_expect_sym(p, "->");
    sw_expect_word(p, generic.text);
    sw_expect_sym(p, "{");
    if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "return")) sw_next(&p->lex);
    if (p->lex.t.kind != SW_ID || strlen(p->lex.t.text) >= sizeof(sd->dynamic_base))
        sw_die(line, "expected forwarding property");
    strcpy(sd->dynamic_base, p->lex.t.text);
    sd->dynamic_root = root;
    sw_next(&p->lex);
    sw_expect_sym(p, "[");
    sw_expect_word(p, "keyPath");
    sw_expect_sym(p, ":");
    sw_expect_word(p, key.text);
    sw_expect_sym(p, "]");
    (void)sw_accept_sym(p, ";");
    sw_expect_sym(p, "}");
    (void)sw_accept_sym(p, ";");
}

/* Collect the remaining names in a shared type annotation. The body
 * pass only advances the lexer and counts the corresponding field slots. */
static int sw_field_group(SwiftParser *p, char (*more)[48], int available, int line) {
    int count = 0;
    while (sw_accept_sym(p, ",")) {
        if (count + 1 >= available) sw_die(line, "too many grouped fields");
        if (p->lex.t.kind != SW_ID) sw_die(line, "expected a field name");
        if (more) cf_str_copy(more[count], sizeof(more[0]), p->lex.t.text);
        count++;
        sw_next(&p->lex);
    }
    return count;
}

static int sw_unsafe_unowned(SwiftParser *p) {
    if (p->lex.t.kind != SW_ID || strcmp(p->lex.t.text, "unowned")) return 0;
    sw_next(&p->lex);
    sw_expect_sym(p, "(");
    sw_expect_word(p, "unsafe");
    sw_expect_sym(p, ")");
    return 1;
}

static int sw_struct_ownership(SwiftParser *p) {
    if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "weak")) {
        sw_next(&p->lex);
        if (!cf_target_darwin() || (g_cf.cli_flags & CLI_VERILOG) ||
            p->lex.t.kind != SW_ID || strcmp(p->lex.t.text, "var"))
            sw_die(p->lex.line, "weak requires a mutable struct field on macOS");
        p->weak_captures = 1;
        return 2;
    }
    if (!sw_unsafe_unowned(p)) return 0;
    if (!cf_target_darwin() || (g_cf.cli_flags & CLI_VERILOG) ||
        p->lex.t.kind != SW_ID || strcmp(p->lex.t.text, "let"))
        sw_die(p->lex.line, "unowned(unsafe) requires a constant struct field on macOS");
    return 1;
}

static void sw_parse_struct_def(SwiftParser *p, int local) {
    int dynamic = p->dynamic_lookup;
    p->dynamic_lookup = 0;
    int line = p->lex.t.line;
    sw_next(&p->lex);                       /* struct */
    if (p->lex.t.kind != SW_ID) sw_die(line, "expected a struct name");
    char sname[48];
    int outer = p->type_scope;
    if (local) snprintf(sname, sizeof(sname), "#local%d", p->struct_count);
    else if (outer) sw_static_name(sname, sizeof(sname), sw_scope_name(p), &p->lex.t);
    else cf_str_copy(sname, sizeof(sname), p->lex.t.text);
    if (sw_struct_find(p, sname) || sw_enum_find(p, sname) ||
        sw_class_find(p, sname) || sw_protocol_find(p, sname) ||
        sw_actor_find(p, sname) || sw_gen_type_find(p, sname))
        sw_die(line, "duplicate type '%s'", sname);
    sw_next(&p->lex);
    if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "<")) {
        if (local) sw_die(line, "local generic structs are unsupported");
        sw_declare_generic_type(p, 1, sname, line);
        return;
    }
    if (p->struct_count == SW_MAX_STRUCTS) sw_die(line, "too many structs");
    int idx = p->struct_count;
    SwStruct *sd = &p->structs[idx];
    memset(sd, 0, sizeof(*sd));
    sd->main_actor = p->main_actor_struct;
    p->main_actor_struct = 0;
    snprintf(sd->name, sizeof(sd->name), "%s", sname);
    sd->type_id = sw_type_intern(p, SW_T_STRUCT, idx, 0);
    p->struct_count++;
    if (sw_accept_sym(p, ":"))
        sw_parse_proto_list(p, sd->protos, &sd->nproto, "struct", sd->name, line);
    /* Collection declarations may use this key before layout validation. */
    for (int j = 0; j < sd->nproto; j++) {
        const char *proto = p->protocols[sd->protos[j]].name;
        if (!strcmp(proto, "Hashable")) sd->hashable = 1;
        if (!strcmp(proto, "OptionSet")) sd->option_set = sd->equatable = 1;
    }
    p->type_scope = sd->type_id;
    sw_expect_sym(p, "{");
    while (!(p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "}"))) {
        int setter = sw_member_access(p);
        int ownership = sw_struct_ownership(p);
        if (dynamic && p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "subscript")) {
            if (sd->dynamic_base[0]) sw_die(line, "duplicate dynamic subscript");
            sw_dynamic_subscript(p, sd);
            continue;
        }
        if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "struct")) {
            sw_struct_def(p);
            continue;
        }
        if (sw_nested_class(p, 1)) continue;
        if (sw_value_static(p, sd->type_id, sd->name, sd->main_actor, 1)) continue;
        if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "enum")) {
            sw_enum_def(p);
            continue;
        }
        if (p->lex.t.kind == SW_EOF)
            sw_die(line, "unterminated struct '%s'", sd->name);
        SwLexer before_init = p->lex;
        if ((p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "init")) || sw_main_actor_init(p)) {
            p->lex = before_init;
            sw_declare_initializer(p, &sd->initializers, line);
            continue;
        }
        if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "typealias")) {
            sw_parse_typealias(p, &sd->naliases, sd->alias_names,
                               sd->alias_types, SW_MAX_TYPEALIASES);
            continue;
        }
        if (sw_declare_struct_method(p, sd)) continue;
        if (p->lex.t.kind != SW_ID ||
            (strcmp(p->lex.t.text, "var") && strcmp(p->lex.t.text, "let")))
            sw_die(p->lex.t.line, "expected 'var', 'let' or 'func' in struct '%s', got '%s'", sd->name, p->lex.t.text);
        int is_let = !strcmp(p->lex.t.text, "let");
        sw_next(&p->lex);
        if (p->lex.t.kind != SW_ID) sw_die(p->lex.t.line, "expected a field name");
        if (sd->nfields == SW_MAX_STRUCT_FIELDS)
            sw_die(p->lex.t.line, "too many fields in struct '%s'", sd->name);
        char fname[48];
        cf_str_copy(fname, sizeof(fname), p->lex.t.text);
        sw_next(&p->lex);
        char more[SW_MAX_STRUCT_FIELDS][48];
        int count = sw_field_group(p, more, SW_MAX_STRUCT_FIELDS - sd->nfields, line);
        if (count && strcmp(p->lex.t.text, ":")) sw_die(line, "expected a shared field type");
        SwSave annotation = {p->lex.pos, p->lex.line, p->lex.t};
        int property_line = p->lex.t.line;
        int ftype = sw_struct_field_type(p, sd, sd->nfields, 1, NULL);
        if (count && (sd->defaults[sd->nfields].kind != SW_EOF || !strcmp(p->lex.t.text, "{")))
            sw_die(property_line, "grouped fields require a shared type without an initializer");
        int mi = sw_struct_member_index(sd, fname, 1);
        if (mi >= 0 && sd->methods[mi].is_getter)
            sw_die(property_line, "duplicate property '%s'", fname);
        for (int i = 0; i < sd->nfields; i++)
            if (!strcmp(sd->fields[i].name, fname))
                sw_die(p->lex.t.line, "duplicate field '%s'", fname);
        if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "{")) {
            SwLexer look = p->lex;
            sw_next(&look);
            if (ownership) sw_die(property_line, "non-owning fields require plain storage");
            if (look.t.kind != SW_ID || strcmp(look.t.text, "didSet")) {
                if (setter != SW_SET_DEFAULT) sw_die(property_line, "read-only property has no setter");
                if (is_let || sd->defaults[sd->nfields].kind != SW_EOF)
                    sw_die(property_line, "computed property requires var without an initializer");
                if (ftype < 0) {
                    /* The next stored field reuses this layout slot. */
                    memset(&sd->deferred[sd->nfields], 0, sizeof(sd->deferred[0]));
                }
                sw_declare_struct_getter(p, sd, fname, ftype, annotation, property_line);
                continue;
            }
        }
        snprintf(sd->fields[sd->nfields].name, sizeof(sd->fields[0].name), "%s", fname);
        sd->fields[sd->nfields].type = ftype;
        sd->fields[sd->nfields].is_let = is_let;
        sd->fields[sd->nfields].unsafe_unowned = ownership == 1;
        sd->fields[sd->nfields].is_weak = ownership == 2;
        sd->fields[sd->nfields].private_set = setter == SW_SET_PRIVATE;
        if (setter == SW_SET_FILE) sd->fields[sd->nfields].setter_file = sw_source_file(property_line);
        sw_did_set(p, sd, NULL, sd->nfields, 1);
        sd->nfields++;
        int first = sd->nfields - 1;
        for (int j = 0; j < count; j++) {
            if (sw_struct_field_index(sd, more[j]) >= 0 || sw_struct_member_index(sd, more[j], 1) >= 0)
                sw_die(property_line, "duplicate field '%s'", more[j]);
            int next = sd->nfields++;
            sd->fields[next] = sd->fields[first];
            strcpy(sd->fields[next].name, more[j]);
            sd->deferred[next] = sd->deferred[first];
        }
        (void)sw_accept_sym(p, ";");
    }
    if (dynamic && !sd->dynamic_base[0]) sw_die(line, "missing dynamicMember subscript");
    /* Resolve offsets together once all referenced layouts are known. */
    sd->decl_line = line;
    sd->pending_layout = 1;
    sw_expect_sym(p, "}");
    (void)sw_accept_sym(p, ";");
    p->type_scope = outer;
}

void sw_struct_def(SwiftParser *p) {
    sw_parse_struct_def(p, 0);
}

/* Retain a unique layout for generated coding helpers. Only the binding
 * of its source name disappears when the enclosing block exits. */
void sw_local_type(SwiftParser *p) {
    SwLexer look = p->lex;
    sw_next(&look);
    int type;
    if (!strcmp(p->lex.t.text, "enum")) {
        int index = p->enum_count;
        sw_parse_enum_def(p, 1);
        SwEnum *en = &p->enums[index];
        if (en->nmethods || en->initializers) sw_die(en->decl_line, "local enums require cases only");
        sw_layout_enum(p, en);
        type = en->type_id;
    } else {
        int index = p->struct_count;
        sw_parse_struct_def(p, 1);
        SwStruct *sd = &p->structs[index];
        if (sd->nmethods || sd->initializers || sd->encoder_body.line)
            sw_die(sd->decl_line, "local structs require stored fields only");
        sw_layout_struct(p, sd);
        for (int i = 0; i < sd->nproto; i++) {
            const char *name = p->protocols[sd->protos[i]].name;
            if (sw_encoding_protocol(name)) sd->codable = 1;
            if (!strcmp(name, "Decodable") || !strcmp(name, "Codable")) sd->decodable = 1;
            if (!strcmp(name, "Equatable") || sd->hashable) sd->equatable = 1;
        }
        sw_derive_struct(p, sd);
        type = sd->type_id;
    }
    if (p->var_count >= SW_MAX_VARS) sw_die(look.t.line, "too many local bindings");
    SwVar *binding = &p->vars[p->var_count++];
    memset(binding, 0, sizeof(*binding));
    binding->type = SW_TYPE_VOID;
    binding->local_type = type;
    cf_str_copy(binding->name, sizeof(binding->name), look.t.text);
}




void sw_skip_block(SwiftParser *p) {
    if (!(p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "{")))
        sw_die(p->lex.t.line, "expected '{'");
    int depth = 0;
    while (p->lex.t.kind != SW_EOF) {
        if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "{")) {
            depth++;
        } else if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "}")) {
            depth--;
            sw_next(&p->lex);
            if (depth == 0) return;
            continue;
        }
        sw_next(&p->lex);
    }
    sw_die(p->lex.t.line, "unterminated block");
}



/* Braces inside a parameter default belong to the signature. */
static void sw_skip_parameters(SwiftParser *p) {
    sw_expect_sym(p, "(");
    int depth = 1;
    while (depth) {
        if (p->lex.t.kind == SW_EOF) sw_die(p->lex.t.line, "unterminated parameter list");
        if (sw_accept_sym(p, "(")) depth++;
        else if (sw_accept_sym(p, ")")) depth--;
        else sw_next(&p->lex);
    }
}

void sw_skip_definition(SwiftParser *p) {
    int function = !strcmp(p->lex.t.text, "func");
    sw_next(&p->lex);                       /* keyword */
    if (p->lex.t.kind == SW_ID) sw_next(&p->lex);
    if (function && p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "("))
        sw_skip_parameters(p);
    while (p->lex.t.kind != SW_EOF &&
           !(p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "{")))
        sw_next(&p->lex);
    if (p->lex.t.kind == SW_EOF)
        sw_die(p->lex.t.line, "unterminated definition");
    sw_skip_block(p);
    (void)sw_accept_sym(p, ";");
}



static unsigned sw_queue_closure(SwiftParser *p, int type, int line, int shared) {
    for (int i = 0; shared && i < p->default_closure_count; i++) {
        if (p->default_closures[i].body.pos != p->lex.pos || p->default_closures[i].type != type ||
            p->default_closures[i].owner != p->type_scope ||
            p->default_closures[i].generic != p->gen_active_generic ||
            p->default_closures[i].outer != p->type_gen_active ||
            (p->gen_active_generic >= 0 && memcmp(p->default_closures[i].bindings, p->gen_active_types, sizeof(p->gen_active_types))) ||
            (p->type_gen_active >= 0 && memcmp(p->default_closures[i].outer_bindings, p->type_gen_active_types, sizeof(p->type_gen_active_types)))) continue;
        sw_skip_block(p);
        return p->default_closures[i].core;
    }
    if (p->default_closure_count == SW_MAX_FUNCS || g_cf.core_count >= MAX_CORES)
        sw_die(line, "too many default closures");
    int i = p->default_closure_count++;
    p->default_closures[i].body = (SwSave){p->lex.pos, p->lex.line, p->lex.t};
    p->default_closures[i].type = type;
    p->default_closures[i].owner = p->type_scope;
    p->default_closures[i].main_actor = p->in_main_actor;
    p->default_closures[i].generic = p->gen_active_generic;
    p->default_closures[i].outer = p->type_gen_active;
    memcpy(p->default_closures[i].bindings, p->gen_active_types, sizeof(p->gen_active_types));
    memcpy(p->default_closures[i].outer_bindings, p->type_gen_active_types, sizeof(p->type_gen_active_types));
    p->default_closures[i].core = g_cf.core_count++;
    sw_skip_block(p);
    return p->default_closures[i].core;
}

/* Keep function references thin. An escaping closure with captures uses
 * a negated arena address so the same Swift slot can hold either form. */
static SwVal sw_capture_local_function(SwiftParser *p, SwVar *local, int type, int line,
                                        int borrowed, SwCaptureUpdates *updates);

enum { SW_CAPTURE_ONCE = 2 };

static SwVal sw_capture_closure(SwiftParser *p, int type, int line, int returning, int capture_mode, SwCaptureUpdates *updates, SwGenMethod *local) {
    SwLexer scan = p->lex;
    int count = 0, words = 1, depth = 1, member = 0;
    SwVar *vars[16], *shadowed[16];
    int nparams = 0;
    sw_next(&scan);
    SwVar *weak = NULL;
    if (!local && (p->weak_captures || p->in_actor_method) && !strcmp(scan.t.text, "[")) {
        sw_next(&scan);
        if (strcmp(scan.t.text, "weak")) sw_die(line, "expected weak capture");
        sw_next(&scan);
        if (scan.t.kind != SW_ID) sw_die(line, "expected capture name");
        weak = sw_find_var(p, scan.t.text);
        sw_next(&scan);
        if (!strcmp(scan.t.text, "=")) {
            sw_next(&scan);
            if (!weak || strcmp(scan.t.text, weak->name)) sw_die(line, "expected same-name weak capture");
            sw_next(&scan);
        }
        if (strcmp(scan.t.text, "]")) sw_die(line, "expected end of weak capture list");
        sw_next(&scan);
        if (!weak || (!sw_is_actor(p, weak->type) && (!sw_is_class(p, weak->type) ||
            !sw_managed_type(p, weak->type)))) sw_die(line, "weak capture requires a managed Swift class or actor");
    }
    if (local) {
        for (int i = 0; i < local->nparams; i++) shadowed[nparams++] = sw_find_var(p, local->pnames[i]);
    } else if (p->types[type].ref && sw_named_closure_parameters(scan)) {
        while (scan.t.kind == SW_ID && strcmp(scan.t.text, "in")) {
            if (nparams == 16) sw_die(line, "too many closure parameters");
            shadowed[nparams++] = sw_find_var(p, scan.t.text);
            sw_next(&scan);
            if (scan.t.kind == SW_SYM && !strcmp(scan.t.text, ",")) sw_next(&scan);
        }
        if (scan.t.kind == SW_ID) sw_next(&scan);
    }
    while (depth && scan.t.kind != SW_EOF) {
        if (scan.t.kind == SW_SYM) {
            if (!strcmp(scan.t.text, "{")) depth++;
            if (!strcmp(scan.t.text, "}")) depth--;
        } else if (!member && scan.t.kind == SW_ID) {
            SwVar *v = sw_find_var(p, scan.t.text);
            if (!v && capture_mode) {
                SwVar *self = sw_find_var(p, "self");
                if (self && sw_is_struct(p, self->type)) {
                    SwStruct *sd = &p->structs[p->types[self->type].ref];
                    if (sw_struct_field_index(sd, scan.t.text) >= 0 ||
                        sw_struct_method_index(sd, scan.t.text) >= 0) v = self;
                } else if (self && sw_is_class(p, self->type)) {
                    SwClass *cd = &p->classes[p->types[self->type].ref];
                    if (sw_class_field_index(cd, scan.t.text) >= 0 ||
                        sw_class_method_index(cd, scan.t.text) >= 0) v = self;
                }
            }
            for (int j = 0; j < nparams; j++) if (v == shadowed[j]) v = NULL;
            int k = 0;
            while (k < count && vars[k] != v) k++;
            if (v && k == count) {
                if (count == 16) sw_die(line, "too many closure captures");
                int scalar = v->n == 1 && (v->type == SW_TYPE_INT || v->type == SW_TYPE_BOOL ||
                                          v->type == SW_TYPE_DOUBLE);
                int writeback = scalar || (v->type >= 0 && p->types[v->type].kind == SW_T_DATA);
                /* AUDIT[ORANGE] SWIFT-16 (source): escaping closures reject var/managed captures; arena leaks */
                if (v != weak && ((v->is_var && !returning && !(updates && writeback)) || v->is_inout ||
                    (!capture_mode && sw_managed_type(p, v->type))))
                    sw_die(line, "unsupported mutable or managed capture '%s'", v->name);
                vars[count++] = v;
                words += v->local_function.line ? 1 : v->n;
            }
        }
        member = scan.t.kind == SW_SYM && !strcmp(scan.t.text, ".");
        sw_next(&scan);
    }
    int index = p->default_closure_count;
    unsigned core = sw_queue_closure(p, type, line, 0);
    uint16_t code = sw_node(OP_CORE_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, core);
    SwVal value = {.type = type, .n = 1, .w = {code}};
    if (!count) return value;
    p->default_closures[index].count = count;
    uint16_t base = sw_field_arena_alloc_words(p, sw_const(words), line);
    sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), base, WIRE_NONE, code, 0);
    int offset = 1;
    for (int k = 0; k < count; k++) {
        SwVar *v = vars[k];
        strcpy(p->default_closures[index].captures[k].name, v->name);
        if (v->local_function.line) {
            SwVal function = sw_capture_local_function(p, v, SW_TYPE_INVALID, line, 0, NULL);
            p->default_closures[index].captures[k].type = function.type;
            sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), base, WIRE_NONE, function.w[0], offset++ * 8);
            continue;
        }
        p->default_closures[index].captures[k].type = v->type;
        p->default_closures[index].captures[k].weak = v == weak;
        if (updates && v->is_var && v != weak) {
            if (updates->count && updates->base != base)
                sw_die(line, "multiple mutable callback environments in one call");
            updates->base = base;
            for (int w = 0; w < v->n; w++) {
                if (updates->count == 16) sw_die(line, "too many mutable capture words");
                unsigned j = updates->count++;
                updates->slots[j] = v->slots[w];
                updates->offsets[j] = (offset + w) * 8;
            }
            p->default_closures[index].captures[k].mutable = 1;
        }
        SwVal field = sw_copy_aggregate_field(p, sw_read_var(p, v), v->type, line);
        if (v == weak && sw_is_class(p, v->type) && p->classes[p->types[v->type].ref].url_protocol) {
            /* The Swift state is an ivar. Register the owning Objective-C
             * instance in a stable weak slot, never the interior pointer. */
            CType ptr = {.base = TY_VOID, .ptr_depth = 1};
            CType types[] = {ptr, ptr};
            uint16_t slot = sw_field_arena_alloc_words(p, sw_const(1), line);
            uint16_t obj = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), field.w[0], WIRE_NONE, WIRE_NONE, 0);
            uint16_t args[] = {slot, obj};
            sw_extern_call(p, "objc_initWeak", ptr, args, 2, types, line);
            field.w[0] = slot;
        }
        if (capture_mode && v != weak && sw_managed_type(p, field.type)) {
            sw_retain_value(p, field, line);
            if (capture_mode == SW_CAPTURE_ONCE) p->default_closures[index].captures[k].transferred = 1;
            else sw_owned_result(p, field, line);
        }
        for (int j = 0; j < field.n; j++)
            sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), base, WIRE_NONE, field.w[j], offset++ * 8);
    }
    value.w[0] = sw_node(OP_SUB, FLAG_PURE, 0, sw_const(0), base, WIRE_NONE, 0);
    return value;
}

static SwVal sw_capture_local_function(SwiftParser *p, SwVar *local, int type, int line,
                                        int borrowed, SwCaptureUpdates *updates) {
    SwLexer call = p->lex;
    unsigned saved = p->var_count;
    p->var_count = (unsigned)(local - p->vars);
    p->lex.pos = local->local_function.pos;
    p->lex.line = local->local_function.line;
    p->lex.t = local->local_function.t;
    SwGenMethod fn = {0};
    sw_local_signature(p, &fn, line);
    int params = sw_callback_parameters(p, fn.ptypes, fn.nparams);
    int result = fn.ret_type == SW_TYPE_VOID ? sw_type_intern(p, SW_T_UNIT, 0, 0) : fn.ret_type;
    if (type == SW_TYPE_INVALID) type = sw_type_intern(p, SW_T_CALLBACK, params, result);
    if (result != p->types[type].inner || params != p->types[type].ref)
        sw_die(line, "local function does not match callback parameter");
    int index = p->default_closure_count;
    SwVal value = sw_capture_closure(p, type, line, 0, borrowed, updates, &fn);
    p->default_closures[index].local_function = 1;
    p->default_closures[index].body = local->local_function;
    p->var_count = saved;
    p->lex = call;
    return value;
}

SwVal sw_local_callback(SwiftParser *p, SwVar *local, int type, int line, SwCaptureUpdates *updates) {
    return sw_capture_local_function(p, local, type, line, 1, updates);
}

/* Dispatch invokes the closure exactly once. Transfer the retained captures
 * to its locals instead of releasing them in the submitting scope. */
SwVal sw_work_item(SwiftParser *p, int line) {
    int type = sw_type_intern(p, SW_T_CALLBACK, 0, sw_type_intern(p, SW_T_UNIT, 0, 0));
    return sw_capture_closure(p, type, line, 0, SW_CAPTURE_ONCE, NULL, NULL);
}

SwVal sw_argument_closure(SwiftParser *p, int type, int line, SwCaptureUpdates *updates) {
    return sw_capture_closure(p, type, line, 0, 1, updates, NULL);
}

SwVal sw_closure_value(SwiftParser *p, int type, int line) {
    return sw_capture_closure(p, type, line, 0, 0, NULL, NULL);
}

/* At a direct return, local scalar values have reached their last write
 * unless deferred code can still change them. Bind snapshots as let
 * captures so a closure that needs shared mutable storage is rejected. */
SwVal sw_return_closure(SwiftParser *p, int type, int line) {
    for (unsigned i = 0; i < p->var_count; i++)
        if (p->vars[i].is_defer) return sw_closure_value(p, type, line);
    return sw_capture_closure(p, type, line, 1, 0, NULL, NULL);
}

/* Emit defaults outside the caller's node range, with their declaration
 * scope restored. Their bodies can request more generic specializations. */
int sw_emit_default_closures(SwiftParser *p) {
    int first = p->default_closure_emitted;
    SwLexer saved = p->lex;
    int scope = p->type_scope, generic = p->gen_active_generic, outer = p->type_gen_active;
    int bindings[SW_MAX_GEN_PARAMS], outer_bindings[SW_MAX_GEN_PARAMS];
    memcpy(bindings, p->gen_active_types, sizeof(bindings));
    memcpy(outer_bindings, p->type_gen_active_types, sizeof(outer_bindings));
    while (p->default_closure_emitted < p->default_closure_count) {
        int i = p->default_closure_emitted++;
        SwSave body = p->default_closures[i].body;
        p->lex.pos = body.pos;
        p->lex.line = body.line;
        p->lex.t = body.t;
        p->type_scope = p->default_closures[i].owner;
        p->gen_active_generic = p->default_closures[i].generic;
        p->type_gen_active = p->default_closures[i].outer;
        memcpy(p->gen_active_types, p->default_closures[i].bindings, sizeof(bindings));
        memcpy(p->type_gen_active_types, p->default_closures[i].outer_bindings, sizeof(outer_bindings));
        SwStaticLet item = {.owner = p->type_scope, .type = p->default_closures[i].type,
                            .main_actor = p->default_closures[i].main_actor,
                            .literal = body.t, .init_core = p->default_closures[i].core};
        sw_emit_static_closure(p, &item);
    }
    p->gen_active_generic = generic;
    p->type_gen_active = outer;
    memcpy(p->gen_active_types, bindings, sizeof(bindings));
    memcpy(p->type_gen_active_types, outer_bindings, sizeof(outer_bindings));
    p->type_scope = scope;
    p->lex = saved;
    return first != p->default_closure_emitted;
}

/* A concrete nonmutating getter and a free or static function already
 * have the callback ABI. Check signatures after forward references resolve. */
static unsigned sw_callback_default(SwiftParser *p, SwFunc *target, int type, int projection, int line) {
    if (p->callback_default_count == SW_MAX_FUNCS) sw_die(line, "too many callback defaults");
    int i = p->callback_default_count++;
    p->callback_defaults[i].target = target;
    p->callback_defaults[i].callback = type;
    p->callback_defaults[i].line = line;
    p->callback_defaults[i].projection = projection;
    return target->core;
}

void sw_check_callback_defaults(SwiftParser *p) {
    for (int i = 0; i < p->callback_default_count; i++) {
        SwFunc *target = p->callback_defaults[i].target;
        SwType callback = p->types[p->callback_defaults[i].callback];
        int projection = p->callback_defaults[i].projection;
        int valid = !target->is_mutating && !target->main_actor && !target->inout_mask &&
                    target->ret_type == callback.inner;
        if (projection) valid &= sw_type_nvals(p, callback.ref - 1) <= MAX_CALL_ARGS;
        else valid &= target->has_result && !target->is_getter && !target->is_extern &&
                      sw_callback_parameters(p, target->ptypes, target->nparams) == callback.ref;
        if (!valid)
            sw_die(p->callback_defaults[i].line, "'%s' does not match callback type", target->name);
    }
}

/* No-op callbacks never load their arguments. Share a core per ABI width. */
void sw_emit_pending_noops(SwiftParser *p) {
    SwLexer saved = p->lex;
    unsigned char emitted[MAX_CALL_ARGS + 1] = {0};
    for (int i = 0; i < p->type_count; i++) {
        SwSave body = p->pending_noop[i];
        if (!body.line) continue;
        SwType param = p->types[i];
        int width = param.ref ? sw_type_nvals(p, param.ref - 1) : 0;
        if (width > MAX_CALL_ARGS || !p->empty_callback_core[width] || emitted[width]) continue;
        emitted[width] = 1;
        p->lex.pos = body.pos;
        p->lex.line = body.line;
        p->lex.t = body.t;
        char name[48];
        snprintf(name, sizeof(name), "__swift_noop_%d", width);
        sw_emit_free_function_body(p, name, name, p->empty_callback_core[width],
            NULL, NULL, 0, param.inner, width, 0, 0, body.line, NULL);
    }
    p->lex = saved;
}

int sw_inout_type(SwiftParser *p, int type) {
    SwTKind kind = p->types[type].kind;
    return type == SW_TYPE_INT || type == SW_TYPE_STRING || kind == SW_T_STRING_INDEX || sw_is_array(p, type) || kind == SW_T_VALUE_ARRAY ||
           (kind == SW_T_OPTIONAL && p->types[type].inner == SW_TYPE_INT) ||
           kind == SW_T_SET || kind == SW_T_DICT || kind == SW_T_HASHER || sw_is_struct(p, type);
}

static int sw_signature(SwiftParser *p, char params[16][48], int ptypes[16],
                              unsigned *out_nparams, int *out_ret, int line, SwFunc *defaults,
                              char labels[16][48], int allow_effects) {
    unsigned default_mask = 0;
    SwGeneric *generic = p->generic_decl >= 0 ? &p->generics[p->generic_decl] : NULL;
    if (generic && (generic->owner_kind == SW_GENERIC_ACTOR || generic->owner_kind == 1 || generic->owner_kind == 3 || generic->static_owner || generic->owner_kind == 5 || !strcmp(generic->name, "init")))
        labels = generic->param_labels;
    int nil_defaults = generic && (generic->owner_kind == SW_GENERIC_ACTOR ||
                                   generic->owner_kind == 1 || generic->owner_kind == 2);
    if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "<"))
        sw_die(p->lex.t.line,
               "generic methods are only supported on concrete structs, enums and classes in the S8b subset");
    unsigned nparams = 0;
    unsigned inout_mask = 0;
    p->sig_inout_mask = 0;
    p->sig_escaping_mask = 0;
    sw_expect_sym(p, "(");
    while (!(p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, ")"))) {
        if (p->lex.t.kind != SW_ID && !(p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "_")))
            sw_die(p->lex.t.line, "expected a parameter name");
        SwToken first = p->lex.t;
        sw_next(&p->lex);
        SwToken pname = first;
        if (!strcmp(first.text, "_") || p->lex.t.kind == SW_ID) {
            if (p->lex.t.kind != SW_ID) sw_die(p->lex.t.line, "expected a parameter name");
            pname = p->lex.t;
            sw_next(&p->lex);
        }
        sw_expect_sym(p, ":");
        int is_inout = 0;
        if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "inout")) {
            int iline = p->lex.t.line;
            is_inout = 1;
            sw_next(&p->lex);
            if (!p->inout_allowed)
                sw_die(iline, "'inout' parameters are only supported on free "
                       "functions in the S6d subset");
        }
        if (nparams == 16) sw_die(line, "too many parameters");
        if (labels) cf_str_copy(labels[nparams], sizeof(labels[nparams]), first.text);
        cf_str_copy(params[nparams], sizeof(params[0]), pname.text);
        int isolated = p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "isolated");
        if (isolated) {
            if (!defaults || p->inout_allowed != 1 || defaults->isolated_param || is_inout)
                sw_die(line, "expected one isolated actor parameter on a free or static function");
            defaults->isolated_param = nparams + 1;
            sw_next(&p->lex);
        }
        int escaping = sw_escaping_attribute(p);
        if (escaping) p->sig_escaping_mask |= 1u << nparams;
        if (escaping && p->generic_decl >= 0)
            p->generics[p->generic_decl].escaping_mask |= 1u << nparams;
        ptypes[nparams] = sw_parse_type(p);
        if (isolated && !sw_is_actor(p, ptypes[nparams])) sw_die(line, "isolated parameter requires an actor");
        if (sw_accept_sym(p, "...")) {
            if (!defaults || p->inout_allowed != 1 || is_inout || escaping || default_mask ||
                p->lex.t.kind != SW_SYM || strcmp(p->lex.t.text, ")"))
                sw_die(line, "variadic parameter must end a free or static signature without defaults");
            defaults->variadic = 1;
            ptypes[nparams] = sw_array_type(p, ptypes[nparams], line);
        }
        if (escaping && p->types[ptypes[nparams]].kind != SW_T_CALLBACK)
            sw_die(line, "@escaping requires a function type");
        if (is_inout) {
            if (p->generic_decl >= 0 && sw_is_param(p, ptypes[nparams]))
                sw_die(line, "inout generic type parameters are not in the S8a subset");
            if (!sw_inout_type(p, ptypes[nparams]) &&
                !(p->protocol_decl >= 0 && p->types[ptypes[nparams]].kind == SW_T_ASSOC) &&
                !(p->generic_type_decl >= 0 && sw_is_param(p, ptypes[nparams])))
                sw_die(line, "inout requires Int, Int?, String, String.Index, an array, a set, a dictionary or a concrete struct");
            inout_mask |= 1u << nparams;
        }
        int default_pos = p->lex.pos;
        if ((defaults || nil_defaults) && sw_accept_sym(p, "=")) {
            SwType param = p->types[ptypes[nparams]];
            SwStaticLet *constant = NULL;
            int qualified = 0;
            if (defaults && !is_inout && p->lex.t.kind == SW_ID &&
                (param.kind == SW_T_INT || param.kind == SW_T_DOUBLE ||
                 param.kind == SW_T_BOOL || param.kind == SW_T_STRING)) {
                constant = sw_qualified_default(p, NULL);
                qualified = constant != NULL;
                if (!constant && p->type_scope >= 0)
                    constant = sw_static_let(p, p->type_scope, p->lex.t.text);
            }
            if (constant) {
                if (constant->type != ptypes[nparams] || constant->init_core || constant->task_local)
                    sw_die(line, "expected matching static literal default");
                /* Negative string defaults identify a declaration instead of a source offset. */
                defaults->default_int[nparams] = param.kind == SW_T_STRING
                    ? -1 - (constant - p->static_lets) : constant->literal.value;
                if (qualified) {
                    sw_next(&p->lex);
                    sw_expect_sym(p, ".");
                }
                sw_next(&p->lex);
            } else if (!is_inout && param.kind == SW_T_OPTIONAL &&
                p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "nil")) {
                sw_next(&p->lex);
            } else if (defaults && !is_inout && (param.kind == SW_T_ENUM ||
                       (param.kind == SW_T_OPTIONAL && sw_is_enum(p, param.inner)))) {
                int type = param.kind == SW_T_OPTIONAL ? param.inner : ptypes[nparams];
                SwEnum *en = &p->enums[p->types[type].ref];
                int qualified_case = p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, en->name);
                if (qualified_case)
                    sw_next(&p->lex);
                sw_expect_sym(p, ".");
                if (p->lex.t.kind != SW_ID) sw_die(line, "expected enum case default");
                if (param.kind == SW_T_OPTIONAL && !qualified_case && !strcmp(p->lex.t.text, "none")) {
                    sw_next(&p->lex);
                } else {
                    int ci = sw_enum_case_index(p, en, p->lex.t.text, line);
                    SwEnumCase *ec = &en->cases[ci];
                    if (ec->nfields == 1 && !ec->field_names[0][0]) {
                        /* Replay the case with its typed payload at each omitted argument. */
                        defaults->enum_literal_mask |= 1u << nparams;
                        defaults->default_int[nparams] = default_pos;
                        sw_next(&p->lex);
                        if (!sw_accept_sym(p, "("))
                            sw_die(line, "enum default '%s' requires a payload", ec->name);
                        sw_default_literal(p);
                        sw_expect_sym(p, ")");
                    } else {
                        sw_resolve_enum_default(p, type, &p->lex.t);
                        if (param.kind == SW_T_OPTIONAL) {
                            defaults->enum_literal_mask |= 1u << nparams;
                            defaults->default_int[nparams] = default_pos;
                        } else defaults->default_int[nparams] = p->lex.t.value;
                        sw_next(&p->lex);
                    }
                }
            } else if (defaults && !is_inout && param.kind == SW_T_ACTOR &&
                       (!sw_is_actor(p, p->type_scope) || strchr(defaults->name, '.'))) {
                if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, p->actors[param.ref].name))
                    sw_next(&p->lex);
                sw_expect_sym(p, ".");
                defaults->default_int[nparams] = sw_actor_default_index(p, ptypes[nparams], p->lex.t);
                sw_next(&p->lex);
            } else if (defaults && !is_inout && param.kind == SW_T_CALENDAR) {
                if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "Calendar")) sw_next(&p->lex);
                sw_expect_sym(p, ".");
                sw_expect_word(p, "current");
            } else if (defaults && !is_inout && param.kind == SW_T_URL && p->imports_foundation) {
                sw_expect_word(p, "URL");
                defaults->default_int[nparams] = p->lex.pos;
                sw_expect_sym(p, "(");
                sw_expect_word(p, "fileURLWithPath");
                sw_expect_sym(p, ":");
                if (p->lex.t.kind == SW_STR && !p->lex.t.interp) sw_next(&p->lex);
                else {
                    sw_expect_word(p, "NSHomeDirectory");
                    sw_expect_sym(p, "(");
                    sw_expect_sym(p, ")");
                }
                if (sw_accept_sym(p, ",")) {
                    sw_expect_word(p, "isDirectory");
                    sw_expect_sym(p, ":");
                    if (p->lex.t.kind != SW_ID || (strcmp(p->lex.t.text, "true") && strcmp(p->lex.t.text, "false")))
                        sw_die(line, "expected literal directory flag");
                    sw_next(&p->lex);
                }
                sw_expect_sym(p, ")");
            } else if (defaults && !is_inout && (param.kind == SW_T_FILE_MANAGER || param.kind == SW_T_URL_SESSION)) {
                int session = param.kind == SW_T_URL_SESSION;
                if (sw_accept_sym(p, ".")) sw_expect_word(p, session ? "shared" : "default");
                else if (sw_native_singleton_type(p) != ptypes[nparams])
                    sw_die(line, "expected %s", session ? "URLSession.shared" : "FileManager.default");
            } else if (defaults && !is_inout && param.kind == SW_T_STRUCT && sw_accept_sym(p, ".")) {
                if (p->lex.t.kind != SW_ID) sw_die(line, "expected struct default member");
                if (!strcmp(p->lex.t.text, "init")) {
                    defaults->default_int[nparams] = p->lex.pos;
                    sw_next(&p->lex);
                    sw_expect_sym(p, "(");
                    sw_expect_sym(p, ")");
                } else {
                    SwStaticLet *item = sw_static_let(p, ptypes[nparams], p->lex.t.text);
                    if (!item || item->task_local || item->type != ptypes[nparams])
                        sw_die(line, "expected a static constant of the parameter type");
                    /* Negative values distinguish a static binding from the
                     * source position of an .init() default. */
                    defaults->default_int[nparams] = -1 - (item - p->static_lets);
                    sw_next(&p->lex);
                }
            } else if (defaults && !is_inout && param.kind == SW_T_DICT &&
                       param.ref == SW_TYPE_STRING && param.inner == SW_TYPE_STRING && sw_environment_expr(p)) {
                defaults->default_int[nparams] = 1;
            } else if (defaults && !is_inout && param.kind == SW_T_SET && p->lex.t.kind == SW_ID) {
                SwStaticLet *item = sw_qualified_default(p, NULL);
                if (item) {
                    sw_next(&p->lex);
                    sw_expect_sym(p, ".");
                } else item = sw_static_let(p, p->type_scope, p->lex.t.text);
                if (!item || item->type != ptypes[nparams] || item->task_local)
                    sw_die(line, "expected matching static Set default");
                defaults->default_int[nparams] = (item - p->static_lets) + 1;
                sw_next(&p->lex);
            } else if (defaults && !is_inout && (param.kind == SW_T_SET || param.kind == SW_T_DICT)) {
                sw_expect_sym(p, "[");
                if (param.kind == SW_T_DICT) sw_expect_sym(p, ":");
                sw_expect_sym(p, "]");
            } else if (defaults && !is_inout && (param.kind == SW_T_ARRAY || param.kind == SW_T_VALUE_ARRAY)) {
                /* Zero denotes [], positive indices select a static binding
                 * in the declaration scope, independent of caller locals. */
                defaults->default_int[nparams] = 0;
                if (sw_accept_sym(p, "[")) sw_expect_sym(p, "]");
                else {
                    SwStaticLet *item = p->lex.t.kind == SW_ID ? sw_qualified_default(p, NULL) : NULL;
                    if (item) {
                        sw_next(&p->lex);
                        sw_expect_sym(p, ".");
                    } else item = sw_static_let(p, p->type_scope, p->lex.t.text);
                    if (p->lex.t.kind != SW_ID || !item || item->type != ptypes[nparams] || item->task_local)
                        sw_die(line, "expected matching static array default");
                    defaults->default_int[nparams] = (item - p->static_lets) + 1;
                    sw_next(&p->lex);
                }
            } else if (defaults && !is_inout && (param.kind == SW_T_DATE || param.kind == SW_T_UUID)) {
                sw_expect_word(p, param.kind == SW_T_DATE ? "Date" : "UUID");
                sw_expect_sym(p, "(");
                sw_expect_sym(p, ")");
            } else if (defaults && !is_inout && param.kind == SW_T_STRING && p->imports_foundation &&
                       p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "FileManager")) {
                sw_next(&p->lex);
                sw_expect_sym(p, ".");
                sw_expect_word(p, "default");
                sw_expect_sym(p, ".");
                sw_expect_word(p, "currentDirectoryPath");
                defaults->default_int[nparams] = 0;
            } else if (defaults && !is_inout && param.kind == SW_T_STRING && sw_environment_expr(p)) {
                if (strcmp(p->lex.t.text, "[")) sw_die(line, "expected environment key");
                int key = p->lex.pos;
                sw_expect_sym(p, "[");
                if (p->lex.t.kind != SW_STR || p->lex.t.interp) sw_die(line, "expected literal environment key");
                sw_next(&p->lex);
                sw_expect_sym(p, "]");
                sw_expect_sym(p, "??");
                SwStaticLet *fallback = sw_static_let(p, p->type_scope, p->lex.t.text);
                if (!fallback || fallback->type != SW_TYPE_STRING || fallback->init_core || fallback->task_local)
                    sw_die(line, "expected static string fallback");
                /* Bind the fallback in the declaration scope, even if a caller shadows it. */
                defaults->default_int[nparams] = ((int64_t)(1 + (fallback - p->static_lets)) << 32) | (uint32_t)key;
                sw_next(&p->lex);
            } else if (defaults && !is_inout && param.kind == SW_T_STRING &&
                       p->lex.t.kind == SW_STR && !p->lex.t.interp) {
                /* Replay from just after '=' to retain raw delimiter and escape handling. */
                defaults->default_int[nparams] = default_pos;
                sw_next(&p->lex);
            } else if (defaults && !is_inout && param.kind == SW_T_UINT64 && sw_dispatch_uptime_expr(p)) {
                /* The caller samples the clock when it omits this argument. */
                defaults->default_int[nparams] = default_pos;
            } else if (defaults && !is_inout && param.kind == SW_T_DURATION) {
                if (p->lex.t.kind == SW_ID) sw_expect_word(p, "Duration");
                int64_t factor = sw_duration_unit(p, line);
                sw_expect_sym(p, "(");
                if (sw_accept_sym(p, "-")) sw_negative_literal(p, SW_TYPE_INT);
                if (p->lex.t.kind != SW_INT) sw_die(line, "expected integer duration default");
                int64_t amount = p->lex.t.value;
                if (amount > INT64_MAX / factor || amount < INT64_MIN / factor)
                    sw_die(line, "duration default exceeds nanosecond range");
                defaults->default_int[nparams] = amount * factor;
                sw_next(&p->lex);
                sw_expect_sym(p, ")");
            } else if (defaults && !is_inout && param.kind == SW_T_INT &&
                       ((p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, ".")) ||
                        (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "Int")))) {
                if (p->lex.t.kind == SW_ID) sw_next(&p->lex);
                sw_expect_sym(p, ".");
                if (p->lex.t.kind != SW_ID || (strcmp(p->lex.t.text, "min") && strcmp(p->lex.t.text, "max")))
                    sw_die(line, "expected Int.min or Int.max");
                defaults->default_int[nparams] = !strcmp(p->lex.t.text, "max") ? INT64_MAX : INT64_MIN;
                sw_next(&p->lex);
            } else if (defaults && !is_inout && (param.kind == SW_T_INT || param.kind == SW_T_DOUBLE)) {
                int negative = sw_accept_sym(p, "-");
                sw_contextual_number(&p->lex.t, ptypes[nparams]);
                if (negative) sw_negative_literal(p, ptypes[nparams]);
                if (p->lex.t.kind != (param.kind == SW_T_INT ? SW_INT : SW_DOUBLE))
                    sw_die(line, "expected numeric default");
                defaults->default_int[nparams] = p->lex.t.value;
                sw_next(&p->lex);
            } else if (defaults && !is_inout && param.kind == SW_T_BOOL && p->lex.t.kind == SW_ID &&
                       (!strcmp(p->lex.t.text, "true") || !strcmp(p->lex.t.text, "false"))) {
                defaults->default_int[nparams] = !strcmp(p->lex.t.text, "true");
                sw_next(&p->lex);
            } else if (defaults && sw_is_actor(p, p->type_scope) &&
                       (param.kind == SW_T_PROTOCOL || param.kind == SW_T_ACTOR) &&
                       p->lex.t.kind == SW_ID && defaults == &p->actors[p->types[p->type_scope].ref].init) {
                SwActor *ac = &p->actors[p->types[p->type_scope].ref];
                int concrete = sw_named_type(p, p->lex.t.text);
                if (param.kind == SW_T_ACTOR) {
                    if (concrete != ptypes[nparams]) sw_die(line, "actor default type mismatch");
                } else if (!sw_is_struct(p, concrete) || !sw_type_conforms(p, concrete, param.ref))
                    sw_die(line, "actor default requires a conforming struct");
                ac->init_defaults[nparams] = (SwSave){p->lex.pos, p->lex.line, p->lex.t};
                sw_next(&p->lex);
                sw_expect_sym(p, "(");
                sw_expect_sym(p, ")");
            } else if (defaults && !is_inout && param.kind == SW_T_CALLBACK &&
                       param.ref && sw_is_struct(p, param.ref - 1) && sw_accept_sym(p, "\\")) {
                SwStruct *root = &p->structs[p->types[param.ref - 1].ref];
                sw_expect_sym(p, ".");
                int mi = sw_struct_member_index(root, p->lex.t.text, 1);
                if (mi < 0 || p->lex.t.kind != SW_ID)
                    sw_die(line, "expected a computed property of '%s'", root->name);
                defaults->default_int[nparams] = sw_callback_default(p, &root->methods[mi], ptypes[nparams], 1, line);
                sw_next(&p->lex);
            } else if (defaults && !is_inout && param.kind == SW_T_CALLBACK && p->lex.t.kind == SW_ID) {
                SwToken name = p->lex.t;
                sw_next(&p->lex);
                if (sw_accept_sym(p, ".")) {
                    if (p->lex.t.kind != SW_ID) sw_die(line, "expected a static function name");
                    char qualified[SW_FUNCTION_NAME_SIZE];
                    sw_static_name(qualified, sizeof(qualified), name.text, &p->lex.t);
                    strcpy(name.text, qualified);
                    sw_next(&p->lex);
                }
                SwFunc *target = sw_func(p, name.text);
                if (!target) sw_die(line, "unknown callback default '%s'", name.text);
                defaults->default_int[nparams] = sw_callback_default(p, target, ptypes[nparams], 0, line);
            } else if (defaults && !is_inout && param.kind == SW_T_CALLBACK &&
                       !param.ref && param.inner == SW_TYPE_BOOL && sw_accept_sym(p, "{")) {
                if (p->lex.t.kind != SW_ID || (strcmp(p->lex.t.text, "true") && strcmp(p->lex.t.text, "false")))
                    sw_die(line, "expected a Boolean literal in the default predicate");
                int truth = !strcmp(p->lex.t.text, "true");
                if (!p->predicate_core[truth]) {
                    if (g_cf.core_count >= MAX_CORES) sw_die(line, "too many function cores");
                    p->predicate_core[truth] = g_cf.core_count++;
                }
                defaults->default_int[nparams] = p->predicate_core[truth];
                sw_next(&p->lex);
                sw_expect_sym(p, "}");
            } else if (defaults && allow_effects && (labels || sw_is_actor(p, p->type_scope)) &&
                       param.kind == SW_T_CALLBACK && p->types[param.inner].kind == SW_T_EFFECT_RESULT &&
                       p->types[param.inner].ref == SW_ASYNC &&
                       p->types[p->types[param.inner].inner].kind == SW_T_UNIT &&
                       cf_target_darwin() && !(g_cf.cli_flags & CLI_VERILOG)) {
                sw_parse_noop(p, ptypes[nparams], line);
            } else if (defaults && !is_inout && param.kind == SW_T_CALLBACK &&
                       p->generic_decl < 0 && p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "{") &&
                       cf_target_darwin() && !(g_cf.cli_flags & CLI_VERILOG)) {
                defaults->default_int[nparams] = sw_queue_closure(p, ptypes[nparams], line, 1);
            } else sw_die(line, "unsupported parameter default");
            if (nil_defaults) generic->nil_defaults |= 1u << nparams;
            else default_mask |= 1u << nparams;
        } else if ((default_mask && !(allow_effects && labels)) ||
                   (nil_defaults && generic->owner_kind != SW_GENERIC_ACTOR && generic->nil_defaults)) {
            sw_die(line, "default parameters must be trailing");
        }
        nparams++;
        if (!sw_accept_sym(p, ",")) break;
    }
    sw_expect_sym(p, ")");
    /* Type-qualified static functions use the ordinary function ABI. */
    int mailbox = sw_is_actor(p, p->type_scope) && !(defaults && strchr(defaults->name, '.'));
    int error_type = 0;
    int effects = 0;
    if (allow_effects && p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "async")) {
        effects |= SW_ASYNC;
        sw_next(&p->lex);
    }
    if (allow_effects && p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "throws")) {
        effects |= SW_THROWS;
        sw_next(&p->lex);
        error_type = sw_thrown_type(p, line);
        if (generic) generic->error_type = error_type;
    }
    if (!effects && allow_effects && p->generic_decl >= 0 && p->lex.t.kind == SW_ID &&
        !strcmp(p->lex.t.text, "rethrows")) {
        SwGeneric *g = &p->generics[p->generic_decl];
        if (g->owner_kind && g->owner_kind != 1 && g->owner_kind != 2 && g->owner_kind != 5)
            sw_die(line, "rethrows requires a generic function or value method");
        for (unsigned i = 0; i < nparams; i++) {
            SwType cb = p->types[ptypes[i]];
            if (cb.kind != SW_T_CALLBACK) continue;
            SwType result = p->types[cb.inner];
            if (result.kind != SW_T_EFFECT_RESULT || result.ref != SW_THROWS) continue;
            if (g->rethrows_param) sw_die(line, "rethrows supports one throwing callback");
            g->rethrows_param = (int)i + 1;
        }
        if (!g->rethrows_param) sw_die(line, "rethrows requires a throwing callback");
        sw_next(&p->lex);
        effects = SW_THROWS;
    }
    int ret_type = 0;
    p->sig_has_result = sw_accept_sym(p, "->");
    if (p->sig_has_result) ret_type = sw_parse_type(p);
    else if (effects) ret_type = sw_type_intern(p, SW_T_UNIT, 0, 0);
    if (effects) {
        if (!mailbox && sw_type_nvals(p, ret_type) >= SW_MAX_WIRES)
            sw_die(line, "async or throwing return exceeds the wire limit");
        ret_type = sw_type_intern(p, SW_T_EFFECT_RESULT, effects, ret_type);
    }
    int flat = 0;
    /* Actor messages have no function ABI. Their wire counts are checked
     * when emitting the dispatcher and send sites after field layout. */
    if (p->generic_decl < 0 && p->generic_type_decl < 0 && !mailbox) {
        int value_abi = defaults && (p->inout_allowed == 1 ||
            (sw_is_class(p, p->type_scope) &&
             defaults == &p->classes[p->types[p->type_scope].ref].init));
        int value_method = defaults && !strchr(defaults->name, '.') &&
                           (sw_is_struct(p, p->type_scope) || sw_is_enum(p, p->type_scope));
        int operands = 0;
        for (unsigned i = 0; i < nparams; i++) {
            int width = sw_type_nvals(p, ptypes[i]);
            flat += width;
            operands += (value_abi || value_method || (!defaults && p->protocol_decl >= 0)) ? sw_value_arg_count(width) : width;
        }
        if (operands > MAX_CALL_ARGS) sw_die(line, "too many flattened parameters");
        if (value_abi) flat = operands;
    }
    *out_nparams = nparams;
    *out_ret = ret_type;
    p->sig_inout_mask = inout_mask;
    p->sig_error_type = error_type;
    if (defaults) {
        defaults->default_mask = default_mask;
        defaults->error_type = error_type;
    }
    return flat;
}

void sw_local_signature(SwiftParser *p, SwGenMethod *gm, int line) {
    unsigned n;
    unsigned mask = p->sig_inout_mask;
    int result = p->sig_has_result;
    SwFunc defaults = {0};
    sw_signature(p, gm->pnames, gm->ptypes, &n, &gm->ret_type, line, &defaults, gm->labels, 1);
    gm->default_mask = defaults.default_mask;
    gm->enum_literal_mask = defaults.enum_literal_mask;
    memcpy(gm->default_int, defaults.default_int, sizeof(gm->default_int));
    if (p->sig_inout_mask) sw_die(line, "local functions require value parameters");
    gm->has_result = p->sig_has_result;
    if (!gm->has_result && !gm->ret_type) gm->ret_type = SW_TYPE_VOID;
    gm->nparams = (int)n;
    p->sig_inout_mask = mask;
    p->sig_has_result = result;
}

void sw_template_signature(SwiftParser *p, SwGenMethod *gm, int line) {
    SwFunc defaults = {0};
    unsigned nparams;
    int value_type = p->generic_type_decl >= 0 && p->gen_types[p->generic_type_decl].kind == 1;
    int allowed = p->inout_allowed;
    p->inout_allowed = value_type && !gm->is_mutating && gm->name[0] != '$' ? 2 : 0;
    sw_signature(p, gm->pnames, gm->ptypes, &nparams, &gm->ret_type, line,
                 value_type ? &defaults : NULL, gm->labels, value_type || !strcmp(gm->name, "init"));
    p->inout_allowed = allowed;
    gm->inout_mask = p->sig_inout_mask;
    gm->nparams = (int)nparams;
    gm->has_result = p->sig_has_result;
    gm->default_mask = defaults.default_mask;
    gm->enum_literal_mask = defaults.enum_literal_mask;
    memcpy(gm->default_int, defaults.default_int, sizeof(gm->default_int));
}

int sw_parse_signature(SwiftParser *p, char params[16][48], int ptypes[16],
                              unsigned *out_nparams, int *out_ret, int line) {
    SwGeneric *generic = p->generic_decl >= 0 ? &p->generics[p->generic_decl] : NULL;
    int effects = generic && (!generic->owner_kind || generic->owner_kind == SW_GENERIC_ACTOR ||
        generic->owner_kind == 1 || generic->owner_kind == 2 ||
        generic->owner_kind == 5 || !strcmp(generic->name, "init"));
    return sw_signature(p, params, ptypes, out_nparams, out_ret, line, NULL, NULL, effects);
}



void sw_store_callable(SwFunc *f, const char *name, unsigned core,
                              char params[16][48], int ptypes[16],
                              unsigned nparams, int ret_type, int flat) {
    memset(f, 0, sizeof(*f));
    snprintf(f->name, sizeof(f->name), "%s", name);
    f->core = core;
    f->nparams = (int)nparams;
    for (unsigned i = 0; i < nparams; i++) {
        snprintf(f->pnames[i], sizeof(f->pnames[0]), "%s", params[i]);
        f->ptypes[i] = ptypes[i];
    }
    f->ret_type = ret_type;
    f->flat_arity = flat;
}



/* Flatten requirements after all declarations and protocol extensions are
 * known. Preserve the parent identities for dispatch via a base protocol. */
static void sw_assoc_constraint(SwProtocol *pr, int slot, int proto, int line) {
    for (int i = 0; i < pr->assoc_count[slot]; i++)
        if (pr->assoc_proto[slot][i] == proto) return;
    if (pr->assoc_count[slot] == SW_MAX_CONSTRAINTS)
        sw_die(line, "too many constraints on associated type '%s'", pr->assoc_names[slot]);
    pr->assoc_proto[slot][pr->assoc_count[slot]++] = proto;
}

/* Allocate on first use and keep requirement addresses stable through
 * inheritance resolution and extension matching. */
static void sw_reserve_protocol_method(SwProtocol *pr, int line) {
    if (pr->nmethods >= SW_MAX_PROTO_INSTANCE_METHODS)
        sw_die(line, "too many methods in protocol '%s'", pr->name);
    if (!pr->methods) {
        pr->methods = calloc(SW_MAX_PROTO_INSTANCE_METHODS, sizeof(*pr->methods) + sizeof(*pr->method_labels));
        if (!pr->methods) sw_die(line, "out of memory allocating protocol methods");
        pr->method_labels = (void *)(pr->methods + SW_MAX_PROTO_INSTANCE_METHODS);
    }
}

static void sw_resolve_parent(SwiftParser *p, SwProtocol *pr) {
    if (pr->resolution == 2) return;
    if (pr->resolution == 1) sw_die(pr->decl_line, "protocol inheritance cycle at '%s'", pr->name);
    pr->resolution = 1;
    int used[SW_MAX_TYPEALIASES] = {0};
    for (int i = 0; i < pr->nparents; i++) {
        SwProtocol *base = &p->protocols[pr->parents[i]];
        sw_resolve_parent(p, base);
        pr->main_actor |= base->main_actor;
        pr->class_only |= base->class_only;
        pr->inherits[pr->parents[i]] = 1;
        for (int j = 0; j < p->protocol_count; j++)
            pr->inherits[j] |= base->inherits[j];
        if (base->nassocs && base->nmethods)
            sw_die(pr->decl_line, "inherited associated method requirements are unsupported");
        /* Map each parent property into the child's associated-type
         * namespace. Unbound names remain inferable by each conformer. */
        int mapped[SW_MAX_ASSOCS];
        for (int a = 0; a < base->nassocs; a++) {
            const char *name = base->assoc_names[a];
            int k = 0;
            while (k < pr->nbindings && strcmp(pr->binding_names[k], name)) k++;
            if (k < pr->nbindings) {
                used[k] = 1;
                mapped[a] = pr->binding_types[k];
                if (p->types[mapped[a]].kind != SW_T_ASSOC) continue;
            }
            int slot = 0;
            while (slot < pr->nassocs && strcmp(pr->assoc_names[slot], name)) slot++;
            if (slot == pr->nassocs) {
                if (slot == SW_MAX_ASSOCS) sw_die(pr->decl_line, "too many inherited associated types");
                strcpy(pr->assoc_names[slot], name);
                pr->nassocs++;
            }
            for (int c = 0; c < base->assoc_count[a]; c++)
                sw_assoc_constraint(pr, slot, base->assoc_proto[a][c], pr->decl_line);
            if (base->projections[a].member[0]) {
                if (pr->projections[slot].member[0] &&
                    (strcmp(pr->projections[slot].member, base->projections[a].member) ||
                     strcmp(pr->projections[slot].target, base->projections[a].target) ||
                     pr->projections[slot].type != base->projections[a].type))
                    sw_die(pr->decl_line, "conflicting associated type projections for '%s'", name);
                pr->projections[slot] = base->projections[a];
            }
            mapped[a] = sw_type_intern(p, SW_T_ASSOC, (int)(pr - p->protocols), slot);
        }
        for (int j = 0; j < base->nself_projections; j++) {
            int k = 0;
            while (k < pr->nself_projections &&
                   (strcmp(pr->self_projections[k].base, base->self_projections[j].base) ||
                    strcmp(pr->self_projections[k].member, base->self_projections[j].member))) k++;
            if (k < pr->nself_projections) continue;
            if (k == SW_MAX_ASSOCS) sw_die(pr->decl_line, "too many inherited Self constraints");
            pr->self_projections[pr->nself_projections++] = base->self_projections[j];
        }
        for (int j = 0; j < base->nprops; j++) {
            SwProtoProp inherited = base->props[j];
            if (base->nassocs)
                inherited.type = sw_subst_protocol_type(p, inherited.type, base->nassocs,
                                                        base->assoc_names, mapped, pr->decl_line);
            SwProtoProp *prop = &inherited;
            int k = sw_protocol_prop_index(pr, prop->name);
            if (k >= 0) {
                if (pr->props[k].type != prop->type)
                    sw_die(pr->decl_line, "conflicting inherited property '%s'", prop->name);
                pr->props[k].nonisolated |= prop->nonisolated;
                pr->props[k].is_settable |= prop->is_settable;
                if (pr->props[k].nonisolated && pr->props[k].is_settable)
                    sw_die(pr->decl_line, "nonisolated protocol property requires get only");
                continue;
            }
            if (pr->nprops == SW_MAX_PROTO_PROPS)
                sw_die(pr->decl_line, "too many inherited protocol properties");
            pr->props[pr->nprops++] = *prop;
        }
        for (int j = 0; j < base->nmethods; j++) {
            SwFunc *m = &base->methods[j];
            if (m->is_generic) sw_die(pr->decl_line, "inheriting generic methods is unsupported");
            int k = sw_labeled_method(pr->methods, pr->method_labels, pr->nmethods, m->name, m->nparams, base->method_labels[j]);
            if (k >= 0) {
                SwFunc *prev = &pr->methods[k];
                if (prev->is_generic || prev->main_actor != m->main_actor || prev->is_mutating != m->is_mutating ||
                    prev->ret_type != m->ret_type || prev->nparams != m->nparams ||
                    memcmp(prev->ptypes, m->ptypes, m->nparams * sizeof(int)) ||
                    (prev->has_default && m->has_default && prev->core != m->core))
                    sw_die(pr->decl_line, "conflicting inherited method '%s'", m->name);
                if (m->has_default) *prev = *m;
                continue;
            }
            sw_reserve_protocol_method(pr, pr->decl_line);
            memcpy(pr->method_labels[pr->nmethods], base->method_labels[j], sizeof(*pr->method_labels));
            pr->methods[pr->nmethods++] = *m;
        }
    }
    for (int k = 0; k < pr->nbindings; k++)
        if (!used[k]) sw_die(pr->decl_line, "unknown inherited associated type '%s'", pr->binding_names[k]);
    pr->resolution = 2;
}

static void sw_expand_protocols(SwiftParser *p, int *ids, int *count, int is_struct, SwClass *cd) {
    for (int i = 0; i < *count; i++) {
        SwProtocol *pr = &p->protocols[ids[i]];
        if (p->imports_foundation && sw_delegate_protocol(pr->name) && (!cd || !cd->nsobject))
            sw_die(pr->decl_line, "%s requires an NSObject subclass in this subset", pr->name);
        if (pr->class_only && !cd) sw_die(pr->decl_line, "protocol '%s' requires a class", pr->name);
        if (pr->main_actor) {
            if (!cd) sw_die(pr->decl_line, "@MainActor conformance requires a class in this subset");
            cd->main_actor = 1;
        }
        if (cd && !strcmp(pr->name, "Equatable")) {
            if (!cd->equality_core) sw_die(pr->decl_line, "class '%s' requires static func ==", cd->name);
        } else if (!is_struct && (!strcmp(pr->name, "Equatable") || sw_encoding_protocol(pr->name)))
            sw_die(pr->decl_line, "%s synthesis requires a struct", pr->name);
        for (int j = 0; j < pr->nparents; j++) {
            int k = 0;
            while (k < *count && ids[k] != pr->parents[j]) k++;
            /* Each index is added at most once, bounded by protocol_count. */
            if (k == *count) ids[(*count)++] = pr->parents[j];
        }
    }
}

/* Compile explicit witnesses as ordinary methods so they can forward to
 * another encoder, branch on payloads, and propagate thrown errors. */
static void sw_resolve_enum_encoder(SwiftParser *p, SwEnum *en) {
    for (int i = 0; i < en->nmethods; i++) {
        SwFunc *m = &en->methods[i];
        if (strcmp(m->name, "encode") || m->is_mutating || m->is_generic || m->is_getter ||
            m->nparams != 1 || strcmp(en->method_labels[i][0], "to") ||
            p->types[m->ptypes[0]].kind != SW_T_ENCODER) continue;
        SwType result = p->types[m->ret_type];
        if (m->has_result || m->inout_mask ||
            (result.kind == SW_T_EFFECT_RESULT && result.ref != SW_THROWS))
            sw_die(en->decl_line, "invalid encode(to:) witness");
        en->encoder = m;
        return;
    }
    for (int j = 0; j < en->ncases; j++) {
        SwEnumCase *ec = &en->cases[j];
        for (int k = 0; k < ec->nfields; k++)
            if (!sw_derivable_field(p, ec->field_types[k], SW_DERIVE_ENCODE))
                sw_die(en->decl_line, "cannot synthesize Encodable for case '%s'", ec->name);
    }
}

SwInitializer *sw_decoder_initializer(SwiftParser *p, SwInitializer *init) {
    for (; init; init = init->next)
        if (init->nparams == 1 && !strcmp(init->labels[0], "from") &&
            p->types[init->types[0]].kind == SW_T_DECODER) return init;
    return NULL;
}

/* Direct keyed writes are a projection of stored fields. Reject other
 * statements instead of silently substituting synthesized encoding. */
static void sw_resolve_encoder(SwiftParser *p, SwStruct *sd) {
    SwLexer saved = p->lex;
    SwSave body = sd->encoder_body;
    p->lex.pos = body.pos;
    p->lex.line = body.line;
    p->lex.t = body.t;
    sw_expect_sym(p, "{");
    if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "guard")) {
        sw_next(&p->lex);
        int field = sw_struct_field_index(sd, p->lex.t.text);
        if (field < 0 || !sw_is_optional(p, sd->fields[field].type))
            sw_die(body.line, "expected optional stored field in encoding guard");
        sd->encode_guard = field + 1;
        sw_next(&p->lex);
        sw_expect_sym(p, "==");
        sw_expect_word(p, "nil");
        sw_expect_word(p, "else");
        sw_expect_sym(p, "{");
        sw_expect_word(p, "throw");
        int error = sw_parse_type(p);
        if (!sw_is_enum(p, error)) sw_die(body.line, "expected enum error in encoding guard");
        sw_expect_sym(p, ".");
        SwEnum *en = &p->enums[p->types[error].ref];
        int k = sw_enum_case_index(p, en, p->lex.t.text, body.line);
        if (en->cases[k].nfields) sw_die(body.line, "expected simple error case in encoding guard");
        sw_next(&p->lex);
        sw_expect_sym(p, "}");
        (void)sw_accept_sym(p, ";");
    }
    sw_expect_word(p, "var");
    if (p->lex.t.kind != SW_ID) sw_die(p->lex.t.line, "expected encoding container name");
    SwToken container = p->lex.t;
    sw_next(&p->lex);
    sw_expect_sym(p, "=");
    sw_expect_word(p, sd->encoder_name);
    sw_expect_sym(p, ".");
    if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "singleValueContainer")) {
        sw_next(&p->lex);
        sw_expect_sym(p, "(");
        sw_expect_sym(p, ")");
        (void)sw_accept_sym(p, ";");
        sw_expect_word(p, "try");
        sw_expect_word(p, container.text);
        sw_expect_sym(p, ".");
        sw_expect_word(p, "encode");
        sw_expect_sym(p, "(");
        if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "self")) {
            sw_next(&p->lex);
            sw_expect_sym(p, ".");
        }
        int i = sw_struct_field_index(sd, p->lex.t.text);
        if (i >= 0) {
            if (!sw_derivable_field(p, sd->fields[i].type, SW_DERIVE_ENCODE))
                sw_die(body.line, "expected encodable stored field for single-value container");
            sd->encode_single = i + 1;
        } else {
            int mi = sw_struct_member_index(sd, p->lex.t.text, 1);
            if (mi < 0 || sd->methods[mi].is_mutating ||
                !sw_derivable_field(p, sd->methods[mi].ret_type, SW_DERIVE_ENCODE))
                sw_die(body.line, "expected encodable property for single-value container");
            sd->encode_getter = &sd->methods[mi];
        }
        sw_next(&p->lex);
        sw_expect_sym(p, ")");
        (void)sw_accept_sym(p, ";");
        sw_expect_sym(p, "}");
        p->lex = saved;
        return;
    }
    if (!sd->coding_keys) sw_die(body.line, "keyed encoding requires CodingKeys");
    SwEnum *keys = &p->enums[p->types[sd->coding_keys].ref];
    int used[SW_MAX_ENUM_CASES] = {0};
    for (int i = 0; i < sd->nfields; i++) sd->key_index[i] = -1;
    sw_expect_word(p, "container");
    sw_expect_sym(p, "(");
    sw_expect_word(p, "keyedBy");
    sw_expect_sym(p, ":");
    sw_expect_word(p, "CodingKeys");
    sw_expect_sym(p, ".");
    sw_expect_word(p, "self");
    sw_expect_sym(p, ")");
    (void)sw_accept_sym(p, ";");
    while (!sw_accept_sym(p, "}")) {
        int line = p->lex.t.line;
        int conditional = -1;
        if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "if")) {
            sw_next(&p->lex);
            int nonempty = sw_accept_sym(p, "!");
            conditional = sw_struct_field_index(sd, p->lex.t.text);
            if (conditional < 0) sw_die(line, "expected stored field in encoding condition");
            SwTKind kind = p->types[sd->fields[conditional].type].kind;
            sw_next(&p->lex);
            if (nonempty) {
                if (kind != SW_T_ARRAY && kind != SW_T_VALUE_ARRAY && kind != SW_T_DICT)
                    sw_die(line, "expected array or dictionary in encoding condition");
                sw_expect_sym(p, ".");
                sw_expect_word(p, "isEmpty");
                sd->encode_if[conditional] = SW_ENCODE_NONEMPTY;
            } else {
                if (kind != SW_T_BOOL) sw_die(line, "expected Bool in encoding condition");
                sd->encode_if[conditional] = SW_ENCODE_TRUE;
            }
            sw_expect_sym(p, "{");
        }
        sw_expect_word(p, "try");
        sw_expect_word(p, container.text);
        sw_expect_sym(p, ".");
        int omit = p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "encodeIfPresent");
        sw_expect_word(p, omit ? "encodeIfPresent" : "encode");
        sw_expect_sym(p, "(");
        if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "self")) {
            sw_next(&p->lex);
            sw_expect_sym(p, ".");
        }
        /* Within if flag, encoding true and encoding flag are equivalent. */
        int literal = conditional >= 0 && sd->encode_if[conditional] == SW_ENCODE_TRUE &&
                      p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "true");
        int i = literal ? conditional : sw_struct_field_index(sd, p->lex.t.text);
        int constant = conditional < 0 && !omit && p->lex.t.kind == SW_INT;
        int64_t integer = p->lex.t.value;
        if (!constant && (i < 0 || p->lex.t.kind != SW_ID))
            sw_die(line, "expected stored field in keyed encoding");
        sw_next(&p->lex);
        if (!constant && sw_accept_sym(p, "?")) {
            int opt = sd->fields[i].type;
            if (omit || conditional >= 0 || !sw_is_optional(p, opt) || !sw_is_struct(p, p->types[opt].inner))
                sw_die(line, "expected optional struct receiver in keyed encoding");
            int receiver = i;
            SwStruct *owner = &p->structs[p->types[p->types[opt].inner].ref];
            sw_expect_sym(p, ".");
            int mi = sw_methods_find(owner->methods, owner->nmethods, p->lex.t.text, 0);
            if (mi < 0) sw_die(line, "expected zero-argument encoding method");
            SwFunc *m = &owner->methods[mi];
            if (m->is_mutating || m->is_getter || m->is_generic || !m->has_result)
                sw_die(line, "expected nonmutating encoding method with result");
            sw_next(&p->lex);
            sw_expect_sym(p, "(");
            sw_expect_sym(p, ")");
            sw_expect_sym(p, "??");
            i = sw_struct_field_index(sd, p->lex.t.text);
            int ret = m->ret_type;
            if (p->types[ret].kind == SW_T_EFFECT_RESULT && p->types[ret].ref == SW_THROWS)
                ret = p->types[ret].inner;
            if (i < 0 || sd->fields[i].type != ret || sw_is_optional(p, ret) || sw_managed_type(p, ret))
                sw_die(line, "expected matching fallback field in keyed encoding");
            sd->encode_method[i] = m;
            sd->encode_receiver[i] = receiver;
            sw_next(&p->lex);
        }
        if (!constant && sd->key_index[i] >= 0) sw_die(line, "repeated encoding of a field is unsupported");
        if (!constant && !sw_derivable_field(p, sd->fields[i].type, SW_DERIVE_ENCODE))
            sw_die(line, "field '%s' is not encodable", sd->fields[i].name);
        sw_expect_sym(p, ",");
        sw_expect_word(p, "forKey");
        sw_expect_sym(p, ":");
        sw_expect_sym(p, ".");
        if (p->lex.t.kind != SW_ID) sw_die(line, "expected coding key");
        int k = sw_enum_case_index(p, keys, p->lex.t.text, line);
        if (used[k]++) sw_die(line, "duplicate encoding key");
        sd->encode_order[sd->encode_count++] = constant ? -k - 1 : i;
        if (constant) sd->encode_integer[k] = integer;
        else {
            sd->key_index[i] = k;
            sd->encode_nil[i] = !omit;
        }
        sw_next(&p->lex);
        sw_expect_sym(p, ")");
        if (conditional >= 0) {
            if (conditional != i) sw_die(line, "encoding condition must test the encoded field");
            (void)sw_accept_sym(p, ";");
            sw_expect_sym(p, "}");
        }
        (void)sw_accept_sym(p, ";");
    }
    p->lex = saved;
}

/* Sets and dictionaries use equality-based linear lookup. Reject fields
 * whose equality alone would not satisfy Swift's Hashable requirement. */
int sw_hashable_field(SwiftParser *p, int type) {
    SwType t = p->types[type];
    switch (t.kind) {
    case SW_T_OPTIONAL: case SW_T_VALUE_ARRAY: case SW_T_SET:
        return sw_hashable_field(p, t.inner);
    case SW_T_DICT: return sw_hashable_field(p, t.inner);
    case SW_T_INT64: case SW_T_INT32: case SW_T_UINT16: case SW_T_UINT32: return 1;
    case SW_T_STRUCT: return p->structs[t.ref].hashable;
    case SW_T_ENUM: return p->enums[t.ref].hashable || !p->enums[t.ref].has_payload;
    default: return sw_derivable_field(p, type, 0);
    }
}

/* Check concrete iteration witnesses after all method result types resolve,
 * including iterators declared after their sequence. */
static SwFunc *sw_iteration_method(SwStruct *sd, const char *name) {
    for (int i = 0; i < sd->nmethods; i++) {
        SwFunc *m = &sd->methods[i];
        if (!strcmp(m->name, name) && !m->is_getter && !m->is_generic && !m->nparams && m->has_result)
            return m;
    }
    sw_die(sd->decl_line, "'%s' requires %s()", sd->name, name);
    return NULL;
}

static void sw_check_iteration_alias(SwStruct *sd, const char *name, int expected) {
    for (int i = 0; i < sd->naliases; i++)
        if (!strcmp(sd->alias_names[i], name) && sd->alias_types[i] != expected)
            sw_die(sd->decl_line, "'%s' has inconsistent %s type", sd->name, name);
}

static int sw_iterator_element(SwiftParser *p, SwStruct *sd) {
    int t = sw_iteration_method(sd, "next")->ret_type;
    if (p->types[t].kind == SW_T_EFFECT_RESULT) t = p->types[t].inner;
    if (!sw_is_optional(p, t))
        sw_die(sd->decl_line, "AsyncIteratorProtocol requires next() to return an optional");
    int element = p->types[t].inner;
    sw_check_iteration_alias(sd, "Element", element);
    return element;
}

static void sw_check_async_sequence(SwiftParser *p, SwStruct *sd) {
    SwFunc *make = sw_iteration_method(sd, "makeAsyncIterator");
    int t = make->ret_type;
    if (!make->is_mutating && sw_is_struct(p, t)) {
        SwStruct *it = &p->structs[p->types[t].ref];
        for (int i = 0; i < it->nproto; i++) {
            if (strcmp(p->protocols[it->protos[i]].name, "AsyncIteratorProtocol")) continue;
            sw_check_iteration_alias(sd, "AsyncIterator", t);
            sw_check_iteration_alias(sd, "Element", sw_iterator_element(p, it));
            return;
        }
    }
    sw_die(sd->decl_line, "AsyncSequence requires nonmutating makeAsyncIterator() returning an AsyncIteratorProtocol conformer");
}

void sw_derive_struct(SwiftParser *p, SwStruct *sd) {
    int line = sd->decl_line;
    int custom_decode = sd->decodable && sw_decoder_initializer(p, sd->initializers);
    if (sd->encoder_body.line) sw_resolve_encoder(p, sd);
    else if ((sd->codable || (sd->decodable && !custom_decode)) && sd->coding_keys) {
        SwEnum *keys = &p->enums[p->types[sd->coding_keys].ref];
        for (int i = 0; i < sd->nfields; i++) sd->key_index[i] = -1;
        for (int k = 0; k < keys->ncases; k++) {
            int i = 0;
            while (i < sd->nfields && strcmp(keys->cases[k].name, sd->fields[i].name)) i++;
            if (i == sd->nfields) sw_die(line, "unknown coding key '%s'", keys->cases[k].name);
            sd->key_index[i] = k;
        }
    }
    for (int i = 0; i < sd->nproto; i++) {
        const char *name = p->protocols[sd->protos[i]].name;
        if (!strcmp(name, "AsyncIteratorProtocol")) sw_iterator_element(p, sd);
        if (!strcmp(name, "AsyncSequence")) sw_check_async_sequence(p, sd);
        if (!strcmp(name, "RawRepresentable") || !strcmp(name, "OptionSet")) {
            int raw = sd->nfields == 1 ? sd->fields[0].type : -1;
            if (raw < 0 || strcmp(sd->fields[0].name, "rawValue"))
                sw_die(line, "%s requires a single stored rawValue", name);
            if (sd->option_set) {
                if (raw != SW_TYPE_INT && p->types[raw].kind != SW_T_UINT64)
                    sw_die(line, "OptionSet requires an integer rawValue");
            } else if (raw != SW_TYPE_STRING && raw != SW_TYPE_INT)
                sw_die(line, "RawRepresentable requires a stored rawValue: String or Int");
            for (SwInitializer *init = sd->initializers; init; init = init->next)
                if (!init->throwing && (!sd->option_set || !init->failable) && init->nparams == 1 &&
                    !strcmp(init->labels[0], "rawValue") &&
                    init->types[0] == raw) sd->raw_init = init;
            if (!sd->raw_init) sw_die(line, "%s requires init(rawValue:) matching the stored property", name);
        }
        if (!strcmp(name, "CustomStringConvertible")) {
            int mi = sw_struct_member_index(sd, "description", 1);
            int fi = sw_struct_field_index(sd, "description");
            if (fi >= 0 && sd->fields[fi].type == SW_TYPE_STRING) sd->description_field = fi + 1;
            else if (mi >= 0 && sd->methods[mi].is_getter && sd->methods[mi].ret_type == SW_TYPE_STRING)
                sd->description_getter = &sd->methods[mi];
            else sw_die(line, "CustomStringConvertible requires a String description getter");
        }
        int coding = !strcmp(name, "Decodable") ? SW_DERIVE_DECODE : sw_encoding_protocol(name);
        if (coding && (sd->encoder_body.line || (coding == SW_DERIVE_DECODE && custom_decode))) continue;
        if (!strcmp(name, "Equatable") && sd->equality_core) continue;
        if (!strcmp(name, "Hashable") && sd->equality_core) {
            int custom = 0;
            for (int j = 0; j < sd->nmethods; j++) {
                SwFunc *m = &sd->methods[j];
                if (!strcmp(m->name, "hash") && !m->is_mutating && m->nparams == 1 &&
                    !strcmp(sd->method_labels[j][0], "into") && m->inout_mask == 1 &&
                    !m->has_result && p->types[m->ret_type].kind != SW_T_EFFECT_RESULT &&
                    p->types[m->ptypes[0]].kind == SW_T_HASHER) custom = 1;
            }
            if (custom) continue;
        }
        if (!coding && strcmp(name, "Equatable") && strcmp(name, "Hashable")) continue;
        for (int j = 0; j < sd->nfields; j++) {
            if (coding && sd->coding_keys && sd->key_index[j] < 0) {
                if (strcmp(name, "Encodable") && !custom_decode &&
                    sd->defaults[j].kind == SW_EOF && !sw_is_optional(p, sd->fields[j].type))
                    sw_die(line, "missing coding key for field '%s'", sd->fields[j].name);
                continue;
            }
            if (!strcmp(name, "Hashable") ? !sw_hashable_field(p, sd->fields[j].type) :
                !sw_derivable_field(p, sd->fields[j].type, coding))
                sw_die(line, "cannot synthesize %s for field '%s'", name, sd->fields[j].name);
        }
    }
}

/* Resolve concrete signatures in their lexical scope after all files have
 * contributed their types, before checking protocol requirements. */
static void sw_resolve_struct_methods(SwiftParser *p, SwStruct *sd) {
    SwLexer saved = p->lex;
    int outer = p->type_scope;
    p->type_scope = sd->type_id;
    for (int i = 0; i < sd->nmethods; i++) {
        SwSave sig = sd->method_signatures[i];
        if (!sig.line) continue;
        p->lex.pos = sig.pos;
        p->lex.line = sig.line;
        p->lex.t = sig.t;
        SwFunc *m = &sd->methods[i];
        if (m->is_generic) {
            char name[48];
            cf_str_copy(name, sizeof(name), m->name);
            int overloaded = m->overloaded;
            sw_declare_generic_method(p, m, name, 1, (int)(sd - p->structs),
                                      i, m->is_mutating, sig.line);
            m->overloaded = overloaded;
            SwGeneric *g = &p->generics[m->gen_index];
            memcpy(sd->method_labels[i], g->param_labels, sizeof(g->param_labels));
            for (int j = 0; j < i; j++) {
                SwFunc *other = &sd->methods[j];
                if (other->is_generic && !strcmp(other->name, name) &&
                    !memcmp(sd->method_labels[j], sd->method_labels[i], sizeof(g->param_labels)) &&
                    sw_generic_templates_equal(&p->generics[other->gen_index], g))
                    sw_die(sig.line, "duplicate method '%s'", name);
            }
            continue;
        }
        if (m->is_getter) {
            sw_expect_sym(p, ":");
            m->ret_type = sw_parse_type(p);
        } else {
            unsigned nparams = 0;
            p->inout_allowed = m->is_mutating ? 0 : 2;
            m->flat_arity = sw_signature(p, m->pnames, m->ptypes, &nparams, &m->ret_type,
                                         sig.line, m, sd->method_labels[i], 1);
            p->inout_allowed = 0;
            m->inout_mask = p->sig_inout_mask;
            m->nparams = (int)nparams;
            m->has_result = p->sig_has_result;
            if (!strcmp(m->name, "[]") && (nparams != 1 || !m->has_result || m->inout_mask ||
                m->default_mask || (strcmp(sd->method_labels[i][0], "_") &&
                                    strcmp(sd->method_labels[i][0], m->pnames[0]))))
                sw_die(sig.line, "subscript requires one unlabeled index and a result");
            if (!nparams && sw_struct_member_index(sd, m->name, 1) >= 0)
                sw_die(sig.line, "duplicate method '%s'", m->name);
            for (int j = 0; j < i; j++) {
                SwFunc *other = &sd->methods[j];
                if (strcmp(other->name, m->name) || other->nparams != m->nparams) continue;
                unsigned k = 0;
                while (k < nparams && m->ptypes[k] == other->ptypes[k] &&
                       !strcmp(sd->method_labels[i][k], sd->method_labels[j][k])) k++;
                if (k == nparams) sw_die(sig.line, "duplicate method '%s'", m->name);
            }
            m->body_pos = p->lex.pos;
            m->body_line = p->lex.line;
            m->body_tok = p->lex.t;
        }
        sw_expect_sym(p, "{");
        if (!strcmp(m->name, "[]") && p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "get")) {
            sw_next(&p->lex);
            sw_skip_block(p);
            if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "set")) {
                if (sd->nmethods == SW_MAX_STRUCT_METHODS || g_cf.core_count >= MAX_CORES)
                    sw_die(sig.line, "too many struct methods");
                sw_next(&p->lex);
                char params[16][48] = {{0}, "newValue"};
                strcpy(params[0], m->pnames[0]);
                if (sw_accept_sym(p, "(")) {
                    if (p->lex.t.kind != SW_ID) sw_die(sig.line, "expected setter parameter");
                    cf_str_copy(params[1], sizeof(params[1]), p->lex.t.text);
                    sw_next(&p->lex);
                    sw_expect_sym(p, ")");
                }
                int types[16] = {m->ptypes[0], m->ret_type};
                SwFunc *setter = &sd->methods[sd->nmethods++];
                sw_store_callable(setter, "[]=", g_cf.core_count++, params, types, 2, SW_TYPE_VOID,
                                  m->flat_arity + sw_value_arg_count(sw_type_nvals(p, m->ret_type)));
                setter->is_mutating = 1;
            }
        }
    }
    p->type_scope = outer;
    p->lex = saved;
}

static void sw_resolve_functions(SwiftParser *p, unsigned first) {
    SwLexer saved = p->lex;
    int outer = p->type_scope;
    int inout = p->inout_allowed;
    for (unsigned i = first; i < p->func_count; i++) {
        SwSave sig = p->function_signatures[i];
        if (!sig.line) continue; /* Imported functions already have signatures. */
        p->type_scope = p->function_scopes[i];
        p->lex.pos = sig.pos;
        p->lex.line = sig.line;
        p->lex.t = sig.t;
        SwFunc *f = &p->funcs[i];
        unsigned nparams = 0;
        p->inout_allowed = !f->is_getter;
        if (f->is_getter) {
            sw_expect_sym(p, ":");
            f->ret_type = sw_parse_type(p);
            if (sw_static_let(p, p->type_scope, strrchr(f->name, '.') + 1))
                sw_die(sig.line, "duplicate static property '%s'", f->name);
        } else {
            f->flat_arity = sw_signature(p, f->pnames, f->ptypes, &nparams, &f->ret_type,
                                         sig.line, f, p->function_labels[i], 1);
        }
        for (unsigned j = 0; j < i; j++) {
            SwFunc *other = &p->funcs[j];
            if (strcmp(other->name, f->name)) continue;
            f->overloaded = other->overloaded = 1;
            if (f->variadic || other->variadic) sw_die(sig.line, "variadic overloads are unsupported");
            if (other->nparams != (int)nparams) continue;
            unsigned k = 0;
            while (k < nparams && f->ptypes[k] == other->ptypes[k] &&
                   !strcmp(p->function_labels[i][k], p->function_labels[j][k])) k++;
            if (k == nparams) sw_die(sig.line, "duplicate function '%s'", f->name);
        }
        f->nparams = (int)nparams;
        f->inout_mask = f->is_getter ? 0 : p->sig_inout_mask;
        f->has_result = f->is_getter || p->sig_has_result;
        SwType scope = p->types[p->type_scope];
        SwStruct *owner = scope.kind == SW_T_STRUCT ? &p->structs[scope.ref] : NULL;
        SwClass *cd = scope.kind == SW_T_CLASS ? &p->classes[scope.ref] : NULL;
        SwEnum *en = scope.kind == SW_T_ENUM ? &p->enums[scope.ref] : NULL;
        int less = owner && owner->less_core == f->core;
        const char *member = strrchr(f->name, '.');
        if (owner && member && !strcmp(member, ".==")) {
            if (nparams == 2 && f->ptypes[0] == p->type_scope && sw_is_array(p, f->ptypes[1]) &&
                f->ret_type == SW_TYPE_BOOL && !f->default_mask && !f->inout_mask)
                owner->array_equality_core = f->core;
            else owner->equality_core = f->core;
        }
        if (owner && owner->array_pattern_core == f->core &&
            (nparams != 2 || !sw_is_array(p, f->ptypes[0]) || f->ptypes[1] != p->type_scope ||
             f->ret_type != SW_TYPE_BOOL || f->default_mask || f->inout_mask))
            sw_die(sig.line, "static ~= requires an [Int] pattern, a matching value and a Bool result");
        if (less || (en && en->equality_core == f->core) || (owner && owner->equality_core == f->core) || (cd && cd->equality_core == f->core)) {
            if (nparams != 2 || f->ptypes[0] != p->type_scope || f->ptypes[1] != p->type_scope ||
                f->ret_type != SW_TYPE_BOOL || f->default_mask || f->inout_mask)
                sw_die(sig.line, "static %s requires two operands of type '%s' and a Bool result",
                       less ? "<" : "==", sw_scope_name(p));
            if (owner && !less) owner->equatable = 1;
            if (en) en->equatable = 1;
        }
        /* Reuse the resolved signature and resume at the body in pass 2. */
        p->function_signatures[i] = (SwSave){p->lex.pos, p->lex.line, p->lex.t};
        sw_expect_sym(p, "{");
    }
    p->inout_allowed = inout;
    p->type_scope = outer;
    p->lex = saved;
}

static void sw_builtin_members(SwiftParser *p, const char *owner_name, int owner_type, int declare);

/* Use concrete receiver types and distinct core names for each
 * equality-constrained standard library extension. */
static int sw_concrete_receiver(const char *name) {
    return !strcmp(name, "Optional") || !strcmp(name, "Array");
}

static void sw_concrete_members(SwiftParser *p, int array, int inner, int declare) {
    int owner = array ? sw_array_type(p, inner, p->lex.t.line) : sw_type_intern(p, SW_T_OPTIONAL, 0, inner);
    char name[48];
    snprintf(name, sizeof(name), "%s_%d", array ? "Array" : "Optional", inner);
    int saved = p->type_scope;
    p->type_scope = owner;
    sw_builtin_members(p, name, owner, declare);
    p->type_scope = saved;
}

static void sw_array_members(SwiftParser *p, int proto, int declare) {
    SwLexer body = p->lex;
    int matched = 0;
    for (int i = 0; i < p->array_struct_count; i++) {
        int elem = p->structs[i].type_id;
        if (!sw_type_conforms(p, elem, proto)) continue;
        p->lex = body;
        sw_concrete_members(p, 1, elem, declare);
        matched = 1;
    }
    if (!matched) sw_skip_block(p);
}

/* Resolve Element.AssociatedType only after protocol witnesses have
 * been inferred. Keep the same set of receivers for body emission. */
void sw_declare_array_extensions(SwiftParser *p) {
    SwLexer saved = p->lex;
    p->array_struct_count = p->struct_count;
    for (int i = 0; i < p->array_extension_count; i++) {
        SwSave body = p->array_extensions[i].body;
        p->lex.pos = body.pos;
        p->lex.line = body.line;
        p->lex.t = body.t;
        sw_array_members(p, p->array_extensions[i].proto, 1);
    }
    p->lex = saved;
}

static void sw_concrete_extension(SwiftParser *p, int declare) {
    SwToken base = p->lex.t;
    int array = !strcmp(base.text, "Array");
    sw_next(&p->lex);
    sw_expect_word(p, "where");
    sw_expect_word(p, array ? "Element" : "Wrapped");
    if (array && sw_accept_sym(p, ":")) {
        SwProtocol *pr = sw_protocol_find(p, p->lex.t.text);
        if (!pr) sw_die(base.line, "unknown array element protocol '%s'", p->lex.t.text);
        int proto = (int)(pr - p->protocols);
        sw_next(&p->lex);
        if (declare) {
            int idx = p->array_extension_count++;
            p->array_extensions[idx].proto = proto;
            p->array_extensions[idx].body = (SwSave){p->lex.pos, p->lex.line, p->lex.t};
            sw_skip_block(p);
        } else sw_array_members(p, proto, 0);
        return;
    }
    sw_expect_sym(p, "==");
    sw_concrete_members(p, array, sw_parse_type(p), declare);
}

static void sw_resolve_extensions(SwiftParser *p) {
    SwLexer saved = p->lex;
    for (int i = 0; i < p->extension_count; i++) {
        SwSave ext = p->extensions[i];
        p->lex.pos = ext.pos;
        p->lex.line = ext.line;
        p->lex.t = ext.t;
        sw_next(&p->lex);
        if (sw_concrete_receiver(p->lex.t.text)) {
            sw_concrete_extension(p, 1);
            continue;
        }
        SwGenericType *gt = sw_gen_type_find(p, p->lex.t.text);
        if (!gt || gt->kind != 1)
            sw_die(ext.line, "constrained extension requires a generic struct '%s'", p->lex.t.text);
        int tpl = (int)(gt - p->gen_types);
        sw_next(&p->lex);
        sw_expect_word(p, "where");
        int k = 0;
        while (k < gt->ntypes && strcmp(gt->tnames[k], p->lex.t.text)) k++;
        if (k == gt->ntypes || p->lex.t.kind != SW_ID)
            sw_die(ext.line, "expected generic parameter of '%s'", gt->name);
        sw_next(&p->lex);
        int type = -1, proto = -1;
        if (sw_accept_sym(p, ":")) {
            SwProtocol *pr = sw_protocol_find(p, p->lex.t.text);
            if (!pr) sw_die(ext.line, "unknown extension protocol '%s'", p->lex.t.text);
            proto = (int)(pr - p->protocols);
            sw_next(&p->lex);
        } else {
            sw_expect_sym(p, "==");
            type = sw_parse_type(p);
        }
        sw_expect_sym(p, "{");
        p->generic_type_decl = tpl;
        while (!sw_accept_sym(p, "}")) {
            sw_access_modifier(p);
            int mutating = p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "mutating");
            if (mutating) sw_next(&p->lex);
            sw_expect_word(p, "func");
            int line = p->lex.t.line;
            if (p->lex.t.kind != SW_ID) sw_die(line, "expected extension method name");
            if (gt->nmethods == SW_MAX_STRUCT_METHODS) sw_die(line, "too many generic struct methods");
            SwGenMethod *gm = &gt->methods[gt->nmethods];
            memset(gm, 0, sizeof(*gm));
            cf_str_copy(gm->name, sizeof(gm->name), p->lex.t.text);
            sw_next(&p->lex);
            gm->line = line;
            gm->is_mutating = mutating;
            gm->extension_param = k + 1;
            gm->extension_type = type;
            gm->extension_protocol = proto;
            sw_template_signature(p, gm, line);
            if (mutating && p->types[gm->ret_type].kind == SW_T_EFFECT_RESULT)
                sw_die(line, "effectful mutating generic methods are unsupported");
            gm->body_pos = p->lex.pos;
            gm->body_line = p->lex.line;
            gm->body_tok = p->lex.t;
            sw_skip_block(p);
            (void)sw_accept_sym(p, ";");
            gt->nmethods++;
            for (int j = 0; j < p->struct_count; j++) {
                SwStruct *sd = &p->structs[j];
                if (sd->from_generic && sd->gen_tpl == tpl)
                    sw_attach_extension_method(p, sd, gm);
            }
        }
        p->generic_type_decl = -1;
    }
    p->lex = saved;
}

/* Reserve a core immediately but leave the signature untouched until the
 * parameter and result types have complete layouts across all files. */
static void sw_defer_class_member(SwiftParser *p, SwFunc *m, const char *name, int line) {
    int generic = p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "<");
    if (!generic && g_cf.core_count >= MAX_CORES) sw_die(line, "too many class methods");
    sw_store_callable(m, name, generic ? 0 : g_cf.core_count++, NULL, NULL, 0, 0, 0);
    m->is_generic = generic;
    m->body_pos = p->lex.pos;
    m->body_line = p->lex.line;
    m->body_tok = p->lex.t;
    if (!generic) sw_skip_parameters(p);
    sw_parse_generic_skip(p);
}

void sw_prepare_class_subscript(SwiftParser *p, SwFunc *m, char labels[][48]) {
    SwLexer saved = p->lex;
    p->lex.pos = m->body_pos;
    p->lex.line = m->body_line;
    p->lex.t = m->body_tok;
    sw_expect_sym(p, "{");
    if (m->nparams != 1 || !m->has_result || m->inout_mask || m->default_mask ||
        (strcmp(labels[0], "_") && strcmp(labels[0], m->pnames[0])) ||
        p->types[m->ret_type].kind == SW_T_EFFECT_RESULT)
        sw_die(m->body_line, "subscript requires one unlabeled index and a result");
    if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "get")) {
        sw_next(&p->lex);
        sw_skip_block(p);
        if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "set")) {
            if (g_cf.core_count >= MAX_CORES) sw_die(m->body_line, "too many class accessors");
            m->setter_core = g_cf.core_count++;
        }
    }
    p->lex = saved;
}

static void sw_resolve_class_members(SwiftParser *p, SwClass *cd) {
    if (cd->from_generic) return;
    SwLexer saved = p->lex;
    int outer = p->type_scope;
    p->type_scope = cd->type_id;
    for (int i = cd->has_init ? -1 : 0; i < cd->nmethods; i++) {
        SwFunc *m = i < 0 ? &cd->init : &cd->methods[i];
        if (m->is_getter) {
            if (m->ret_type < 0) {
                p->lex.pos = m->body_pos;
                p->lex.line = m->body_line;
                p->lex.t = m->body_tok;
                sw_expect_sym(p, ":");
                m->ret_type = sw_parse_type(p);
            }
            continue;
        }
        p->lex.pos = m->body_pos;
        p->lex.line = m->body_line;
        p->lex.t = m->body_tok;
        unsigned nparams = 0;
        int allowed = p->inout_allowed;
        int initializer = !strcmp(m->name, "init");
        char (*labels)[48] = i < 0 ? cd->init_labels : cd->method_labels[i];
        if (m->is_generic) {
            char name[48];
            cf_str_copy(name, sizeof(name), m->name);
            int convenience = m->is_convenience;
            int overloaded = m->overloaded, line = m->body_line;
            sw_declare_generic_method(p, m, name, 3, (int)(cd - p->classes), i, 0, m->body_line);
            SwGeneric *g = &p->generics[m->gen_index];
            m->is_convenience = g->is_convenience = convenience;
            m->overloaded = overloaded;
            memcpy(labels, g->param_labels, sizeof(cd->init_labels));
            for (int j = 0; j < i; j++) {
                SwFunc *other = &cd->methods[j];
                if (other->is_generic && !strcmp(other->name, name) &&
                    !memcmp(cd->method_labels[j], labels, sizeof(g->param_labels)) &&
                    sw_generic_templates_equal(&p->generics[other->gen_index], g))
                    sw_die(line, "duplicate method '%s'", name);
            }
            continue;
        }
        p->inout_allowed = initializer ? 0 : 2;
        m->flat_arity = sw_signature(p, m->pnames, m->ptypes, &nparams, &m->ret_type,
                                     m->body_line, m, labels, 1);
        p->inout_allowed = allowed;
        m->inout_mask = p->sig_inout_mask;
        if (!initializer && !nparams && (sw_class_member_index(cd, m->name, 1) >= 0 ||
                                         sw_class_field_index(cd, m->name) >= 0))
            sw_die(m->body_line, "duplicate method '%s'", m->name);
        for (int j = initializer ? -1 : 0; j < i; j++) {
            SwFunc *other = j < 0 ? &cd->init : &cd->methods[j];
            char (*prior)[48] = j < 0 ? cd->init_labels : cd->method_labels[j];
            if (strcmp(other->name, m->name) || other->nparams != (int)nparams) continue;
            unsigned k = 0;
            while (k < nparams && m->ptypes[k] == other->ptypes[k] &&
                   !strcmp(labels[k], prior[k])) k++;
            if (k == nparams) sw_die(m->body_line, "duplicate method '%s'", m->name);
        }
        m->nparams = (int)nparams;
        m->has_result = p->sig_has_result;
        if (i >= 0 && cd->objc_actions[i] &&
            (m->has_result || m->inout_mask || nparams > 1 ||
             (nparams && (strcmp(labels[0], "_") || p->types[m->ptypes[0]].kind != SW_T_ANY)) ||
             (m->ret_type >= 0 && p->types[m->ret_type].kind == SW_T_EFFECT_RESULT)))
            sw_die(m->body_line, "@objc action requires () or (_ sender: Any) returning Void");
        if (m->flat_arity + 1 > MAX_CALL_ARGS)
            sw_die(m->body_line, "too many flattened parameters in method '%s'", m->name);
        if (initializer && m->has_result) sw_die(m->body_line, "init cannot declare a return type");
        if (m->is_failable) {
            if (m->ret_type >= 0 && p->types[m->ret_type].kind == SW_T_EFFECT_RESULT)
                sw_die(m->body_line, "throwing or async init? is unsupported");
            /* Only the status crosses the initializer call. The caller owns self. */
            m->ret_type = SW_TYPE_BOOL;
        }
        if (initializer && p->types[m->ret_type].kind == SW_T_EFFECT_RESULT &&
            (p->types[m->ret_type].ref & SW_ASYNC))
            sw_die(m->body_line, "async class initializers are unsupported");
        m->body_pos = p->lex.pos;
        m->body_line = p->lex.line;
        m->body_tok = p->lex.t;
        sw_expect_sym(p, "{");
        if (!strcmp(m->name, "[]")) sw_prepare_class_subscript(p, m, labels);
    }
    for (int i = 0; i < SW_VIEW_OVERRIDE_COUNT; i++) {
        if (!cd->view_overrides[i]) continue;
        const char *name = sw_view_names[i];
        int index = sw_class_method_index(cd, name);
        SwFunc *m = index < 0 ? NULL : &cd->methods[index];
        if (!m || m->is_generic || m->overloaded || m->nparams != (i == SW_WINDOW_CONSTRAIN ? 2 : i == SW_VIEW_SIZE || i == SW_VIEW_RESIZE_SUBVIEWS || i == SW_VIEW_HIT || i == SW_VIEW_DRAW || i == SW_VIEW_DRAW_DIVIDER || i == SW_VIEW_COMMAND || sw_view_sender_method(i) || i >= SW_VIEW_KEY_DOWN) ||
            m->is_getter != (i >= SW_VIEW_OPAQUE && i <= SW_VIEW_DIVIDER_COLOR) || m->setter_core ||
            (i == SW_WINDOW_CONSTRAIN && (m->ptypes[0] != sw_named_type(p, "CGRect") ||
             m->ret_type != m->ptypes[0] || !sw_is_optional(p, m->ptypes[1]) ||
             p->types[m->ptypes[1]].inner != sw_named_type(p, "NSScreen") ||
             strcmp(cd->method_labels[index][0], "_") || strcmp(cd->method_labels[index][1], "to"))) ||
            (i == SW_VIEW_HIT && (m->ptypes[0] != sw_named_type(p, "CGPoint") ||
             !sw_is_optional(p, m->ret_type) || p->types[m->ret_type].inner != sw_named_type(p, "NSView"))) ||
            (i == SW_VIEW_RESIZE_SUBVIEWS && strcmp(cd->method_labels[index][0], "withOldSize")) ||
            ((i == SW_VIEW_SIZE || i == SW_VIEW_RESIZE_SUBVIEWS) && m->ptypes[0] != sw_named_type(p, "CGSize")) ||
            (i == SW_VIEW_THICKNESS && m->ret_type != SW_TYPE_DOUBLE) ||
            (i == SW_VIEW_DIVIDER_COLOR && m->ret_type != sw_named_type(p, "NSColor")) ||
            (i == SW_VIEW_DRAW_DIVIDER && strcmp(cd->method_labels[index][0], "in")) ||
            ((i == SW_VIEW_DRAW || i == SW_VIEW_DRAW_DIVIDER) && m->ptypes[0] != sw_named_type(p, "CGRect")) ||
            (i >= SW_VIEW_OPAQUE && i <= SW_WINDOW_MAIN && m->ret_type != SW_TYPE_BOOL) ||
            (i == SW_VIEW_LAYER && m->ret_type != sw_named_type(p, "CALayer")) ||
            (sw_view_sender_method(i) && (!sw_is_optional(p, m->ptypes[0]) ||
             p->types[p->types[m->ptypes[0]].inner].kind != SW_T_ANY || strcmp(cd->method_labels[index][0], "_"))) ||
            (i == SW_VIEW_COMMAND && (m->ptypes[0] != sw_named_type(p, "Selector") ||
             strcmp(cd->method_labels[index][0], "by"))) ||
            (i == SW_VIEW_FIRST_MOUSE && (!sw_is_optional(p, m->ptypes[0]) ||
             p->types[m->ptypes[0]].inner != sw_named_type(p, "NSEvent") || strcmp(cd->method_labels[index][0], "for"))) ||
            (i >= SW_VIEW_DRAG_ENTER && (m->ptypes[0] != sw_named_type(p, "NSDraggingInfo") ||
             strcmp(cd->method_labels[index][0], "_"))) ||
            (sw_view_drag_result(i) && m->ret_type != sw_named_type(p, "NSDragOperation")) ||
            (i == SW_WINDOW_RESPONDER && (!sw_is_optional(p, m->ptypes[0]) ||
             p->types[m->ptypes[0]].inner != sw_named_type(p, "NSResponder") || strcmp(cd->method_labels[index][0], "_"))) ||
            (i == SW_WINDOW_SEND && (m->ptypes[0] != sw_named_type(p, "NSEvent") || strcmp(cd->method_labels[index][0], "_"))) ||
            (i >= SW_VIEW_KEY_DOWN && i < SW_WINDOW_SEND && i != SW_VIEW_FIRST_MOUSE && (m->ptypes[0] != sw_named_type(p, "NSEvent") ||
             strcmp(cd->method_labels[index][0], "with"))) ||
            (sw_view_bool_method(i) && m->ret_type != SW_TYPE_BOOL) ||
            (i >= SW_VIEW_BACKING && !sw_view_bool_method(i) && !sw_view_drag_result(i) && (m->has_result || p->types[m->ret_type].kind == SW_T_EFFECT_RESULT)))
            sw_die(cd->init.body_line, "invalid NSView override '%s'", name);
    }
    p->lex = saved;
    p->type_scope = outer;
}

/* A constant can inherit its type from a later declaration, including
 * the first sibling in an array. Resolve the chain before emitting accessors. */
static int sw_static_type(SwiftParser *p, SwStaticLet *item) {
    if (item->type >= 0) return item->type;
    int line = item->literal.line;
    if (item->type == -2) sw_die(line, "cyclic static type inference for '%s'", item->name);
    item->type = -2;
    int outer = p->type_scope;
    p->type_scope = item->owner;
    int type;
    if (item->factory) {
        /* Field layout precedes signature resolution. Read the declared
         * result without emitting the call or consuming its body. */
        SwLexer saved = p->lex;
        type = -1;
        for (unsigned i = 0; i < p->func_count; i++) {
            if (p->function_scopes[i] != item->owner) continue;
            const char *member = strrchr(p->funcs[i].name, '.');
            if (!member || strcmp(member + 1, item->inferred_member)) continue;
            SwSave sig = p->function_signatures[i];
            p->lex.pos = sig.pos;
            p->lex.line = sig.line;
            p->lex.t = sig.t;
            if (!sw_accept_sym(p, "(") || !sw_accept_sym(p, ")") || !sw_accept_sym(p, "->")) continue;
            type = sw_parse_type(p);
            break;
        }
        p->lex = saved;
        if (type < 0) sw_die(line, "cannot infer result of static call '%s'", item->inferred_member);
    } else if (item->inferred_member[0]) {
        int owner = item->deferred_array || item->map_source[0] ? item->owner : sw_type_lookup(p, item->literal.text, line);
        SwStaticLet *ref = sw_static_let(p, owner, item->inferred_member);
        if (!ref || ref->task_local) sw_die(line, "unknown static constant '%s'", item->inferred_member);
        type = sw_static_type(p, ref);
    } else type = sw_type_lookup(p, item->literal.text, line);
    p->type_scope = outer;
    item->type = item->deferred_array ? sw_array_type(p, type, line) : type;
    return item->type;
}

static void sw_actor_check_sig(SwiftParser *p, SwActor *ac, const char *kind, SwFunc *f, int line);

static void sw_resolve_actor_method(SwiftParser *p, SwActor *ac, int mi) {
    SwFunc *m = &ac->methods[mi];
    int outer = p->type_scope;
    p->type_scope = ac->type_id;
    p->lex.pos = m->body_pos;
    p->lex.line = m->body_line;
    p->lex.t = m->body_tok;
    unsigned nparams = 0;
    int mline = m->body_line;
    const char *mname = m->name;
    int allowed = p->inout_allowed;
    p->inout_allowed = (g_cf.cli_flags & CLI_VERILOG) ? 0 : 2;
    m->flat_arity = sw_signature(p, m->pnames, m->ptypes, &nparams, &m->ret_type,
                                 mline, m, ac->method_labels[mi], 1);
    p->inout_allowed = allowed;
    m->inout_mask = p->sig_inout_mask;
    for (int i = 0; i < mi; i++) {
        SwFunc *other = &ac->methods[i];
        if (strcmp(other->name, mname) || other->nparams != (int)nparams) continue;
        unsigned j = 0;
        while (j < nparams && m->ptypes[j] == other->ptypes[j] &&
               !strcmp(ac->method_labels[mi][j], ac->method_labels[i][j])) j++;
        if (j == nparams) sw_die(mline, "duplicate actor method '%s'", mname);
    }
    m->nparams = (int)nparams;
    m->has_result = p->sig_has_result;
    sw_actor_check_sig(p, ac, "method", m, mline);
    SwSave body = {p->lex.pos, p->lex.line, p->lex.t};
    m->body_pos = body.pos;
    m->body_line = body.line;
    m->body_tok = body.t;
    sw_expect_sym(p, "{");
    p->type_scope = outer;
}


/* A Swift view reference always points at the first Swift ivar in the
 * hierarchy. Each descendant adds storage after the inherited prefix. */
static void sw_inherit_class(SwiftParser *p, SwClass *cd) {
    if (!cd->swift_parent && (!cd->view_parent_name[0] || cd->view_parent)) return;
    int line = cd->init.body_line;
    SwClass *base;
    int prefix;
    if (cd->swift_parent) {
        base = &p->classes[p->types[cd->swift_parent].ref];
        /* Native siblings share a tag after the base fields and a common
         * reference count offset after the widest subclass payload. */
        if (!base->class_tag) base->class_tag = base->total_nvals + 1;
        prefix = cd->class_tag = base->class_tag;
    } else {
        base = sw_class_find(p, cd->view_parent_name);
        if (!base || !base->view_dealloc || base->view_base != cd->view_base)
            sw_die(line, "invalid view superclass '%s'", cd->view_parent_name);
        if (base->has_init && !cd->has_init)
            sw_die(line, "Swift view subclass requires an explicit initializer");
        sw_inherit_class(p, base);
        cd->view_parent = base->type_id;
        prefix = base->total_nvals - 1;
    }
    if (cd->total_nvals + prefix > SW_MAX_WIRES || cd->nfields + base->nfields > SW_MAX_CLASS_FIELDS)
        sw_die(line, "inherited class fields exceed storage limits");
    cd->total_nvals += prefix;
    for (int i = 0; i < cd->nfields; i++) cd->field_off[i] += prefix;
    cd->inherited_fields = base->nfields;
    for (int i = 0; i < base->nfields; i++) {
        if (sw_class_field_index(cd, base->fields[i].name) >= 0)
            sw_die(line, "duplicate inherited field '%s'", base->fields[i].name);
        int j = cd->nfields++;
        cd->fields[j] = base->fields[i];
        cd->lazy_field[j] = base->lazy_field[i];
        cd->field_core[j] = base->field_core[i];
        cd->did_set[j] = base->did_set[i];
        cd->field_off[j] = base->field_off[i];
        sw_default_field(cd, j);
    }
    int own = cd->nmethods;
    if (cd->swift_parent || cd->view_parent) {
        if (cd->swift_parent && cd->total_nvals > base->total_nvals) base->total_nvals = cd->total_nvals;
        for (int j = 0; j < own; j++) {
            SwFunc *m = &cd->methods[j];
            if (!strcmp(m->name, "init")) continue;
            if (cd->view_parent && !cd->method_override[j]) continue;
            int k = sw_class_method_index(base, m->name);
            if (k < 0 && !cd->method_override[j]) continue;
            if (k < 0 || !cd->method_override[j] || base->method_final[k])
                sw_die(m->body_line, "invalid override of '%s'", m->name);
            SwFunc *parent = &base->methods[k];
            if (parent->is_generic || parent->overloaded || parent->is_getter || m->is_generic ||
                m->overloaded || m->is_getter || m->nparams != parent->nparams ||
                m->ret_type != parent->ret_type || m->inout_mask != parent->inout_mask ||
                m->main_actor != parent->main_actor)
                sw_die(m->body_line, "incompatible override of '%s'", m->name);
            for (int a = 0; a < m->nparams; a++)
                if (parent->ptypes[a] != m->ptypes[a] || strcmp(base->method_labels[k][a], cd->method_labels[j][a]))
                    sw_die(m->body_line, "incompatible override of '%s'", m->name);
        }
    }
    for (int i = 0; i < base->nmethods; i++) {
        SwFunc *m = &base->methods[i];
        if (!strcmp(m->name, "init")) continue;
        int prior = sw_class_method_index(cd, m->name);
        if (prior >= 0 && prior < own) continue;
        sw_reserve_class_method(cd, line);
        int j = cd->nmethods++;
        cd->methods[j] = *m;
        cd->method_final[j] = base->method_final[i];
        if (cd->view_parent) cd->method_override[j] = base->method_override[i];
        memcpy(cd->method_labels[j], base->method_labels[i], sizeof(cd->method_labels[j]));
    }
}

void sw_resolve_protocols(SwiftParser *p) {
    for (int i = 0; i < p->protocol_count; i++) {
        SwProtocol *pr = &p->protocols[i];
        for (int j = 0; j < pr->nprops; j++) {
            SwProtoProp *prop = &pr->props[j];
            if (prop->type < 0 && prop->deferred.line)
                prop->type = sw_resolve_stored_type(p, &prop->deferred);
        }
    }
    for (int i = 0; i < p->nstatic_lets; i++)
        if (p->static_lets[i].init_core) sw_static_type(p, &p->static_lets[i]);
    for (int i = 0; i < p->protocol_count; i++)
        sw_resolve_parent(p, &p->protocols[i]);
    for (int i = 0; i < p->struct_count; i++) {
        SwStruct *sd = &p->structs[i];
        if (sd->pending_layout) sw_layout_struct(p, sd);
        sw_resolve_struct_methods(p, sd);
        if (sd->dynamic_base[0]) {
            int fi = sw_struct_field_index(sd, sd->dynamic_base);
            int mi = sw_struct_member_index(sd, sd->dynamic_base, 1);
            int type = fi >= 0 ? sd->fields[fi].type :
                       mi >= 0 && !sd->methods[mi].is_mutating ? sd->methods[mi].ret_type : -1;
            if (type != sd->dynamic_root)
                sw_die(sd->decl_line, "forwarding property does not match KeyPath root");
        }
        for (SwInitializer *init = sd->initializers; init; init = init->next)
            sw_resolve_initializer(p, sd->type_id, init);
        sw_expand_protocols(p, sd->protos, &sd->nproto, 1, NULL);
        for (int j = 0; j < sd->nproto; j++) {
            const char *name = p->protocols[sd->protos[j]].name;
            if (!strcmp(name, "CaseIterable")) {
                SwStaticLet *cases = sw_static_let(p, sd->type_id, "allCases");
                if (!cases || cases->task_local || cases->type < 0 ||
                    p->types[cases->type].kind != SW_T_VALUE_ARRAY ||
                    p->types[cases->type].inner != sd->type_id)
                    sw_die(sd->decl_line, "CaseIterable struct requires static allCases of type [Self]");
            }
            if (!strcmp(name, "Comparable")) {
                if (!sd->less_core) sw_die(sd->decl_line, "Comparable requires static func <");
                sd->equatable = 1;
            }
            if (!strcmp(name, "ExpressibleByIntegerLiteral")) {
                for (SwInitializer *init = sd->initializers; init; init = init->next)
                    if (!init->throwing && !init->failable && init->nparams == 1 && !strcmp(init->labels[0], "integerLiteral") &&
                        init->types[0] == SW_TYPE_INT)
                        sd->integer_literal_init = init;
                if (!sd->integer_literal_init)
                    sw_die(sd->decl_line, "'%s' requires init(integerLiteral: Int)", sd->name);
            }
            if (!strcmp(name, "ExpressibleByStringLiteral")) {
                for (SwInitializer *init = sd->initializers; init; init = init->next)
                    if (!init->throwing && !init->failable && init->nparams == 1 && !strcmp(init->labels[0], "stringLiteral") &&
                        init->types[0] == SW_TYPE_STRING)
                        sd->string_literal_init = init;
                if (!sd->string_literal_init)
                    sw_die(sd->decl_line, "'%s' requires init(stringLiteral: String)", sd->name);
            }
            if (sw_encoding_protocol(name)) sd->codable = 1;
            if (!strcmp(name, "Decodable") || !strcmp(name, "Codable")) sd->decodable = 1;
            if (!strcmp(name, "Hashable")) sd->hashable = 1;
            if (!strcmp(name, "Equatable") || sd->hashable) sd->equatable = 1;
        }
    }
    for (int i = 0; i < p->enum_count; i++)
        if (p->enums[i].pending_layout) sw_layout_enum(p, &p->enums[i]);
    for (int i = 0; i < p->type_count; i++) {
        if (!p->pending_dict_line[i]) continue;
        if (sw_type_nvals(p, p->types[i].ref) > SW_MAX_WIRES)
            sw_die(p->pending_dict_line[i], "unsupported dictionary key width");
        if (sw_type_nvals(p, p->types[i].inner) >= SW_MAX_WIRES)
            sw_die(p->pending_dict_line[i], "unsupported dictionary value type");
    }
    /* Resolve widths after layout, including Scope.current: Scope?. */
    for (int i = 0; i < p->nstatic_lets; i++) {
        SwStaticLet *item = &p->static_lets[i];
        if (!item->task_local) continue;
        if (!cf_target_darwin() || (g_cf.cli_flags & CLI_VERILOG))
            sw_die(item->literal.line, "task locals require inline macOS execution");
        int n = sw_type_nvals(p, item->type);
        if (n < 1 || n > SW_MAX_WIRES) sw_die(item->literal.line, "task-local value exceeds wire limit");
        char name[48];
        snprintf(name, sizeof(name), "__swift_task_local_%d", i);
        item->offset = sw_global_alloc(p, name, 8 * n, 8, (CType){.base = TY_I64});
        memset(g_cf.data_arena + item->offset, 0, 8 * n);
        memcpy(g_cf.data_arena + item->offset, &item->literal.value, 8);
        if (item->literal.value)
            cf_record_global_initializer((GlobalInit){.data_off = item->offset,
                .mem_kind = MEM_I64, .sym_kind = INIT_VALUE, .val = item->literal.value});
    }
    sw_resolve_extensions(p);
    sw_resolve_functions(p, 0);
    SwLexer saved = p->lex;
    int outer = p->type_scope;
    for (int ei = 0; ei < p->enum_count; ei++) {
        SwEnum *en = &p->enums[ei];
        p->type_scope = en->type_id;
        for (int mi = 0; mi < en->nmethods; mi++) {
            SwFunc *m = &en->methods[mi];
            if (m->is_generic || m->is_getter || !m->body_line) continue;
            p->lex.pos = m->body_pos;
            p->lex.line = m->body_line;
            p->lex.t = m->body_tok;
            unsigned nparams = 0;
            p->inout_allowed = m->is_mutating ? 0 : 2;
            m->flat_arity = sw_signature(p, m->pnames, m->ptypes, &nparams, &m->ret_type,
                                         m->body_line, m, en->method_labels[mi], !m->is_mutating);
            for (int j = 0; j < mi; j++) {
                SwFunc *other = &en->methods[j];
                if (strcmp(other->name, m->name) || other->nparams != (int)nparams) continue;
                unsigned k = 0;
                while (k < nparams && m->ptypes[k] == other->ptypes[k] &&
                       !strcmp(en->method_labels[mi][k], en->method_labels[j][k])) k++;
                if (k == nparams) sw_die(m->body_line, "duplicate method '%s'", m->name);
            }
            p->inout_allowed = 0;
            m->nparams = (int)nparams;
            m->inout_mask = p->sig_inout_mask;
            m->has_result = p->sig_has_result;
            m->body_pos = p->lex.pos;
            m->body_line = p->lex.line;
            m->body_tok = p->lex.t;
            sw_expect_sym(p, "{");
        }
    }
    p->type_scope = outer;
    /* Actor method signatures can name models declared in later files. */
    for (int ai = 0; ai < p->actor_count; ai++) {
        SwActor *ac = &p->actors[ai];
        for (int mi = 0; mi < ac->nmethods; mi++) {
            SwFunc *m = &ac->methods[mi];
            if (!m->is_generic) {
                if (!m->is_getter) {
                    sw_resolve_actor_method(p, ac, mi);
                    sw_actor_check_result(p, ac, m, m->body_line);
                }
                continue;
            }
            p->lex.pos = m->body_pos;
            p->lex.line = m->body_line;
            p->lex.t = m->body_tok;
            char name[48];
            snprintf(name, sizeof(name), "%s", m->name);
            int scope = p->type_scope;
            p->type_scope = ac->type_id;
            sw_declare_generic_method(p, m, name, SW_GENERIC_ACTOR, ai, mi, 0, m->body_line);
            p->type_scope = scope;
            SwGeneric *g = &p->generics[m->gen_index];
            memcpy(ac->method_labels[mi], g->param_labels, sizeof(g->param_labels));
            m->default_mask = g->nil_defaults;
        }
    }
    /* An isolated function executes as one dispatcher case. The receiver
     * selects the mailbox and is bound to the instance's local handle. */
    for (unsigned i = 0; i < p->func_count; i++) {
        SwFunc *f = &p->funcs[i];
        if (!f->isolated_param) continue;
        int receiver = f->isolated_param - 1;
        SwActor *ac = &p->actors[p->types[f->ptypes[receiver]].ref];
        SwSave body = p->function_signatures[i];
        if (f->inout_mask || f->variadic || f->main_actor || p->types[f->ret_type].kind == SW_T_EFFECT_RESULT)
            sw_die(body.line, "isolated functions require a synchronous nonthrowing signature");
        if (ac->nmethods == SW_MAX_ACTOR_METHODS) sw_die(body.line, "too many actor methods");
        SwFunc *m = &ac->methods[ac->nmethods++];
        f->isolated_owner = p->function_scopes[i];
        f->isolated_message = ac->nmethods;
        *m = *f;
        snprintf(m->name, sizeof(m->name), "#isolated_%u", i);
        m->body_pos = body.pos;
        m->body_line = body.line;
        m->body_tok = body.t;
        m->default_mask = 0;
        sw_actor_check_result(p, ac, m, body.line);
    }
    p->lex = saved;
    for (int i = 0; i < p->enum_count; i++) {
        SwEnum *en = &p->enums[i];
        int outer = p->type_scope;
        p->type_scope = en->type_id;
        for (int j = 0; j < en->nmethods; j++) {
            SwFunc *getter = &en->methods[j];
            if (!getter->is_getter || getter->ret_type >= 0) continue;
            p->lex.pos = getter->body_pos;
            p->lex.line = getter->body_line;
            p->lex.t = getter->body_tok;
            getter->ret_type = sw_parse_type(p);
        }
        p->type_scope = outer;
    }
    p->lex = saved;
    for (int i = 0; i < p->class_count; i++)
        sw_resolve_class_members(p, &p->classes[i]);
    for (int i = 0; i < p->class_count; i++)
        sw_inherit_class(p, &p->classes[i]);
    for (int i = 0; i < p->class_count; i++) {
        SwClass *cd = &p->classes[i];
        if (cd->swift_parent) cd->total_nvals = p->classes[p->types[cd->swift_parent].ref].total_nvals;
    }
    for (int i = 0; i < p->struct_count; i++)
        sw_derive_struct(p, &p->structs[i]);
    for (int i = 0; i < p->class_count; i++)
        sw_expand_protocols(p, p->classes[i].protos, &p->classes[i].nproto, 0, &p->classes[i]);
    for (int i = 0; i < p->enum_count; i++) {
        SwEnum *en = &p->enums[i];
        for (SwInitializer *init = en->initializers; init; init = init->next)
            sw_resolve_initializer(p, en->type_id, init);
        sw_expand_protocols(p, en->protos, &en->nproto, en->string_raw || en->equatable || en->codable, NULL);
        if (en->case_iterable && en->has_payload && !sw_static_let(p, en->type_id, "allCases"))
            sw_die(en->decl_line, "cannot synthesize CaseIterable for an enum with associated values");
        if (en->codable && !en->string_raw) sw_resolve_enum_encoder(p, en);
        if (en->decodable && !en->codable) {
            for (int j = 0; j < en->ncases; j++) {
                SwEnumCase *ec = &en->cases[j];
                for (int k = 0; k < ec->nfields; k++)
                    if (!sw_derivable_field(p, ec->field_types[k], SW_DERIVE_DECODE))
                        sw_die(en->decl_line, "cannot synthesize Decodable for case '%s'", ec->name);
            }
        }
        if (!en->equatable || (en->equality_core && !en->hashable)) continue;
        for (int j = 0; j < en->ncases; j++) {
            SwEnumCase *ec = &en->cases[j];
            for (int k = 0; k < ec->nfields; k++)
                if (en->hashable ? !sw_hashable_field(p, ec->field_types[k]) :
                    !sw_derivable_field(p, ec->field_types[k], 0))
                    sw_die(en->decl_line, "cannot synthesize %s for case '%s'",
                           en->hashable ? "Hashable" : "Equatable", ec->name);
        }
    }
    for (int i = 0; i < p->gen_type_count; i++)
        sw_expand_protocols(p, p->gen_types[i].protos, &p->gen_types[i].nproto, p->gen_types[i].kind == 1, NULL);
}

static int sw_protocol_method_attribute(SwiftParser *p) {
    int isolated = 0, discardable = 0;
    while (sw_accept_sym(p, "@")) {
        if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "discardableResult") && !discardable) {
            discardable = 1;
            sw_next(&p->lex);
        } else {
            if (isolated) sw_die(p->lex.line, "duplicate @MainActor");
            sw_expect_word(p, "MainActor");
            isolated = 1;
        }
        sw_access_modifier(p);
    }
    if (!isolated && !discardable) return 0;
    SwLexer look = p->lex;
    if (look.t.kind == SW_ID && (!strcmp(look.t.text, "static") || !strcmp(look.t.text, "mutating"))) sw_next(&look);
    if ((isolated && (g_cf.cli_flags & CLI_VERILOG)) || look.t.kind != SW_ID || strcmp(look.t.text, "func"))
        sw_die(p->lex.line, "%s requires a native protocol method", isolated ? "@MainActor" : "@discardableResult");
    return isolated;
}

static int sw_protocol_requirement_end(SwLexer look) {
    if (look.t.kind == SW_ID)
        return !strcmp(look.t.text, "func") || !strcmp(look.t.text, "var") || !strcmp(look.t.text, "init") ||
               !strcmp(look.t.text, "static") || !strcmp(look.t.text, "mutating") || !strcmp(look.t.text, "associatedtype");
    if (look.t.kind != SW_SYM) return look.t.kind == SW_EOF;
    if (strcmp(look.t.text, "@")) return !strcmp(look.t.text, ";") || !strcmp(look.t.text, "}");
    sw_next(&look);
    if (!strcmp(look.t.text, "discardableResult")) return 1;
    if (strcmp(look.t.text, "MainActor")) return 0;
    sw_next(&look);
    return look.t.kind == SW_ID || !strcmp(look.t.text, "@");
}

static void sw_skip_method_requirement(SwiftParser *p, int line) {
    if (p->lex.t.kind != SW_SYM || (strcmp(p->lex.t.text, "<") && strcmp(p->lex.t.text, "(")))
        sw_die(line, "expected protocol method signature");
    while (p->lex.t.kind != SW_EOF && !(p->lex.t.kind == SW_SYM &&
           (!strcmp(p->lex.t.text, "(") || !strcmp(p->lex.t.text, "}")))) sw_next(&p->lex);
    sw_skip_parameters(p);
    while (!sw_protocol_requirement_end(p->lex)) sw_next(&p->lex);
}

void sw_protocol_def(SwiftParser *p) {
    int line = p->lex.t.line;
    sw_next(&p->lex);                       /* protocol */
    if (p->lex.t.kind != SW_ID) sw_die(line, "expected a protocol name");
    char pname[48];
    cf_str_copy(pname, sizeof(pname), p->lex.t.text);
    SwProtocol *pr = sw_protocol_find(p, pname);
    if ((pr && !pr->unresolved_line) || sw_struct_find(p, pname) ||
        sw_enum_find(p, pname) || sw_class_find(p, pname) ||
        sw_actor_find(p, pname))
        sw_die(line, "duplicate type '%s'", pname);
    if (!pr) {
        pr = sw_new_protocol(p, pname, line);
    }
    int idx = (int)(pr - p->protocols);
    pr->unresolved_line = 0;
    pr->decl_line = line;
    sw_next(&p->lex);
    sw_reject_generic_suffix(p, "types", p->lex.t.line);
    pr->main_actor = p->main_actor_protocol;
    p->main_actor_protocol = 0;
    if (sw_accept_sym(p, ":")) {
        pr->class_only = p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "AnyObject");
        if (pr->class_only) sw_next(&p->lex);
        if (!pr->class_only || sw_accept_sym(p, ","))
            sw_parse_proto_list(p, pr->parents, &pr->nparents, "protocol", pname, line);
    }
    if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "where")) {
        sw_next(&p->lex);
        do {
            if (p->lex.t.kind != SW_ID || strlen(p->lex.t.text) >= 48)
                sw_die(line, "expected inherited associated type after where");
            SwLexer look = p->lex;
            sw_next(&look);
            if (look.t.kind == SW_SYM && !strcmp(look.t.text, ".")) {
                if (pr->nself_projections == SW_MAX_ASSOCS) sw_die(line, "too many Self constraints");
                int slot = pr->nself_projections++;
                strcpy(pr->self_projections[slot].base, p->lex.t.text);
                p->lex = look;
                sw_next(&p->lex);
                if (p->lex.t.kind != SW_ID || strlen(p->lex.t.text) >= 48)
                    sw_die(line, "expected projected associated type");
                strcpy(pr->self_projections[slot].member, p->lex.t.text);
                sw_next(&p->lex);
                sw_expect_sym(p, "==");
                sw_expect_word(p, "Self");
                continue;
            }
            if (pr->nbindings == SW_MAX_TYPEALIASES) sw_die(line, "too many protocol constraints");
            for (int j = 0; j < pr->nbindings; j++)
                if (!strcmp(pr->binding_names[j], p->lex.t.text))
                    sw_die(line, "duplicate associated type constraint");
            int k = pr->nbindings++;
            strcpy(pr->binding_names[k], p->lex.t.text);
            sw_next(&p->lex);
            if (sw_accept_sym(p, ":")) {
                if (p->lex.t.kind != SW_ID) sw_die(line, "expected protocol constraint");
                int pline = p->lex.t.line;
                SwProtocol *constraint = sw_protocol_requirement(p, p->lex.t.text, pline);
                if (!constraint) {
                    constraint = sw_new_protocol(p, p->lex.t.text, pline);
                    constraint->unresolved_line = pline;
                }
                sw_next(&p->lex);
                if (pr->nassocs == SW_MAX_ASSOCS) sw_die(line, "too many associated types");
                int slot = pr->nassocs++;
                strcpy(pr->assoc_names[slot], pr->binding_names[k]);
                sw_assoc_constraint(pr, slot, (int)(constraint - p->protocols), pline);
                pr->binding_types[k] = sw_type_intern(p, SW_T_ASSOC, idx, slot);
            } else {
                sw_expect_sym(p, "==");
                pr->binding_types[k] = sw_parse_type(p);
            }
        } while (sw_accept_sym(p, ","));
    }
    sw_expect_sym(p, "{");
    int saved_protocol_decl = p->protocol_decl;
    p->protocol_decl = idx;
    while (!(p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "}"))) {
        sw_access_modifier(p);
        int isolated = sw_protocol_method_attribute(p);
        int nonisolated = p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "nonisolated");
        if (nonisolated) {
            sw_next(&p->lex);
            if (isolated || p->lex.t.kind != SW_ID || strcmp(p->lex.t.text, "var"))
                sw_die(line, "expected nonisolated protocol property");
            if (!sw_protocol_find(p, "Sendable")) sw_new_protocol(p, "Sendable", line);
        }
        if (p->lex.t.kind == SW_EOF)
            sw_die(line, "unterminated protocol '%s'", pr->name);
        if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "associatedtype")) {
            int aline = p->lex.t.line;
            sw_next(&p->lex);
            if (p->lex.t.kind != SW_ID)
                sw_die(aline, "expected an associated type name");
            char aname[48];
            snprintf(aname, sizeof(aname), "%s", p->lex.t.text);
            sw_next(&p->lex);
            for (int i = 0; i < pr->nassocs; i++)
                if (!strcmp(pr->assoc_names[i], aname))
                    sw_die(aline, "duplicate associated type '%s'", aname);
            if (pr->nassocs == SW_MAX_ASSOCS)
                sw_die(aline, "too many associated types in protocol '%s'",
                       pr->name);
            int ai = pr->nassocs++;
            snprintf(pr->assoc_names[ai], sizeof(pr->assoc_names[ai]), "%s", aname);
            if (sw_accept_sym(p, ":")) do {
                if (p->lex.t.kind != SW_ID)
                    sw_die(p->lex.t.line,
                           "expected a protocol name in associatedtype constraint");
                if (sw_source_module(p->lex.t.text)) {
                    SwLexer look = p->lex;
                    sw_next(&look);
                    if (look.t.kind == SW_SYM && !strcmp(look.t.text, ".")) {
                        sw_next(&look);
                        if (look.t.kind != SW_ID) sw_die(look.line, "expected qualified protocol name");
                        p->lex = look;
                    }
                }
                char pn[48];
                int pline = p->lex.t.line;
                snprintf(pn, sizeof(pn), "%s", p->lex.t.text);
                sw_next(&p->lex);
                SwProtocol *apr = sw_protocol_requirement(p, pn, pline);
                if (!apr) {
                    apr = sw_new_protocol(p, pn, pline);
                    apr->unresolved_line = pline;
                }
                sw_assoc_constraint(pr, ai, (int)(apr - p->protocols), pline);
            } while (sw_accept_sym(p, "&"));
            if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "where")) {
                sw_next(&p->lex);
                sw_expect_word(p, aname);
                sw_expect_sym(p, ".");
                if (p->lex.t.kind != SW_ID || strlen(p->lex.t.text) >= 48)
                    sw_die(p->lex.t.line, "expected projected associated type");
                strcpy(pr->projections[ai].member, p->lex.t.text);
                sw_next(&p->lex);
                sw_expect_sym(p, "==");
                if (p->lex.t.kind == SW_ID && sw_named_type(p, p->lex.t.text) < 0) {
                    if (strlen(p->lex.t.text) >= 48) sw_die(p->lex.t.line, "associated type name too long");
                    strcpy(pr->projections[ai].target, p->lex.t.text);
                    sw_next(&p->lex);
                } else pr->projections[ai].type = sw_parse_type(p) + 1;
            }
            (void)sw_accept_sym(p, ";");
            continue;
        }
        if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "init")) {
            int iline = p->lex.t.line;
            sw_next(&p->lex);
            if (p->lex.t.kind == SW_SYM && (!strcmp(p->lex.t.text, "(") || !strcmp(p->lex.t.text, "?"))) {
                SwInitializer *req = sw_append_initializer(p, &pr->init_requirements);
                req->signature = (SwSave){p->lex.pos, p->lex.line, p->lex.t};
                (void)sw_accept_sym(p, "?");
                sw_skip_parameters(p);
                if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "throws")) {
                    sw_next(&p->lex);
                    if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "(")) sw_skip_parameters(p);
                }
                (void)sw_accept_sym(p, ";");
                continue;
            }
            if (p->lex.t.kind != SW_SYM || strcmp(p->lex.t.text, "<"))
                sw_die(iline, "expected initializer signature");
            if (pr->ngeneric_inits == SW_MAX_PROTO_METHODS)
                sw_die(iline, "too many generic initializer requirements");
            int slot = pr->ngeneric_inits++;
            pr->generic_init_site[slot] = (SwSave){p->lex.pos, p->lex.line, p->lex.t};
            sw_skip_method_requirement(p, iline);
            pr->generic_init_end[slot] = p->lex.pos;
            (void)sw_accept_sym(p, ";");
            continue;
        }
        if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "static")) {
            int line = p->lex.t.line;
            sw_next(&p->lex);
            int property = p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "var");
            if (property) sw_next(&p->lex);
            else sw_expect_word(p, "func");
            if (p->lex.t.kind != SW_ID) sw_die(line, "expected static requirement name");
            if (pr->nstatic_requirements == SW_MAX_PROTO_METHODS)
                sw_die(line, "too many static protocol requirements");
            int slot = pr->nstatic_requirements++;
            pr->static_main_actor[slot] = isolated || pr->main_actor;
            pr->static_requirements[slot] = (SwSave){p->lex.pos, p->lex.line, p->lex.t};
            /* Resolve generic bounds and forward references with the other
             * protocol signatures. No instance dispatch slot is needed. */
            sw_next(&p->lex);
            if (property) {
                sw_expect_sym(p, ":");
                while (p->lex.t.kind != SW_EOF && !(p->lex.t.kind == SW_SYM &&
                       (!strcmp(p->lex.t.text, "{") || !strcmp(p->lex.t.text, "}")))) sw_next(&p->lex);
                pr->static_end[slot] = p->lex.pos;
                sw_expect_sym(p, "{");
                sw_expect_word(p, "get");
                sw_expect_sym(p, "}");
                (void)sw_accept_sym(p, ";");
                continue;
            }
            sw_skip_method_requirement(p, line);
            pr->static_end[slot] = p->lex.pos;
            (void)sw_accept_sym(p, ";");
            continue;
        }
        int is_mutating = 0;
        if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "mutating")) {
            is_mutating = 1;
            sw_next(&p->lex);
            if (!(p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "func")))
                sw_die(p->lex.t.line, "expected 'func' after 'mutating' in protocol '%s'",
                       pr->name);
        }
        if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "func")) {
            int mline = p->lex.t.line;
            sw_next(&p->lex);
            if (p->lex.t.kind != SW_ID)
                sw_die(mline, "expected a protocol method name");
            char mname[48];
            snprintf(mname, sizeof(mname), "%s", p->lex.t.text);
            sw_next(&p->lex);
            sw_reserve_protocol_method(pr, mline);
            if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "<")) {
                if (isolated) sw_die(mline, "isolated generic protocol requirements are unsupported");
                int mi = pr->nmethods++;
                SwFunc *m = &pr->methods[mi];
                strcpy(m->name, mname);
                m->is_generic = 1;
                m->is_mutating = is_mutating;
                m->body_pos = p->lex.pos;
                m->body_line = p->lex.line;
                m->body_tok = p->lex.t;
                sw_skip_method_requirement(p, mline);
                pr->signature_end[mi] = p->lex.pos;
                (void)sw_accept_sym(p, ";");
                continue;
            }
            /* Resolve the signature after collecting types in later files.
             * The extension pass needs the full signature to match defaults. */
            int mi = pr->nmethods++;
            SwFunc *m = &pr->methods[mi];
            strcpy(m->name, mname);
            m->main_actor = isolated;
            m->is_mutating = is_mutating;
            m->body_pos = p->lex.pos;
            m->body_line = p->lex.line;
            m->body_tok = p->lex.t;
            sw_skip_parameters(p);
            if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "async")) sw_next(&p->lex);
            if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "throws")) {
                sw_next(&p->lex);
                if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "(")) sw_skip_parameters(p);
            }
            if (sw_accept_sym(p, "->"))
                while (!sw_protocol_requirement_end(p->lex)) sw_next(&p->lex);
            pr->signature_end[mi] = p->lex.pos;
            (void)sw_accept_sym(p, ";");
        } else if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "var")) {
            int pline = p->lex.t.line;
            sw_next(&p->lex);
            if (p->lex.t.kind != SW_ID)
                sw_die(pline, "expected a protocol property name");
            char propname[48];
            snprintf(propname, sizeof(propname), "%s", p->lex.t.text);
            sw_next(&p->lex);
            if (sw_protocol_prop_index(pr, propname) >= 0)
                sw_die(pline, "duplicate protocol property '%s'", propname);
            if (pr->nprops == SW_MAX_PROTO_PROPS)
                sw_die(pline, "too many properties in protocol '%s'", pr->name);
            sw_expect_sym(p, ":");
            SwProtoProp *prop = &pr->props[pr->nprops];
            int ptype = pr->nassocs || !strcmp(p->lex.t.text, "Self") ? sw_parse_type(p) :
                        sw_stored_type(p, &prop->deferred, propname);
            sw_expect_sym(p, "{");
            if (!(p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "get")))
                sw_die(pline, "protocol property '%s' requires { get } or { get set }",
                       propname);
            sw_next(&p->lex);
            int settable = 0;
            if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "set")) {
                settable = 1;
                sw_next(&p->lex);
            }
            sw_expect_sym(p, "}");
            pr->nprops++;
            snprintf(prop->name, sizeof(prop->name), "%s", propname);
            prop->type = ptype;
            if (nonisolated && settable) sw_die(pline, "nonisolated protocol property requires get only");
            prop->nonisolated = nonisolated;
            prop->is_settable = settable;
            (void)sw_accept_sym(p, ";");
        } else if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "let")) {
            sw_die(p->lex.t.line, "protocol properties require var");
        } else {
            sw_die(p->lex.t.line, "expected 'func' or 'var' in protocol '%s'", pr->name);
        }
    }
    p->protocol_decl = saved_protocol_decl;
    sw_expect_sym(p, "}");
    (void)sw_accept_sym(p, ";");
}



static int sw_constrained_extension(SwiftParser *p, int declare) {
    SwLexer look = p->lex;
    sw_next(&look);
    if (look.t.kind != SW_ID) return 0;
    int concrete = sw_concrete_receiver(look.t.text);
    sw_next(&look);
    if (look.t.kind != SW_ID || strcmp(look.t.text, "where")) return 0;
    if (!declare && concrete) {
        sw_next(&p->lex);
        sw_concrete_extension(p, 0);
        return 1;
    }
    if (declare) {
        if (p->extension_count == SW_MAX_FUNCS) sw_die(p->lex.line, "too many constrained extensions");
        p->extensions[p->extension_count++] = (SwSave){p->lex.pos, p->lex.line, p->lex.t};
    }
    sw_skip_definition(p);
    return 1;
}

/* A plain extension may appear before the type it extends.
 * Replay its declarations after collecting the top-level type names. */
static void sw_class_members(SwiftParser *p, SwClass *cd, int extension);
static void sw_declare_extension(SwiftParser *p, int index);

void sw_extension_def(SwiftParser *p) {
    if (p->plain_extension_count < SW_MAX_FUNCS && p->extension_main_actor[p->plain_extension_count]) {
        p->plain_extensions[p->plain_extension_count++] = (SwSave){p->lex.pos, p->lex.line, p->lex.t};
        sw_skip_definition(p);
        return;
    }
    if (sw_constrained_extension(p, 1)) return;
    /* A nested type may be needed for its owner's layout
     * during declaration collection, before deferred extensions run. */
    SwLexer saved = p->lex;
    sw_next(&p->lex);
    int enum_owner = p->lex.t.kind == SW_ID && sw_enum_find(p, p->lex.t.text);
    if (enum_owner || (p->lex.t.kind == SW_ID && sw_struct_find(p, p->lex.t.text))) {
        sw_next(&p->lex);
        if (sw_accept_sym(p, "{")) {
            sw_access_modifier(p);
            if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "final")) sw_next(&p->lex);
            if (p->lex.t.kind == SW_ID && (!strcmp(p->lex.t.text, "class") ||
                (enum_owner && (!strcmp(p->lex.t.text, "enum") || !strcmp(p->lex.t.text, "struct"))))) {
                p->lex = saved;
                sw_declare_extension(p, -1);
                return;
            }
        }
    }
    p->lex = saved;
    if (p->plain_extension_count == SW_MAX_FUNCS)
        sw_die(p->lex.line, "too many extensions");
    p->plain_extensions[p->plain_extension_count++] = (SwSave){p->lex.pos, p->lex.line, p->lex.t};
    sw_skip_definition(p);
}

static void sw_actor_members(SwiftParser *p, SwActor *ac, int line, int extension);

int sw_builtin_extension(SwiftParser *p, const char *name) {
    if (!strcmp(name, "String")) return SW_TYPE_STRING;
    if (p->imports_appkit) {
        if (!strcmp(name, "NSColor")) return sw_named_type(p, name);
        for (int i = 0; i < p->module_alias_count; i++)
            if (!strcmp(p->module_alias_names[i], name)) {
                int type = p->module_alias_types[i];
                if (type >= 0 && p->types[type].kind == SW_T_NS_COLOR) return type;
                break;
            }
    }
    if (p->imports_foundation && (!strcmp(name, "UUID") || !strcmp(name, "CodingUserInfoKey") ||
                                  !strcmp(name, "NSMutableAttributedString") || !strcmp(name, "URLSession")))
        return sw_named_type(p, name);
    return -1;
}

static void sw_builtin_members(SwiftParser *p, const char *owner_name, int owner_type, int declare) {
    SwTKind kind = p->types[owner_type].kind;
    int concrete = kind == SW_T_OPTIONAL || kind == SW_T_ARRAY || kind == SW_T_VALUE_ARRAY;
    sw_expect_sym(p, "{");
    while (!sw_accept_sym(p, "}")) {
        if (concrete && sw_accept_sym(p, "@")) sw_expect_word(p, "discardableResult");
        int file = p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "fileprivate")
                   ? sw_source_file(p->lex.t.line) : 0;
        int restricted = p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "private");
        if (restricted && !concrete && kind != SW_T_NS_COLOR)
            sw_die(p->lex.t.line, "private built-in extension members are unsupported");
        sw_access_modifier(p);
        if (!file && !concrete && sw_static_member(p, owner_type, owner_name, declare)) continue;
        int mutating = concrete && p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "mutating");
        if (mutating) sw_next(&p->lex);
        int getter = (concrete || kind == SW_T_NS_COLOR) && p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "var");
        if (getter || ((!file || concrete) && p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "func"))) {
            sw_next(&p->lex);
            SwToken method = p->lex.t;
            if (method.kind != SW_ID || strlen(method.text) >= 48)
                sw_die(method.line, "expected extension method name");
            sw_next(&p->lex);
            if (restricted) file = sw_source_file(method.line);
            if (declare) {
                int i = p->builtin_method_count;
                if (i == SW_MAX_METHODS || g_cf.core_count >= MAX_CORES)
                    sw_die(method.line, "too many built-in extension methods");
                p->builtin_signature_pos[i] = p->lex.pos;
                p->builtin_method_owner[i] = owner_type;
                p->builtin_method_file[i] = file;
                p->builtin_private[i] = restricted;
                SwFunc *m = &p->builtin_methods[p->builtin_method_count++];
                sw_store_callable(m, method.text, g_cf.core_count++, NULL, NULL, 0, 0, 0);
                m->is_mutating = mutating;
                m->is_getter = getter;
                if (getter) {
                    sw_expect_sym(p, ":");
                    m->ret_type = sw_parse_type(p);
                    m->has_result = 1;
                } else {
                    unsigned count;
                    m->flat_arity = sw_signature(p, m->pnames, m->ptypes, &count, &m->ret_type,
                                                 method.line, m, p->builtin_method_labels[i], 1);
                    m->nparams = (int)count;
                    m->has_result = p->sig_has_result;
                }
                for (int j = 0; j < i; j++) {
                    SwFunc *other = &p->builtin_methods[j];
                    if (p->builtin_method_owner[j] != owner_type || strcmp(other->name, m->name) ||
                        (file && p->builtin_method_file[j] && file != p->builtin_method_file[j])) continue;
                    int k = 0;
                    while (k < m->nparams && k < other->nparams && m->ptypes[k] == other->ptypes[k] &&
                           !strcmp(p->builtin_method_labels[i][k], p->builtin_method_labels[j][k])) k++;
                    if (getter || other->is_getter || (k == m->nparams && k == other->nparams))
                        sw_die(method.line, "duplicate extension method '%s'", method.text);
                }
                m->body_pos = p->lex.pos;
                m->body_line = p->lex.line;
                m->body_tok = p->lex.t;
                sw_skip_block(p);
            } else {
                int i = 0;
                while (i < p->builtin_method_count && (p->builtin_method_owner[i] != owner_type ||
                       p->builtin_signature_pos[i] != p->lex.pos)) i++;
                if (i == p->builtin_method_count) sw_die(method.line, "undeclared extension method");
                SwFunc *m = &p->builtin_methods[i];
                p->lex.pos = m->body_pos;
                p->lex.line = m->body_line;
                p->lex.t = m->body_tok;
                char scoped[64];
                snprintf(scoped, sizeof(scoped), "%s_%d", owner_name, i);
                int outer = p->type_scope;
                p->type_scope = owner_type;
                sw_emit_value_callable(p, scoped, owner_type, m, m->pnames, m->ptypes,
                                       m->nparams, method.line, -1);
                p->type_scope = outer;
            }
            (void)sw_accept_sym(p, ";");
            continue;
        }
        if (owner_type != SW_TYPE_STRING)
            sw_die(p->lex.t.line, "expected a static member in %s extension", owner_name);
        sw_expect_word(p, "var");
        SwToken name = p->lex.t;
        if (name.kind != SW_ID || strlen(name.text) >= 48)
            sw_die(name.line, "expected a String property name");
        sw_next(&p->lex);
        sw_expect_sym(p, ":");
        int type = sw_parse_type(p);
        int i = 0;
        for (; i < p->string_getter_count; i++) {
            int other = p->string_getter_file[i];
            if ((!file || !other || file == other) &&
                !strcmp(name.text, p->string_getters[i].name)) break;
        }
        if (declare) {
            if (i < p->string_getter_count || !strcmp(name.text, "isEmpty") ||
                !strcmp(name.text, "count") || !strcmp(name.text, "utf8"))
                sw_die(name.line, "duplicate String property '%s'", name.text);
            if (i == SW_MAX_METHODS || g_cf.core_count >= MAX_CORES)
                sw_die(name.line, "too many String properties");
            p->string_getter_file[i] = file;
            SwFunc *getter = &p->string_getters[p->string_getter_count++];
            sw_store_callable(getter, name.text, g_cf.core_count++, NULL, NULL, 0, type, 0);
            getter->is_getter = 1;
            sw_skip_block(p);
        } else {
            if (i == p->string_getter_count) sw_die(name.line, "undeclared String property");
            char owner[32];
            snprintf(owner, sizeof(owner), "String_%d", file);
            sw_emit_value_callable(p, owner, SW_TYPE_STRING, &p->string_getters[i],
                                   NULL, NULL, 0, name.line, -1);
        }
        (void)sw_accept_sym(p, ";");
    }
}

/* Keep the signature in source form until a concrete conformer supplies Self. */
static int sw_protocol_static_site(SwiftParser *p, SwProtocol *pr, int isolated, int declare) {
    if (p->lex.t.kind != SW_ID || strcmp(p->lex.t.text, "static")) return 0;
    sw_next(&p->lex);
    SwSave site = {p->lex.pos, p->lex.line, p->lex.t};
    if (site.t.kind != SW_ID || strcmp(site.t.text, "func"))
        sw_die(site.line, "expected static func in protocol extension");
    if (declare) {
        SwLexer look = p->lex;
        sw_next(&look);
        int i = p->protocol_static_count;
        if (i == SW_MAX_FUNCS) sw_die(site.line, "too many static protocol methods");
        if (look.t.kind != SW_ID || strlen(look.t.text) >= sizeof(p->protocol_statics[i].name))
            sw_die(site.line, "expected a static protocol method name");
        strcpy(p->protocol_statics[i].name, look.t.text);
        sw_next(&look);
        if (look.t.kind != SW_SYM || strcmp(look.t.text, "("))
            sw_die(site.line, "expected parameter list for static protocol method");
        p->protocol_statics[i].protocol = (int)(pr - p->protocols);
        p->protocol_statics[i].isolated = isolated || pr->main_actor;
        p->protocol_statics[i].site = site;
        p->protocol_static_count++;
    }
    sw_skip_definition(p);
    return 1;
}

SwFunc *sw_protocol_static(SwiftParser *p, int owner, const SwToken *member) {
    if (!sw_is_struct(p, owner) && !sw_is_enum(p, owner)) return NULL;
    int match = -1;
    for (int i = 0; i < p->protocol_static_count; i++) {
        if (strcmp(member->text, p->protocol_statics[i].name) ||
            !sw_type_conforms(p, owner, p->protocol_statics[i].protocol)) continue;
        if (match >= 0) sw_die(member->line, "ambiguous static protocol method '%s'", member->text);
        match = i;
    }
    if (match < 0) return NULL;
    SwLexer saved = p->lex;
    int outer = p->type_scope;
    SwSave site = p->protocol_statics[match].site;
    p->lex.pos = site.pos;
    p->lex.line = site.line;
    p->lex.t = site.t;
    p->type_scope = owner;
    unsigned index = p->func_count;
    sw_declare_function(p, sw_scope_name(p));
    sw_resolve_functions(p, index);
    p->funcs[index].main_actor = p->protocol_statics[match].isolated;
    p->pending_protocol_static[index] = 1;
    p->type_scope = outer;
    p->lex = saved;
    return &p->funcs[index];
}

int sw_emit_protocol_statics(SwiftParser *p) {
    int progress = 0;
    SwLexer saved = p->lex;
    int scope = p->type_scope, owner = p->static_owner, isolated = p->in_main_actor;
    for (unsigned i = 0; i < p->func_count; i++) {
        if (!p->pending_protocol_static[i]) continue;
        p->pending_protocol_static[i] = 0;
        progress = 1;
        SwFunc *f = &p->funcs[i];
        SwSave body = p->function_signatures[i];
        p->lex.pos = body.pos;
        p->lex.line = body.line;
        p->lex.t = body.t;
        p->type_scope = p->static_owner = p->function_scopes[i];
        p->in_main_actor = f->main_actor;
        char name[64];
        snprintf(name, sizeof(name), "sw_protocol_static_%u", f->core);
        sw_emit_free_function_body(p, f->name, name, f->core, f->pnames, f->ptypes,
                                   f->nparams, f->ret_type, f->flat_arity, f->inout_mask,
                                   f->has_result, body.line, NULL);
    }
    p->type_scope = scope;
    p->static_owner = owner;
    p->in_main_actor = isolated;
    p->lex = saved;
    return progress;
}

static int sw_protocol_getter_site(SwiftParser *p, SwProtocol *pr, int isolated, int declare) {
    if (p->lex.t.kind != SW_ID || strcmp(p->lex.t.text, "var")) return 0;
    sw_next(&p->lex);
    int line = p->lex.t.line;
    int pi = p->lex.t.kind == SW_ID ? sw_protocol_prop_index(pr, p->lex.t.text) : -1;
    if (pi < 0) {
        if (!declare || p->lex.t.kind != SW_ID || strlen(p->lex.t.text) >= sizeof(pr->props[0].name))
            sw_die(line, "invalid protocol extension property");
        if (pr->nprops == SW_MAX_PROTO_PROPS) sw_die(line, "too many protocol properties");
        pi = pr->nprops++;
        pr->props[pi] = (SwProtoProp){.extension_only = 1, .type = -1};
        strcpy(pr->props[pi].name, p->lex.t.text);
    }
    SwProtoProp *prop = &pr->props[pi];
    if (isolated && !pr->main_actor) sw_die(line, "isolated getter for nonisolated protocol");
    if (prop->nonisolated) sw_die(line, "nonisolated property requires an immutable stored witness");
    if (prop->is_settable) sw_die(line, "protocol property requires a setter");
    sw_next(&p->lex);
    sw_expect_sym(p, ":");
    int type = sw_parse_type(p);
    if (prop->extension_only && prop->type < 0) prop->type = type;
    if (type != prop->type) sw_die(line, "protocol getter type mismatch");
    if (declare) {
        if (prop->default_core) sw_die(line, "duplicate default getter for '%s'", prop->name);
        if (g_cf.core_count >= MAX_CORES) sw_die(line, "too many protocol getter cores");
        prop->default_core = g_cf.core_count++;
        sw_skip_block(p);
    } else {
        SwFunc getter;
        sw_store_callable(&getter, prop->name, prop->default_core, NULL, NULL, 0, prop->type, 0);
        getter.has_result = 1;
        sw_emit_default_callable(p, pr, &getter, NULL, NULL, 0, line);
    }
    (void)sw_accept_sym(p, ";");
    return 1;
}

static int sw_nonisolated_extension_method(SwiftParser *p, int isolated) {
    if (p->lex.t.kind != SW_ID || strcmp(p->lex.t.text, "nonisolated")) return 0;
    if (isolated) sw_die(p->lex.line, "nonisolated method cannot be @MainActor");
    sw_next(&p->lex);
    sw_access_modifier(p);
    if (p->lex.t.kind != SW_ID || strcmp(p->lex.t.text, "func"))
        sw_die(p->lex.line, "expected a nonisolated protocol extension method");
    return 1;
}

static int sw_default_signature(SwiftParser *p, SwProtocol *pr, SwFunc *req, char labels[][48],
                                char params[16][48], int types[16], unsigned *nparams,
                                int *ret_type, int line) {
    int outer = p->protocol_decl;
    p->protocol_decl = (int)(pr - p->protocols);
    int flat = sw_signature(p, params, types, nparams, ret_type, line, NULL, labels,
                            !req || !req->is_mutating);
    p->protocol_decl = outer;
    return flat;
}

static void sw_declare_extension(SwiftParser *p, int index) {
    int line = p->lex.t.line;
    sw_next(&p->lex);                       /* extension */
    if (p->lex.t.kind != SW_ID)
        sw_die(line, "expected a protocol name after 'extension'");
    char pname[48];
    cf_str_copy(pname, sizeof(pname), p->lex.t.text);
    sw_next(&p->lex);
    sw_reject_generic_suffix(p, "types", p->lex.t.line);
    if (index >= 0 && p->extension_main_actor[index]) {
        SwClass *owner = sw_class_find(p, pname);
        if (!owner || !owner->main_actor)
            sw_die(line, "@MainActor extension requires a main actor class '%s'", pname);
    }
    if (p->imports_foundation && !strcmp(pname, "NSAttributedString") && sw_accept_sym(p, ".")) {
        sw_expect_word(p, "Key");
        sw_builtin_members(p, "NSAttributedString.Key", sw_type_intern(p, SW_T_ATTRIBUTE_KEY, 0, 0), 1);
        return;
    }
    int builtin = sw_builtin_extension(p, pname);
    if (builtin >= 0) {
        sw_builtin_members(p, pname, builtin, 1);
        return;
    }
    SwEnum *en = sw_enum_find(p, pname);
    if (en) {
        if (sw_accept_sym(p, ":"))
            sw_parse_proto_list(p, en->protos, &en->nproto, "enum", en->name, line);
        sw_enum_members(p, en, line, 1);
        return;
    }
    SwStruct *sd = sw_struct_find(p, pname);
    if (sd) {
        int outer = p->type_scope;
        p->type_scope = sd->type_id;
        sw_expect_sym(p, "{");
        while (!sw_accept_sym(p, "}")) {
            sw_access_modifier(p);
            if (sw_nested_class(p, 1)) continue;
            if (sw_value_static(p, sd->type_id, sd->name, sd->main_actor, 1)) continue;
            SwLexer before_init = p->lex;
            if ((p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "init")) || sw_main_actor_init(p)) {
                p->lex = before_init;
                sw_declare_initializer(p, &sd->initializers, p->lex.t.line)->in_extension = 1;
                continue;
            }
            if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "var")) {
                sw_next(&p->lex);
                SwToken name = p->lex.t;
                if (name.kind != SW_ID || strlen(name.text) >= 48)
                    sw_die(name.line, "expected a struct property name");
                if (sw_struct_field_index(sd, name.text) >= 0 || sw_struct_method_index(sd, name.text) >= 0)
                    sw_die(name.line, "duplicate member '%s'", name.text);
                sw_next(&p->lex);
                sw_expect_sym(p, ":");
                int type = sw_parse_type(p);
                if (p->lex.t.kind != SW_SYM || strcmp(p->lex.t.text, "{"))
                    sw_die(name.line, "stored properties are not allowed in struct extensions");
                sw_declare_struct_getter(p, sd, name.text, type, (SwSave){0}, name.line);
                continue;
            }
            if (sw_declare_struct_method(p, sd)) continue;
            sw_die(p->lex.t.line, "expected a method in struct extension");
        }
        p->type_scope = outer;
        return;
    }
    SwActor *ac = sw_actor_find(p, pname);
    if (ac) {
        sw_actor_members(p, ac, line, 1);
        return;
    }
    SwClass *cd = sw_class_find(p, pname);
    if (cd && index >= 0) {
        if (sw_accept_sym(p, ":"))
            sw_parse_proto_list(p, cd->protos, &cd->nproto, "class", cd->name, line);
        p->extension_first_method[index] = cd->nmethods;
        sw_class_members(p, cd, 1);
        return;
    }
    SwProtocol *pr = sw_protocol_find(p, pname);
    if (!pr) {
        if (sw_class_find(p, pname))
            sw_die(line, "class extensions are unsupported");
        sw_die(line, "unknown protocol '%s' in extension", pname);
    }
    if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, ":"))
        sw_die(line, "protocol extension constraints are not in the S4d subset");
    if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "where"))
        sw_die(line, "protocol extension constraints are not in the S4d subset");
    sw_expect_sym(p, "{");
    while (!(p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "}"))) {
        sw_access_modifier(p);
        int isolated = sw_protocol_method_attribute(p);
        if (sw_protocol_static_site(p, pr, isolated, 1)) continue;
        if (sw_protocol_getter_site(p, pr, isolated, 1)) continue;
        int nonisolated = sw_nonisolated_extension_method(p, isolated);
        if (p->lex.t.kind == SW_EOF)
            sw_die(line, "unterminated extension of '%s'", pr->name);
        if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "mutating"))
            sw_die(p->lex.t.line, "mutating protocol extension methods are not in the S4d subset");
        if (!(p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "func")))
            sw_die(p->lex.t.line, "expected 'func' in protocol extension");
        int mline = p->lex.t.line;
        sw_next(&p->lex);
        if (p->lex.t.kind != SW_ID)
            sw_die(mline, "expected a protocol extension method name");
        char mname[48];
        cf_str_copy(mname, sizeof(mname), p->lex.t.text);
        sw_next(&p->lex);
        int mi = sw_protocol_method_index(pr, mname);
        SwFunc *req = mi >= 0 ? &pr->methods[mi] : NULL;

        if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "<")) {
            if (nonisolated) sw_die(mline, "unsupported nonisolated generic default");
            if (!req) sw_die(mline, "generic protocol extension methods require a requirement");
            if (!req->is_generic)
                sw_die(mline, "default method '%s.%s' does not match the requirement",
                       pr->name, mname);
            if (req->has_default) sw_die(mline, "duplicate default implementation of '%s.%s'", pr->name, mname);
            int gi = sw_parse_generic_protocol_default(p, pr, req, mname, mline);
            SwGeneric *dg = &p->generics[gi];
            SwSave body = {p->lex.pos, p->lex.line, p->lex.t};
            dg->body_pos = body.pos;
            dg->body_line = body.line;
            dg->body_tok = body.t;
            sw_skip_block(p);
            (void)sw_accept_sym(p, ";");
            continue;
        }
        char params[16][48];
        int ptypes[16];
        unsigned nparams = 0;
        int ret_type = 0;
        char labels[16][48] = {0};
        int flat = sw_default_signature(p, pr, req, labels, params, ptypes, &nparams, &ret_type, mline);
        mi = sw_labeled_method(pr->methods, pr->method_labels, pr->nmethods, mname, (int)nparams, labels);
        if (mi < 0) {
            sw_reserve_protocol_method(pr, mline);
            memcpy(pr->method_labels[pr->nmethods], labels, sizeof(labels));
            req = &pr->methods[pr->nmethods++];
            sw_store_callable(req, mname, 0, params, ptypes, nparams, ret_type, flat);
            req->extension_only = 1;
            req->main_actor = isolated;
            req->nonisolated = nonisolated;
        } else {
            if (nonisolated) sw_die(mline, "unsupported nonisolated protocol default");
            req = &pr->methods[mi];
        }
        if (req->is_generic)
            sw_die(mline, "default method '%s.%s' does not match the requirement", pr->name, mname);
        if (isolated && !pr->main_actor && !req->main_actor)
            sw_die(mline, "isolated default cannot satisfy a nonisolated protocol method");
        if (req->has_default) sw_die(mline, "duplicate default implementation of '%s.%s'", pr->name, mname);
        if ((int)nparams != req->nparams || ret_type != req->ret_type ||
            flat != req->flat_arity)
            sw_die(mline, "default method '%s.%s' does not match the requirement",
                   pr->name, mname);
        for (unsigned k = 0; k < nparams; k++)
            if (ptypes[k] != req->ptypes[k])
                sw_die(mline, "default method '%s.%s' does not match the requirement",
                       pr->name, mname);
        if (g_cf.core_count >= MAX_CORES)
            sw_die(mline, "too many functions for protocol default");
        req->core = g_cf.core_count++;
        req->has_default = 1;
        SwSave body = {p->lex.pos, p->lex.line, p->lex.t};
        req->body_pos = body.pos;
        req->body_line = body.line;
        req->body_tok = body.t;
        sw_skip_block(p);
        (void)sw_accept_sym(p, ";");
    }
    sw_expect_sym(p, "}");
    (void)sw_accept_sym(p, ";");
}



/* Protocol signatures can force layout of structs referring to an alias
 * in a later class extension. Collect simple, known targets first. */
static void sw_collect_class_aliases(SwiftParser *p) {
    SwLexer saved = p->lex;
    int scope = p->type_scope;
    for (int i = 0; i < p->plain_extension_count; i++) {
        SwSave ext = p->plain_extensions[i];
        SwLexer look = saved;
        look.pos = ext.pos;
        look.line = ext.line;
        look.t = ext.t;
        sw_next(&look);
        SwClass *cd = look.t.kind == SW_ID ? sw_class_find(p, look.t.text) : NULL;
        if (!cd) continue;
        sw_next(&look);
        if (look.t.kind != SW_SYM || strcmp(look.t.text, "{")) continue;
        p->type_scope = cd->type_id;
        int depth = 1;
        while (depth) {
            sw_next(&look);
            if (look.t.kind == SW_EOF) sw_die(ext.line, "unterminated class extension");
            if (look.t.kind == SW_SYM && !strcmp(look.t.text, "{")) depth++;
            if (look.t.kind == SW_SYM && !strcmp(look.t.text, "}")) depth--;
            if (depth != 1 || look.t.kind != SW_ID || strcmp(look.t.text, "typealias")) continue;
            SwLexer rhs = look;
            sw_next(&rhs);
            sw_next(&rhs);
            if (rhs.t.kind != SW_SYM || strcmp(rhs.t.text, "=")) continue;
            sw_next(&rhs);
            if (rhs.t.kind != SW_ID || sw_named_type(p, rhs.t.text) < 0) continue;
            sw_next(&rhs);
            if (rhs.t.kind == SW_SYM && strcmp(rhs.t.text, ";") && strcmp(rhs.t.text, "}") &&
                strcmp(rhs.t.text, "@")) continue;
            p->lex = look;
            sw_parse_typealias(p, &cd->naliases, cd->alias_names, cd->alias_types, SW_MAX_TYPEALIASES);
            cd->alias_pos[cd->naliases - 1] = look.pos;
        }
    }
    p->type_scope = scope;
    p->lex = saved;
}

void sw_collect_extensions(SwiftParser *p) {
    sw_collect_class_aliases(p);
    SwLexer saved = p->lex;
    int outer = p->protocol_decl;
    for (int i = 0; i < p->protocol_count; i++) {
        SwProtocol *pr = &p->protocols[i];
        p->protocol_decl = i;
        for (int j = 0; j < pr->ngeneric_inits; j++) {
            SwSave site = pr->generic_init_site[j];
            p->lex.pos = site.pos;
            p->lex.line = site.line;
            p->lex.t = site.t;
            SwFunc req;
            sw_declare_generic_protocol_requirement(p, pr, &req, "init", -1, 0, site.line);
            if (p->generics[req.gen_index].has_result || p->lex.pos != pr->generic_init_end[j])
                sw_die(site.line, "invalid generic initializer requirement");
            SwGeneric *current = &p->generics[req.gen_index];
            for (int k = 0; k < j; k++) {
                SwGeneric *prior = &p->generics[pr->generic_init[k]];
                if (prior->nparams == current->nparams && prior->ntypes == current->ntypes &&
                    !memcmp(prior->param_labels, current->param_labels, sizeof(current->param_labels)) &&
                    !memcmp(prior->ptypes, current->ptypes, current->nparams * sizeof(int)))
                    sw_die(site.line, "duplicate generic initializer requirement");
            }
            pr->generic_init[j] = req.gen_index;
        }
        for (SwInitializer *req = pr->init_requirements; req; req = req->next)
            sw_resolve_initializer(p, pr->type_id, req);
        for (int j = 0; j < pr->nstatic_requirements; j++) {
            SwSave site = pr->static_requirements[j];
            p->lex.pos = site.pos;
            p->lex.line = site.line;
            p->lex.t = site.t;
            sw_next(&p->lex);
            if (sw_accept_sym(p, ":")) {
                pr->static_property[j] = sw_parse_type(p) + 1;
                if (p->lex.pos != pr->static_end[j]) sw_die(site.line, "invalid static property type");
                continue;
            }
            SwFunc req;
            sw_declare_generic_protocol_requirement(p, pr, &req, site.t.text, -1, 0, site.line);
            if (p->lex.pos != pr->static_end[j]) sw_die(site.line, "invalid static requirement");
            pr->static_generic[j] = req.gen_index;
        }
        for (int j = 0; j < pr->nmethods; j++) {
            if (!pr->signature_end[j]) continue;
            SwFunc *m = &pr->methods[j];
            p->lex.pos = m->body_pos;
            p->lex.line = m->body_line;
            p->lex.t = m->body_tok;
            if (m->is_generic) {
                char name[sizeof(m->name)];
                strcpy(name, m->name);
                sw_declare_generic_protocol_requirement(p, pr, m, name, j, m->is_mutating, m->body_line);
                if (sw_methods_find(pr->methods, j, name, m->nparams) >= 0)
                    sw_die(m->body_line, "duplicate protocol method '%s'", name);
                if (p->lex.pos != pr->signature_end[j]) sw_die(p->lex.line, "invalid generic requirement");
                continue;
            }
            unsigned nparams;
            int allowed = p->inout_allowed;
            p->inout_allowed = m->is_mutating ? 0 : 2;
            m->flat_arity = sw_signature(p, m->pnames, m->ptypes, &nparams, &m->ret_type,
                                         m->body_line, NULL, pr->method_labels[j], !m->is_mutating);
            p->inout_allowed = allowed;
            m->inout_mask = p->sig_inout_mask;
            m->error_type = p->sig_error_type;
            m->escaping_mask = p->sig_escaping_mask;
            if (sw_labeled_method(pr->methods, pr->method_labels, j, m->name, (int)nparams, pr->method_labels[j]) >= 0)
                sw_die(m->body_line, "duplicate protocol method '%s'", m->name);
            if (p->lex.pos != pr->signature_end[j]) sw_die(p->lex.line, "invalid protocol requirement");
            m->nparams = (int)nparams;
            m->has_result = p->sig_has_result;
        }
    }
    p->protocol_decl = outer;
    for (int i = 0; i < p->plain_extension_count; i++) {
        SwSave ext = p->plain_extensions[i];
        p->lex.pos = ext.pos;
        p->lex.line = ext.line;
        p->lex.t = ext.t;
        sw_declare_extension(p, i);
    }
    p->lex = saved;
}

/* Return 2 for optional storage so a mutable class field gets its
 * implicit nil default even before the element type is available. */
static int sw_defer_reference_field(SwiftParser *p, SwSave *site, const SwSave *class_annotation) {
    int actor = !class_annotation;
    SwLexer look = p->lex;
    int tuple = !strcmp(look.t.text, "(");
    if (!tuple && strcmp(look.t.text, "[")) return 0;
    int depth = 1;
    sw_next(&look);
    while (depth) {
        if (look.t.kind == SW_EOF) sw_die(look.line, "unterminated field type");
        if (look.t.kind == SW_SYM && !strcmp(look.t.text, tuple ? "(" : "[")) depth++;
        if (look.t.kind == SW_SYM && !strcmp(look.t.text, tuple ? ")" : "]")) depth--;
        sw_next(&look);
    }
    if (look.t.kind == SW_SYM && !strcmp(look.t.text, "?")) {
        sw_next(&look);
        if (look.t.kind == SW_SYM && strcmp(look.t.text, ";") && strcmp(look.t.text, "}")) return 0;
        *site = actor ? (SwSave){p->lex.pos, p->lex.line, p->lex.t} : *class_annotation;
        p->lex = look;
        return 2;
    }
    if (tuple) return 0;
    if (class_annotation && (look.t.kind == SW_ID || (look.t.kind == SW_SYM &&
        (!strcmp(look.t.text, ";") || !strcmp(look.t.text, "{") || !strcmp(look.t.text, "}"))))) {
        *site = *class_annotation;
        p->lex = look;
        return 1;
    }
    if (look.t.kind != SW_SYM || strcmp(look.t.text, "=")) return 0;
    sw_next(&look);
    if (look.t.kind != SW_SYM || strcmp(look.t.text, "[")) return 0;
    sw_next(&look);
    if (look.t.kind == SW_SYM && !strcmp(look.t.text, ":")) sw_next(&look);
    if (look.t.kind != SW_SYM || strcmp(look.t.text, "]")) return 0;
    *site = (SwSave){p->lex.pos, p->lex.line, p->lex.t};
    p->lex = look;
    sw_next(&p->lex);
    return 1;
}

static void sw_actor_shared_storage(SwiftParser *p, SwActor *ac, int fi) {
    char name[64];
    snprintf(name, sizeof(name), "__swift_actor_shared_%d_%d", ac->type_id, fi);
    ac->shared_off[fi] = sw_global_alloc(p, name, 8 * SW_MAX_ACTOR_INSTANCES, 8, (CType){.base = TY_I64});
    ac->nonisolated[fi] = 1;
}

static void sw_check_actor_optional(SwiftParser *p, int type, int line) {
    int leaf = sw_optional_aggregate_leaf(p, type);
    if (leaf >= 0 && (!sw_is_string(p, leaf) || (g_cf.cli_flags & CLI_VERILOG)))
        sw_die(line, "optional aggregate actor fields require native strings");
}

static void sw_resolve_saved_fields(SwiftParser *p, int owner, SwField *fields, SwSave *sites, int n) {
    p->type_scope = owner;
    for (int i = 0; i < n; i++) {
        if (!sites[i].line) continue;
        p->lex.pos = sites[i].pos;
        p->lex.line = sites[i].line;
        p->lex.t = sites[i].t;
        if (sw_is_class(p, owner) && sw_accept_sym(p, ":")) {
            fields[i].type = sw_parse_type(p);
            if (sw_accept_sym(p, "=")) {
                if (sw_is_optional(p, fields[i].type) && p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "nil"))
                    continue;
                if (p->lex.t.kind == SW_ID || sw_is_struct(p, fields[i].type)) {
                    if (g_cf.core_count >= MAX_CORES) sw_die(sites[i].line, "too many field initializers");
                    p->classes[p->types[owner].ref].field_core[i] = g_cf.core_count++;
                    continue;
                }
                sw_expect_sym(p, ".");
                SwToken member = p->lex.t;
                if (member.kind != SW_ID) sw_die(member.line, "expected enum case");
                sw_resolve_enum_default(p, fields[i].type, &member);
                SwClass *cd = &p->classes[p->types[owner].ref];
                cd->defaults[i] = member.value;
            }
            continue;
        }
        if (sw_is_class(p, owner) && p->lex.t.kind == SW_ID) {
            SwClass *cd = &p->classes[p->types[owner].ref];
            SwLexer look = p->lex;
            sw_next(&look);
            int type = look.t.kind == SW_SYM && !strcmp(look.t.text, "<")
                ? sw_parse_type(p) : sw_named_type(p, p->lex.t.text);
            if (type >= 0 && look.t.kind == SW_SYM && !strcmp(look.t.text, ".")) {
                sw_next(&look);
                SwToken member = look.t;
                sw_next(&look);
                if (look.t.kind == SW_SYM && !strcmp(look.t.text, "(")) {
                    SwStaticLet factory = {.owner = type, .type = -1, .literal = member, .factory = 1};
                    cf_str_copy(factory.inferred_member, sizeof(factory.inferred_member), member.text);
                    fields[i].type = sw_static_type(p, &factory);
                } else {
                    SwStaticLet *item = sw_static_let(p, type, member.text);
                    if (!item || item->type < 0)
                        sw_die(sites[i].line, "cannot infer field type from '%s.%s'", p->lex.t.text, member.text);
                    fields[i].type = item->type;
                }
                if (g_cf.core_count >= MAX_CORES) sw_die(sites[i].line, "too many field initializers");
                cd->field_core[i] = g_cf.core_count++;
                continue;
            }
            if (!sw_is_actor(p, type) && !sw_is_class(p, type) && !sw_is_struct(p, type))
                sw_die(sites[i].line, "expected a class, actor or struct constructor '%s'", p->lex.t.text);
            if (fields[i].type >= 0 && fields[i].type != type)
                sw_die(sites[i].line, "class field initializer type mismatch");
            fields[i].type = type;
            if (sw_is_actor(p, type)) {
                if (!fields[i].is_let) sw_die(sites[i].line, "child actor handles require let");
                /* Child actor handles are allocated separately, without replay. */
                sw_next(&p->lex);
                sw_expect_sym(p, "(");
                sw_expect_sym(p, ")");
            } else {
                if (g_cf.core_count >= MAX_CORES) sw_die(sites[i].line, "too many field initializers");
                cd->field_core[i] = g_cf.core_count++;
            }
            continue;
        }
        if (p->lex.t.kind == SW_ID && sw_is_actor(p, owner)) {
            SwActor *ac = &p->actors[p->types[owner].ref];
            int type = sw_named_type(p, p->lex.t.text);
            if (ac->nonisolated[i] && !ac->has_default[i]) {
                if (!sw_is_actor(p, type)) sw_die(sites[i].line, "expected a nonisolated actor handle");
            } else if (ac->nonisolated[i]) {
                SwProtocol *sendable = sw_protocol_find(p, "Sendable");
                if (!sw_is_class(p, type) || !sendable ||
                    !sw_type_conforms(p, type, (int)(sendable - p->protocols)))
                    sw_die(sites[i].line, "nonisolated let requires a Sendable class constructor");
            } else if (sw_is_actor(p, type)) {
                if (!fields[i].is_let) sw_die(sites[i].line, "child actor handles require let");
                sw_actor_shared_storage(p, ac, i);
                ac->child_line[i] = sites[i].line;
            } else if (!sw_is_struct(p, type) && !sw_is_class(p, type)) {
                sw_die(sites[i].line, "expected a child actor, class or struct type '%s'", p->lex.t.text);
            }
            fields[i].type = type;
            continue;
        }
        int annotated = sw_accept_sym(p, ":");
        int type = sw_parse_type(p);
        if (sw_is_optional(p, type)) {
            sw_check_actor_optional(p, type, sites[i].line);
            if (sw_type_nvals(p, type) > SW_MAX_WIRES)
                sw_die(sites[i].line, "actor field exceeds the wire limit");
            fields[i].type = type;
            if (fields[i].is_let) {
                SwActor *ac = &p->actors[p->types[owner].ref];
                ac->has_default[i] = 0;
                if (!ac->has_init) sw_die(sites[i].line, "actor '%s' requires an explicit init", ac->name);
            }
            continue;
        }
        sw_expect_sym(p, "=");
        if (annotated) {
            SwActor *ac = &p->actors[p->types[owner].ref];
            sw_expect_sym(p, ".");
            sw_resolve_enum_default(p, type, &p->lex.t);
            fields[i].type = type;
            ac->defaults[i] = p->lex.t.value;
            continue;
        }
        sw_expect_sym(p, "[");
        int dict = sw_accept_sym(p, ":");
        sw_expect_sym(p, "]");
        if (p->types[type].kind != (dict ? SW_T_DICT : SW_T_VALUE_ARRAY))
            sw_die(sites[i].line, "collection field initializer type mismatch");
        fields[i].type = type;
    }
}

static void sw_resolve_actor_init(SwiftParser *p, SwActor *ac);

void sw_resolve_reference_fields(SwiftParser *p) {
    SwLexer saved = p->lex;
    int outer = p->type_scope;
    for (int i = 0; i < p->class_count; i++) {
        SwClass *cd = &p->classes[i];
        sw_resolve_saved_fields(p, cd->type_id, cd->fields, cd->deferred_fields, cd->nfields);
        /* Reserve the NSObject header or URLProtocol native receiver. */
        cd->total_nvals = cd->nsobject || cd->url_protocol || cd->view_dealloc;
        if (cd->nsobject || cd->url_protocol || cd->view_dealloc) {
            char slot[48];
            snprintf(slot, sizeof(slot), "__cf_sw_objc_class_%d", cd->type_id);
            cd->objc_class_off = sw_global_alloc(p, slot, cd->url_protocol || cd->view_dealloc ? 16 : 8, 8, (CType){.base = TY_I64});
        }
        for (int j = 0; j < cd->nfields; j++) {
            if (cd->lazy_field[j] && (!sw_is_class(p, cd->fields[j].type) || !cd->field_core[j]))
                sw_die(cd->deferred_fields[j].t.line, "lazy field requires a nonoptional class initializer");
            if (cd->fields[j].nonisolated) {
                SwProtocol *sendable = sw_protocol_find(p, "Sendable");
                if (!sendable || !sw_type_conforms(p, cd->fields[j].type, (int)(sendable - p->protocols)))
                    sw_die(cd->deferred_fields[j].t.line, "nonisolated field '%s' must be Sendable", cd->fields[j].name);
            }
            if (cd->fields[j].is_weak || cd->fields[j].unsafe_unowned) {
                int type = cd->fields[j].type;
                int inner = sw_is_optional(p, type) ? p->types[type].inner : -1;
                if (!sw_is_class(p, inner) || p->classes[p->types[inner].ref].nsobject || p->classes[p->types[inner].ref].view_dealloc ||
                    p->classes[p->types[inner].ref].url_protocol)
                    sw_die(cd->deferred_fields[j].t.line, "%s requires an optional native Swift class",
                           cd->fields[j].unsafe_unowned ? "unowned(unsafe)" : "weak");
            }
            int width = sw_type_nvals(p, cd->fields[j].type);
            if (width > SW_MAX_WIRES - cd->total_nvals)
                sw_die(cd->deferred_fields[j].t.line, "class '%s' exceeds the flattened field limit", cd->name);
            cd->field_off[j] = cd->total_nvals;
            cd->total_nvals += width;
        }
    }
    /* Propagate destruction through chains of owners in any source order. */
    int changed = p->has_deinit;
    while (changed) {
        changed = 0;
        for (int i = 0; i < p->class_count; i++) {
            SwClass *cd = &p->classes[i];
            if (cd->deinit.name[0]) continue;
            int managed = cd->swift_parent || cd->has_children || cd->nsobject || cd->url_protocol || cd->view_dealloc || p->track_uniqueness;
            for (int j = 0; !managed && j < cd->nfields; j++)
                managed = sw_managed_type(p, cd->fields[j].type);
            if (!managed) continue;
            if (g_cf.core_count >= MAX_CORES) sw_die(saved.line, "too many class methods");
            sw_store_callable(&cd->deinit, "deinit", g_cf.core_count++, NULL, NULL, 0, SW_TYPE_VOID, 0);
            cd->implicit_deinit = changed = 1;
        }
    }
    for (int i = 0; i < p->actor_count; i++) {
        SwActor *ac = &p->actors[i];
        sw_resolve_actor_init(p, ac);
        sw_resolve_saved_fields(p, ac->type_id, ac->fields, ac->deferred_fields, ac->nfields);
    }
    p->type_scope = outer;
    p->lex = saved;
}

int sw_native_singleton_type(SwiftParser *p) {
    if (p->lex.t.kind != SW_ID) return -1;
    if (p->imports_appkit && !(g_cf.cli_flags & CLI_VERILOG) &&
        (!strcmp(p->lex.t.text, "NSApplication") || !strcmp(p->lex.t.text, "NSApp")) &&
        !sw_find_var(p, p->lex.t.text)) {
        int global = !strcmp(p->lex.t.text, "NSApp");
        sw_next(&p->lex);
        if (!global) {
            sw_expect_sym(p, ".");
            sw_expect_word(p, "shared");
        }
        return sw_named_type(p, "NSApplication");
    }
    int center = p->imports_notifications && !strcmp(p->lex.t.text, "UNUserNotificationCenter");
    int manager = p->imports_foundation && !strcmp(p->lex.t.text, "FileManager");
    int session = p->imports_foundation && !strcmp(p->lex.t.text, "URLSession");
    if (session) {
        SwLexer look = p->lex;
        sw_next(&look);
        if (look.t.kind != SW_SYM || strcmp(look.t.text, ".")) return -1;
        sw_next(&look);
        if (look.t.kind != SW_ID || strcmp(look.t.text, "shared")) return -1;
    }
    if (!manager && !session && !center && !(p->imports_foundation && !strcmp(p->lex.t.text, "UserDefaults"))) return -1;
    if (!cf_target_darwin() || (g_cf.cli_flags & CLI_VERILOG))
        sw_die(p->lex.line, "system singleton requires native macOS");
    int type = sw_named_type(p, p->lex.t.text);
    sw_next(&p->lex);
    sw_expect_sym(p, ".");
    sw_expect_word(p, manager ? "default" : session ? "shared" : center ? "current" : "standard");
    if (center) {
        sw_expect_sym(p, "(");
        sw_expect_sym(p, ")");
    }
    return type;
}

/* Parse the same restricted initializers in declaration and body scans.
 * NSLock is constructed for each allocation, never shared by the class. */
static int sw_reference_field_type(SwiftParser *p, SwClass *cd, SwActor *ac, int fi, int line, int is_let) {
    int type = -1;
    SwSave annotation = {p->lex.pos, p->lex.line, p->lex.t};
    if (sw_accept_sym(p, ":")) {
        if (cd && fi < SW_MAX_CLASS_FIELDS && p->collecting_declarations && p->lex.t.kind == SW_ID &&
            sw_named_type(p, p->lex.t.text) < 0 && strcmp(p->lex.t.text, "any")) {
            SwLexer look = p->lex;
            sw_next(&look);
            while (look.t.kind == SW_SYM && !strcmp(look.t.text, ".")) {
                sw_next(&look);
                if (look.t.kind != SW_ID) sw_die(line, "expected nested field type");
                sw_next(&look);
            }
            if (look.t.kind == SW_SYM && !strcmp(look.t.text, "<") && !sw_after_type_arguments(&look))
                sw_die(line, "unterminated generic field type");
            if (look.t.kind == SW_SYM && (!strcmp(look.t.text, "?") || !strcmp(look.t.text, "!") ||
                                         !strcmp(look.t.text, "??"))) {
                sw_next(&look);
                if (look.t.kind == SW_SYM && !strcmp(look.t.text, "=")) {
                    SwLexer value = look;
                    sw_next(&value);
                    if (value.t.kind == SW_ID && !strcmp(value.t.text, "nil")) {
                        look = value;
                        sw_next(&look);
                        sw_default_field(cd, fi);
                    }
                }
                if (!is_let && (look.t.kind != SW_SYM || strcmp(look.t.text, "{")))
                    sw_default_field(cd, fi);
            } else if (look.t.kind == SW_SYM && !strcmp(look.t.text, "=")) {
                SwLexer init = look;
                sw_next(&init);
                int qualified = init.t.kind == SW_ID;
                if (qualified) sw_next(&init);
                if (init.t.kind == SW_SYM && !strcmp(init.t.text, ".")) {
                    sw_next(&init);
                    if (init.t.kind != SW_ID) sw_die(line, "expected static member or enum case");
                    sw_next(&init);
                    if (qualified && init.t.kind == SW_SYM && !strcmp(init.t.text, "(")) {
                        p->lex = init;
                        sw_skip_parameters(p);
                        init = p->lex;
                    }
                    look = init;
                    sw_default_field(cd, fi);
                }
            }
            if (look.t.kind == SW_ID || (look.t.kind == SW_SYM &&
                (!strcmp(look.t.text, ";") || !strcmp(look.t.text, "@") ||
                 !strcmp(look.t.text, "{") || !strcmp(look.t.text, "}")))) {
                cd->deferred_fields[fi] = annotation;
                p->lex = look;
                return SW_TYPE_INVALID;
            }
        }
        if (ac && p->lex.t.kind == SW_ID) {
            SwLexer look = p->lex;
            sw_next(&look);
            if (look.t.kind == SW_SYM && !strcmp(look.t.text, "?")) {
                sw_next(&look);
                if (look.t.kind != SW_SYM || !strcmp(look.t.text, ";") || !strcmp(look.t.text, "@") || !strcmp(look.t.text, "}")) {
                    ac->deferred_fields[fi] = annotation;
                    ac->has_default[fi] = 1;
                    p->lex = look;
                    return SW_TYPE_INVALID;
                }
            } else if (look.t.kind == SW_SYM && !strcmp(look.t.text, "=")) {
                sw_next(&look);
                if (look.t.kind == SW_SYM && !strcmp(look.t.text, ".")) {
                    sw_next(&look);
                    if (look.t.kind != SW_ID) sw_die(line, "expected enum case");
                    ac->deferred_fields[fi] = annotation;
                    ac->has_default[fi] = 1;
                    p->lex = look;
                    sw_next(&p->lex);
                    return SW_TYPE_INVALID;
                }
            }
        }
        int deferred = 0;
        if ((ac || (cd && fi < SW_MAX_CLASS_FIELDS)) && p->lex.t.kind == SW_SYM)
            deferred = sw_defer_reference_field(p, ac ? &ac->deferred_fields[fi] : &cd->deferred_fields[fi], ac ? NULL : &annotation);
        if (deferred) {
            if (ac) ac->has_default[fi] = 1;
            else if (strcmp(cd->deferred_fields[fi].t.text, ":") || (deferred == 2 && !is_let))
                sw_default_field(cd, fi);
            return SW_TYPE_INVALID;
        }
        type = sw_parse_type(p);
    }
    if (!sw_accept_sym(p, "=")) {
        if (type < 0) sw_die(line, "expected a field type or initializer");
        return type;
    }
    if (cd && fi == SW_MAX_CLASS_FIELDS) sw_die(line, "too many fields in class '%s'", cd->name);
    if (!ac && type < 0 && p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "[")) {
        /* Distinguish a literal of constructed values from [Element](). */
        SwLexer first = p->lex;
        sw_next(&first);
        if (cd && first.t.kind == SW_ID) {
            SwToken name = first.t;
            sw_next(&first);
            if (first.t.kind == SW_SYM && !strcmp(first.t.text, "(")) {
                int elem = sw_named_type(p, name.text);
                if (elem < 0) sw_die(line, "unknown array element constructor '%s'", name.text);
                int array = sw_array_type(p, elem, line);
                if (g_cf.core_count >= MAX_CORES) sw_die(line, "too many field initializers");
                cd->field_core[fi] = g_cf.core_count++;
                sw_collection_expression(p, line);
                sw_default_field(cd, fi);
                return array;
            }
        }
        int collection = sw_parse_type(p);
        SwLexer look = p->lex;
        sw_next(&look);
        if (cd && look.t.kind == SW_ID && !strcmp(look.t.text, "repeating")) {
            if (g_cf.core_count >= MAX_CORES) sw_die(line, "too many field initializers");
            cd->field_core[fi] = g_cf.core_count++;
            sw_skip_parameters(p);
        } else {
            sw_expect_sym(p, "(");
            sw_expect_sym(p, ")");
        }
        if (cd) sw_default_field(cd, fi);
        return collection;
    }
    if (!ac && sw_is_option_set(p, type) && sw_accept_sym(p, "[")) {
        sw_expect_sym(p, "]");
        if (cd) sw_default_field(cd, fi);
        return type;
    }
    if (!ac && sw_is_struct(p, type) && !strcmp(p->lex.t.text, ".")) {
        SwLexer look = p->lex;
        sw_next(&look);
        SwStaticLet *item = sw_static_let(p, type, look.t.text);
        if (item && item->type == type && item->literal.kind == SW_INT && sw_type_nvals(p, type) == 1) {
            if (cd) {
                cd->defaults[fi] = item->literal.value;
                sw_default_field(cd, fi);
            }
            p->lex = look;
            sw_next(&p->lex);
            return type;
        }
    }
    if (cd && sw_is_struct(p, type) && p->structs[p->types[type].ref].is_tuple &&
        p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "(")) {
        if (g_cf.core_count >= MAX_CORES) sw_die(line, "too many field initializers");
        cd->field_core[fi] = g_cf.core_count++;
        sw_default_field(cd, fi);
        sw_skip_parameters(p);
        return type;
    }
    if (cd && type >= 0 && p->types[type].kind == SW_T_SET && p->lex.t.kind == SW_ID &&
        !strcmp(p->lex.t.text, "Set")) {
        sw_next(&p->lex);
        sw_skip_parameters(p);
        if (g_cf.core_count >= MAX_CORES) sw_die(line, "too many field initializers");
        cd->field_core[fi] = g_cf.core_count++;
        sw_default_field(cd, fi);
        return type;
    }
    if (cd && type >= 0 && (p->types[type].kind == SW_T_CALLBACK || p->types[type].kind == SW_T_MAIN_CALLBACK) &&
        p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "{")) {
        if (g_cf.core_count >= MAX_CORES) sw_die(line, "too many field initializers");
        cd->field_core[fi] = g_cf.core_count++;
        sw_default_field(cd, fi);
        sw_skip_block(p);
        return type;
    }
    if (cd && type >= 0 && (p->types[type].kind == SW_T_VALUE_ARRAY ||
                            p->types[type].kind == SW_T_SET || p->types[type].kind == SW_T_DICT) &&
        p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "[")) {
        if (sw_collection_expression(p, line)) {
            if (g_cf.core_count >= MAX_CORES) sw_die(line, "too many field initializers");
            cd->field_core[fi] = g_cf.core_count++;
            sw_default_field(cd, fi);
            return type;
        }
    }
    if (type >= 0 && (p->types[type].kind == SW_T_VALUE_ARRAY ||
                      p->types[type].kind == SW_T_SET) && sw_accept_sym(p, "[")) {
        sw_expect_sym(p, "]");
        if (ac) ac->has_default[fi] = 1;
        if (cd) sw_default_field(cd, fi);
        return type;
    }
    if (type >= 0 && p->types[type].kind == SW_T_DICT && sw_accept_sym(p, "[")) {
        sw_expect_sym(p, ":");
        sw_expect_sym(p, "]");
        if (cd) sw_default_field(cd, fi);
        if (ac) ac->has_default[fi] = 1;
        return type;
    }
    if (!ac && sw_geometry_type(p, type) && sw_accept_sym(p, ".")) {
        sw_expect_word(p, "zero");
        if (cd) sw_default_field(cd, fi);
        return type;
    }
    if (!ac && p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "nil")) {
        if (!sw_is_optional(p, type)) sw_die(line, "nil requires an optional field type");
        sw_next(&p->lex);
        if (cd) sw_default_field(cd, fi);
        return type;
    }
    int singleton = ac ? -1 : sw_native_singleton_type(p);
    if (singleton >= 0) {
        if (type >= 0 && type != singleton) sw_die(line, "class field initializer type mismatch");
        if (cd) sw_default_field(cd, fi);
        return singleton;
    }
    int inferred;
    int64_t value = 0;
    int negative = sw_accept_sym(p, "-");
    sw_contextual_number(&p->lex.t, type);
    if (negative) sw_negative_literal(p, type);
    if (cd && type == SW_TYPE_FLOAT && (p->lex.t.kind == SW_INT || p->lex.t.kind == SW_DOUBLE)) {
        /* Replay with the field's context to apply Float rounding. */
        if (g_cf.core_count >= MAX_CORES) sw_die(line, "too many field initializers");
        cd->field_core[fi] = g_cf.core_count++;
        sw_default_field(cd, fi);
        sw_next(&p->lex);
        return type;
    }
    if (cd && p->imports_foundation && p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "UUID")) {
        /* Reserve a per-instance expression body. Infer the type here and
         * let the regular expression parser validate the calls in pass 2. */
        sw_next(&p->lex);
        sw_expect_sym(p, "(");
        sw_expect_sym(p, ")");
        inferred = sw_type_intern(p, SW_T_UUID, 0, 0);
        if (sw_accept_sym(p, ".")) {
            sw_expect_word(p, "uuidString");
            inferred = SW_TYPE_STRING;
            while (sw_accept_sym(p, ".")) {
                if (p->lex.t.kind != SW_ID) sw_die(line, "expected a String method");
                sw_next(&p->lex);
                sw_skip_parameters(p);
            }
        }
        if (g_cf.core_count >= MAX_CORES) sw_die(line, "too many field initializers");
        cd->field_core[fi] = g_cf.core_count++;
    } else if (!ac && p->imports_foundation && p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "Data")) {
        inferred = sw_type_intern(p, SW_T_DATA, 0, 0);
        sw_next(&p->lex);
        sw_expect_sym(p, "(");
        if (!sw_accept_sym(p, ")")) {
            if (p->lex.t.kind != SW_STR || p->lex.t.interp)
                sw_die(line, "Data field requires a literal UTF-8 view");
            if (cd) cd->deferred_fields[fi].t = p->lex.t;
            sw_next(&p->lex);
            sw_expect_sym(p, ".");
            sw_expect_word(p, "utf8");
            sw_expect_sym(p, ")");
        }
    } else if (p->lex.t.kind == SW_DOUBLE) {
        inferred = SW_TYPE_DOUBLE;
        value = p->lex.t.value;
        sw_next(&p->lex);
    } else if (p->lex.t.kind == SW_STR && !p->lex.t.interp) {
        inferred = SW_TYPE_STRING;
        if (ac) ac->deferred_fields[fi].t = p->lex.t;
        if (cd) cd->deferred_fields[fi].t = p->lex.t;
        sw_next(&p->lex);
    } else if (p->lex.t.kind == SW_INT || p->lex.t.kind == SW_UINT) {
        if (p->lex.t.kind == SW_UINT && (type < 0 || p->types[type].kind != SW_T_UINT64))
            sw_die(p->lex.t.line, "integer literal is too large for Int");
        inferred = sw_integer_field_type(p, type, p->lex.t);
        value = p->lex.t.value;
        sw_next(&p->lex);
    } else if (p->lex.t.kind == SW_ID &&
               (!strcmp(p->lex.t.text, "true") || !strcmp(p->lex.t.text, "false"))) {
        inferred = SW_TYPE_BOOL;
        value = !strcmp(p->lex.t.text, "true");
        sw_next(&p->lex);
    } else if (!negative && !ac && (type == SW_TYPE_INT || sw_fixed_integer(p, type)) && sw_accept_sym(p, ".")) {
        if (p->lex.t.kind != SW_ID || (strcmp(p->lex.t.text, "min") && strcmp(p->lex.t.text, "max")))
            sw_die(line, "expected integer .min or .max");
        inferred = type;
        value = sw_integer_bound(p, type, !strcmp(p->lex.t.text, "max"));
        sw_next(&p->lex);
    } else if (cd && !negative && type >= 0 && p->types[type].kind == SW_T_STRUCT && sw_accept_sym(p, ".")) {
        if (p->lex.t.kind != SW_ID) sw_die(line, "expected static struct member");
        sw_next(&p->lex);
        if (g_cf.core_count >= MAX_CORES) sw_die(line, "too many field initializers");
        cd->field_core[fi] = g_cf.core_count++;
        inferred = type;
    } else if (!ac && type >= 0 && p->types[type].kind == SW_T_ENUM && sw_accept_sym(p, ".")) {
        SwToken member = p->lex.t;
        if (member.kind != SW_ID) sw_die(line, "expected enum case");
        sw_resolve_enum_default(p, type, &member);
        value = member.value;
        inferred = type;
        sw_next(&p->lex);
    } else if (ac && cf_target_darwin() && p->lex.t.kind == SW_ID &&
               !strcmp(p->lex.t.text, "ContinuousClock")) {
        sw_next(&p->lex);
        sw_expect_sym(p, ".");
        sw_expect_word(p, "now");
        inferred = sw_type_intern(p, SW_T_INSTANT, 0, 0);
    } else if (!ac && p->imports_foundation && p->lex.t.kind == SW_ID &&
               (!strcmp(p->lex.t.text, "NSLock") || !strcmp(p->lex.t.text, "NSRecursiveLock"))) {
        inferred = sw_named_type(p, p->lex.t.text);
        sw_next(&p->lex);
        sw_expect_sym(p, "(");
        sw_expect_sym(p, ")");
    } else if (cd && p->imports_appkit &&
               ((type >= 0 && p->types[type].kind == SW_T_NS_PASTEBOARD && !strcmp(p->lex.t.text, ".")) ||
                (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "NSPasteboard")))) {
        inferred = sw_named_type(p, "NSPasteboard");
        if (p->lex.t.kind == SW_ID) sw_next(&p->lex);
        if (!strcmp(p->lex.t.text, "(")) sw_skip_parameters(p);
        else {
            sw_expect_sym(p, ".");
            if (!strcmp(p->lex.t.text, "withUniqueName")) {
                sw_next(&p->lex);
                sw_skip_parameters(p);
            } else sw_expect_word(p, "general");
        }
        if (g_cf.core_count >= MAX_CORES) sw_die(line, "too many field initializers");
        cd->field_core[fi] = g_cf.core_count++;
    } else if (cd && p->imports_appkit &&
               ((p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "NSColor")) ||
                (type >= 0 && p->types[sw_is_optional(p, type) ? p->types[type].inner : type].kind == SW_T_NS_COLOR &&
                 !strcmp(p->lex.t.text, ".")))) {
        inferred = sw_named_type(p, "NSColor");
        if (sw_is_optional(p, type) && p->types[type].inner == inferred) inferred = type;
        if (p->lex.t.kind == SW_ID) sw_next(&p->lex);
        if (sw_accept_sym(p, ".")) {
            if (p->lex.t.kind != SW_ID) sw_die(line, "expected NSColor member");
            sw_next(&p->lex);
        } else sw_skip_parameters(p);
        if (g_cf.core_count >= MAX_CORES) sw_die(line, "too many field initializers");
        cd->field_core[fi] = g_cf.core_count++;
    } else if (cd && p->imports_appkit && p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "NSFont")) {
        int font = sw_named_type(p, "NSFont");
        for (;;) {
            sw_expect_word(p, "NSFont");
            int system = sw_accept_sym(p, ".");
            if (system) sw_expect_word(p, "systemFont");
            sw_skip_parameters(p);
            if (system || sw_accept_sym(p, "!")) {
                inferred = font;
                break;
            }
            if (!sw_accept_sym(p, "??")) {
                inferred = sw_type_intern(p, SW_T_OPTIONAL, 0, font);
                break;
            }
        }
        if (g_cf.core_count >= MAX_CORES) sw_die(line, "too many field initializers");
        cd->field_core[fi] = g_cf.core_count++;
    } else if (cd && p->imports_foundation && cf_target_darwin() && p->lex.t.kind == SW_ID &&
               (!strcmp(p->lex.t.text, "DispatchQueue") || !strcmp(p->lex.t.text, "NSMapTable") || !strcmp(p->lex.t.text, "NSHashTable") ||
                (p->imports_quartzcore && (!strcmp(p->lex.t.text, "CALayer") || !strcmp(p->lex.t.text, "CAMetalLayer"))))) {
        inferred = sw_parse_type(p);
        if (p->types[inferred].kind == SW_T_HASH_TABLE) {
            sw_expect_sym(p, ".");
            sw_expect_word(p, "weakObjects");
        }
        sw_skip_parameters(p);
        if (g_cf.core_count >= MAX_CORES) sw_die(line, "too many field initializers");
        cd->field_core[fi] = g_cf.core_count++;
    } else if (cd && p->lex.t.kind == SW_ID) {
        SwSave start = {p->lex.pos, p->lex.line, p->lex.t};
        sw_next(&p->lex);
        if (!negative && sw_accept_sym(p, ".")) {
            if (p->lex.t.kind != SW_ID) sw_die(line, "expected member name in field initializer");
            sw_next(&p->lex);
            if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "(")) {
                if (type >= 0) sw_skip_parameters(p);
                else {
                    sw_expect_sym(p, "(");
                    sw_expect_sym(p, ")");
                }
            }
            if (type < 0) cd->deferred_fields[fi] = start;
            else {
                if (g_cf.core_count >= MAX_CORES) sw_die(line, "too many field initializers");
                cd->field_core[fi] = g_cf.core_count++;
            }
            sw_default_field(cd, fi);
            return type;
        }
        cd->deferred_fields[fi] = start;
        if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "<") && !sw_after_type_arguments(&p->lex))
            sw_die(line, "unterminated type arguments in field initializer");
        sw_skip_parameters(p);
        sw_default_field(cd, fi);
        return type;
    } else {
        sw_die(line, "unsupported %s field initializer", ac ? "actor" : "class");
    }
    if (type >= 0 && type != inferred) sw_die(line, "%s field initializer type mismatch", ac ? "actor" : "class");
    if (ac) {
        ac->has_default[fi] = 1;
        ac->defaults[fi] = value;
    } else if (cd) {
        sw_default_field(cd, fi);
        cd->defaults[fi] = value;
    }
    return inferred;
}

static int sw_objc_action(SwiftParser *p, SwClass *cd) {
    if (p->lex.t.kind != SW_SYM || strcmp(p->lex.t.text, "@")) return 0;
    SwLexer look = p->lex;
    sw_next(&look);
    if (look.t.kind != SW_ID || strcmp(look.t.text, "objc")) return 0;
    if ((!cd->nsobject && !cd->view_dealloc) || cd->url_protocol || !cf_target_darwin() || (g_cf.cli_flags & CLI_VERILOG))
        sw_die(look.line, "@objc action requires an NSObject subclass on macOS");
    p->lex = look;
    sw_next(&p->lex);
    sw_access_modifier(p);
    if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "var")) return 1;
    if (p->lex.t.kind != SW_ID || strcmp(p->lex.t.text, "func"))
        sw_die(look.line, "expected instance method or computed property after @objc");
    return 1;
}

static int sw_weak_property(SwiftParser *p) {
    if (p->lex.t.kind != SW_ID) return 0;
    int line = p->lex.t.line;
    int unsafe = sw_unsafe_unowned(p);
    if (!unsafe) {
        if (strcmp(p->lex.t.text, "weak")) return 0;
        sw_next(&p->lex);
    }
    if (!cf_target_darwin() || (g_cf.cli_flags & CLI_VERILOG) ||
        p->lex.t.kind != SW_ID || strcmp(p->lex.t.text, "var"))
        sw_die(line, "%s requires a mutable class field on macOS", unsafe ? "unowned(unsafe)" : "weak");
    if (unsafe) return 2;
    p->weak_captures = 1;
    return 1;
}

static int sw_declaration_metadata(SwiftParser *p);

static int sw_unavailable_method(SwiftParser *p) {
    if (p->lex.t.kind != SW_SYM || strcmp(p->lex.t.text, "@")) return 0;
    SwLexer look = p->lex;
    const char *prefix[] = {"available", "(", "*", ",", "unavailable"};
    for (unsigned i = 0; i < sizeof(prefix) / sizeof(prefix[0]); i++) {
        sw_next(&look);
        if (look.t.kind != (i == 0 || i == 4 ? SW_ID : SW_SYM) || strcmp(look.t.text, prefix[i])) return 0;
    }
    p->lex = look;
    sw_next(&p->lex);
    if (sw_accept_sym(p, ",")) {
        sw_expect_word(p, "message");
        sw_expect_sym(p, ":");
        if (p->lex.t.kind != SW_STR || p->lex.t.interp) sw_die(look.line, "expected availability message");
        sw_next(&p->lex);
    }
    sw_expect_sym(p, ")");
    sw_access_modifier(p);
    if (p->lex.t.kind != SW_ID || strcmp(p->lex.t.text, "func"))
        sw_die(look.line, "expected an unavailable instance method");
    return 1;
}

/* An inherited property observer calls the native setter, then receives
 * the previous value. It has no additional Swift field storage. */
static int sw_view_observer(SwiftParser *p, SwClass *cd, int declare) {
    if (!cd->view_dealloc || cd->appkit_controller ||
        p->lex.t.kind != SW_ID || strcmp(p->lex.t.text, "var")) return 0;
    SwLexer look = p->lex;
    sw_next(&look);
    int property = !strcmp(look.t.text, "frame") ? SW_FRAME : !strcmp(look.t.text, "isHidden") ? SW_HIDDEN : SW_ENABLED;
    if (property == SW_ENABLED && (p->types[cd->view_base].ref != 4 || strcmp(look.t.text, "isEnabled"))) return 0;
    int line = look.t.line;
    p->lex = look;
    sw_next(&p->lex);
    sw_expect_sym(p, ":");
    int type = property == SW_FRAME ? sw_named_type(p, "CGRect") : SW_TYPE_BOOL;
    if (sw_parse_type(p) != type) sw_die(line, "invalid view observer type");
    sw_expect_sym(p, "{");
    sw_expect_word(p, "didSet");
    char params[16][48] = {"oldValue"};
    if (sw_accept_sym(p, "(")) {
        if (p->lex.t.kind != SW_ID) sw_die(line, "expected old value parameter");
        cf_str_copy(params[0], sizeof(params[0]), p->lex.t.text);
        sw_next(&p->lex);
        sw_expect_sym(p, ")");
    }
    if (declare) {
        if (cd->property_imp[property] || g_cf.core_count + 2 > MAX_CORES) sw_die(line, "invalid view property observer");
        cd->property_imp[property] = g_cf.core_count++;
        cd->property_observer[property] = g_cf.core_count++;
        sw_skip_block(p);
    } else {
        SwFunc method = {.core = cd->property_observer[property], .is_setter = 1, .ret_type = SW_TYPE_VOID};
        strcpy(method.name, property == SW_FRAME ? "__frameDidSet" : property == SW_HIDDEN ? "__hiddenDidSet" : "__enabledDidSet");
        int types[16] = {type};
        sw_emit_class_callable(p, cd, &method, params, types, 1, line, -1);
    }
    sw_expect_sym(p, "}");
    (void)sw_accept_sym(p, ";");
    return 1;
}

static int sw_class_access(SwiftParser *p, SwClass *cd, int *isolated) {
    *isolated = cd->main_actor;
    int ignored = 0;
    if (cd->observable && p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "@")) {
        SwLexer look = p->lex;
        sw_next(&look);
        if (look.t.kind == SW_ID && !strcmp(look.t.text, "ObservationIgnored")) {
            ignored = 1;
            p->lex = look;
            sw_next(&p->lex);
        }
    }
    int explicit_actor = 0;
    if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "@") && !(g_cf.cli_flags & CLI_VERILOG)) {
        SwLexer look = p->lex;
        sw_next(&look);
        if (look.t.kind == SW_ID && !strcmp(look.t.text, "MainActor")) {
            sw_next(&look);
            p->lex = look;
            explicit_actor = *isolated = 1;
        }
    }
    /* Class storage uses direct loads and stores without dynamic
     * exclusivity checks. Keep the static assignment checks in place. */
    int unchecked = 0;
    if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "@")) {
        SwLexer look = p->lex;
        sw_next(&look);
        if (look.t.kind == SW_ID && !strcmp(look.t.text, "exclusivity")) {
            p->lex = look;
            sw_next(&p->lex);
            sw_expect_sym(p, "(");
            sw_expect_word(p, "unchecked");
            sw_expect_sym(p, ")");
            unchecked = 1;
        }
    }
    int setter = sw_member_access(p);
    if (cd->swift_parent && p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "override")) {
        sw_next(&p->lex);
        if (!strcmp(p->lex.t.text, "func")) {
            if (p->collecting_declarations && cd->nmethods < SW_MAX_CLASS_METHODS)
                cd->method_override[cd->nmethods] = 1;
        } else if (strcmp(p->lex.t.text, "init")) sw_die(p->lex.line, "expected method or initializer after override");
    }
    if (unchecked && (p->lex.t.kind != SW_ID || strcmp(p->lex.t.text, "var")))
        sw_die(p->lex.line, "@exclusivity(unchecked) requires a variable");
    if (cd->view_dealloc && p->lex.t.kind == SW_ID &&
        (!strcmp(p->lex.t.text, "override") || !strcmp(p->lex.t.text, "required"))) {
        sw_next(&p->lex);
        sw_access_modifier(p);
        if (p->lex.t.kind != SW_ID || strcmp(p->lex.t.text, "init")) {
            if (cd->appkit_controller == SW_WINDOW_CONTROLLER) sw_die(p->lex.t.line, "unsupported NSWindowController override");
            SwLexer look = p->lex;
            sw_next(&look);
            int i = 0;
            if (!strcmp(p->lex.t.text, "var") && (!strcmp(look.t.text, "frame") || !strcmp(look.t.text, "isHidden") ||
                (p->types[cd->view_base].ref == 4 && !strcmp(look.t.text, "isEnabled")))) return setter;
            while (i < SW_VIEW_OVERRIDE_COUNT && strcmp(look.t.text, sw_view_names[i])) i++;
            if (i == SW_VIEW_OVERRIDE_COUNT && cd->view_parent_name[0] && !strcmp(p->lex.t.text, "func")) {
                if (p->collecting_declarations && cd->nmethods < SW_MAX_CLASS_METHODS)
                    cd->method_override[cd->nmethods] = 1;
                return setter;
            }
            if (i == SW_WINDOW_KEY || i == SW_WINDOW_MAIN || i == SW_WINDOW_CONSTRAIN ||
                (i >= SW_WINDOW_SEND && i <= SW_WINDOW_FULLSCREEN)) {
                if (cd->appkit_controller != SW_NATIVE_WINDOW) sw_die(look.line, "window override requires NSWindow");
            } else if (cd->appkit_controller == SW_NATIVE_WINDOW && i != SW_VIEW_PERFORM_KEY_EQUIVALENT) {
                sw_die(look.line, "unsupported NSWindow override '%s'", look.t.text);
            }
            if ((cd->appkit_controller == SW_VIEW_CONTROLLER) != (i == SW_VIEW_LOAD || i == SW_VIEW_APPEAR))
                sw_die(look.line, "invalid AppKit override '%s'", look.t.text);
            if ((i == SW_VIEW_THICKNESS || i == SW_VIEW_DIVIDER_COLOR || i == SW_VIEW_DRAW_DIVIDER) &&
                p->types[cd->view_base].ref != 5) sw_die(look.line, "divider overrides require NSSplitView");
            if (i == SW_VIEW_OVERRIDE_COUNT || strcmp(p->lex.t.text, i >= SW_VIEW_OPAQUE && i <= SW_VIEW_DIVIDER_COLOR ? "var" : "func"))
                sw_die(look.line, "unsupported NSView override '%s'", look.t.text);
            if (p->collecting_declarations) {
                if (cd->view_overrides[i] || g_cf.core_count >= MAX_CORES)
                    sw_die(look.line, "invalid NSView override");
                cd->view_overrides[i] = g_cf.core_count++;
            }
        }
    }
    if (ignored && (p->lex.t.kind != SW_ID ||
        (strcmp(p->lex.t.text, "let") && strcmp(p->lex.t.text, "var"))))
        sw_die(p->lex.line, "@ObservationIgnored requires a property");
    if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "final")) {
        sw_next(&p->lex);
        if (p->collecting_declarations && !strcmp(p->lex.t.text, "func") && cd->nmethods < SW_MAX_CLASS_METHODS)
            cd->method_final[cd->nmethods] = 1;
        /* Ordinary class methods already use direct calls. Native view
         * overrides require additional subclass validation. */
        if (p->lex.t.kind != SW_ID || (strcmp(p->lex.t.text, "class") && strcmp(p->lex.t.text, "var") &&
            (cd->view_dealloc || strcmp(p->lex.t.text, "func"))))
            sw_die(p->lex.line, "expected a nested class, property or ordinary method after final");
    }
    if (explicit_actor) {
        if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "class")) {
            if (p->collecting_declarations) p->main_actor_class = 1;
        } else if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "struct") && !sw_current_def_is_generic_type(p)) {
            if (p->collecting_declarations) p->main_actor_struct = 1;
        } else if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "enum")) {
            if (p->collecting_declarations) p->main_actor_enum = 1;
        } else if (p->lex.t.kind != SW_ID ||
                   (strcmp(p->lex.t.text, "func") && strcmp(p->lex.t.text, "static") && strcmp(p->lex.t.text, "init") &&
                    !(cd->main_actor && !strcmp(p->lex.t.text, "var"))))
            sw_die(p->lex.line, "expected a method, initializer, nested class or static member after @MainActor");
    }
    if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "isolated")) {
        /* Main-actor classes already emit isolated teardown by default. */
        if (!cd->main_actor) sw_die(p->lex.line, "isolated deinit requires a main actor class");
        sw_next(&p->lex);
        if (p->lex.t.kind != SW_ID || strcmp(p->lex.t.text, "deinit"))
            sw_die(p->lex.line, "expected deinit after isolated");
    }
    if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "nonisolated")) {
        sw_next(&p->lex);
        sw_access_modifier(p);
        if (p->lex.t.kind != SW_ID || (strcmp(p->lex.t.text, "static") && strcmp(p->lex.t.text, "let") &&
                                      strcmp(p->lex.t.text, "deinit") && strcmp(p->lex.t.text, "func") &&
                                      !(cd->main_actor && !strcmp(p->lex.t.text, "var"))))
            sw_die(p->lex.line, "nonisolated requires a method, computed property, deinit, static member or immutable Sendable field");
        if (!strcmp(p->lex.t.text, "let") && !sw_protocol_find(p, "Sendable"))
            sw_new_protocol(p, "Sendable", p->lex.line);
        *isolated = 0;
    }
    return setter;
}

/* Check the supported Foundation signatures before the normal two-pass
 * method parser takes over. Only concrete class calls can be dispatched. */
static int sw_url_override(SwiftParser *p, SwClass *cd) {
    if (p->lex.t.kind != SW_ID || strcmp(p->lex.t.text, "override")) return 0;
    int line = p->lex.t.line;
    if (!cd->url_protocol) sw_die(line, "override requires a supported superclass");
    sw_next(&p->lex);
    int meta = p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "class");
    if (meta) sw_next(&p->lex);
    SwLexer start = p->lex;
    sw_expect_word(p, "func");
    int can = !strcmp(p->lex.t.text, "canInit");
    if (p->lex.t.kind != SW_ID || (meta ? !can && strcmp(p->lex.t.text, "canonicalRequest")
        : strcmp(p->lex.t.text, "startLoading") && strcmp(p->lex.t.text, "stopLoading")))
        sw_die(line, "unsupported URLProtocol override '%s'", p->lex.t.text);
    sw_next(&p->lex);
    sw_expect_sym(p, "(");
    if (meta) {
        sw_expect_word(p, can ? "with" : "for");
        if (p->lex.t.kind == SW_ID) sw_next(&p->lex);
        sw_expect_sym(p, ":");
        sw_expect_word(p, "URLRequest");
    }
    sw_expect_sym(p, ")");
    if (meta) {
        sw_expect_sym(p, "->");
        sw_expect_word(p, can ? "Bool" : "URLRequest");
    } else if (sw_accept_sym(p, "->")) sw_expect_word(p, "Void");
    sw_expect_sym(p, "{");
    p->lex = start;
    return meta;
}

static int sw_class_static(SwiftParser *p, SwClass *cd, int declare, int isolated) {
    int saved = p->in_main_actor;
    int constants = p->nstatic_lets, generics = p->generic_count;
    unsigned functions = p->func_count;
    p->in_main_actor = isolated;
    int found = sw_url_override(p, cd);
    if (found) sw_static_function(p, cd->type_id, cd->name, declare);
    else found = sw_static_member(p, cd->type_id, cd->name, declare);
    p->in_main_actor = saved;
    if (found && declare && isolated) {
        if (p->generic_count != generics)
            sw_die(p->lex.line, "generic isolated static methods are unsupported");
        if (p->nstatic_lets != constants) p->static_lets[constants].main_actor = 1;
        if (p->func_count != functions) p->funcs[functions].main_actor = 1;
    }
    return found;
}

/* Grow only during member collection, before overload resolution holds
 * references to individual methods. Most classes have few members. */
void sw_reserve_class_method(SwClass *cd, int line) {
    if (cd->nmethods < cd->method_capacity) return;
    if (cd->nmethods >= SW_MAX_CLASS_METHODS)
        sw_die(line, "too many methods in class '%s'", cd->name);
    int old = cd->method_capacity;
    int capacity = old ? old * 2 : 4;
    if (capacity > SW_MAX_CLASS_METHODS) capacity = SW_MAX_CLASS_METHODS;
    SwFunc *methods = realloc(cd->methods, capacity * sizeof(*methods));
    if (!methods) sw_die(line, "out of memory allocating class methods");
    cd->methods = methods;
    char (*labels)[16][48] = realloc(cd->method_labels, capacity * sizeof(*labels));
    if (!labels) sw_die(line, "out of memory allocating class method labels");
    cd->method_labels = labels;
    memset(methods + old, 0, (capacity - old) * sizeof(*methods));
    memset(labels + old, 0, (capacity - old) * sizeof(*labels));
    cd->method_capacity = capacity;
}

/* Find view superclasses even when the source module lists children first.
 * Only top-level class headers participate in this lookup. */
static int sw_view_root(SwiftParser *p, const char *name) {
    if (!p->view_headers_scanned) {
        p->view_headers_scanned = 1;
        SwLexer scan = p->lex;
        int depth = 0;
        while (scan.t.kind != SW_EOF) {
            if (scan.t.kind == SW_SYM) {
                if (!strcmp(scan.t.text, "{")) depth++;
                if (!strcmp(scan.t.text, "}")) depth--;
            } else if (!depth && scan.t.kind == SW_ID && !strcmp(scan.t.text, "class")) {
                SwLexer look = scan;
                sw_next(&look);
                if (look.t.kind == SW_ID) {
                    SwToken cls = look.t;
                    sw_next(&look);
                    if (look.t.kind == SW_SYM && !strcmp(look.t.text, ":")) {
                        sw_next(&look);
                        if (look.t.kind == SW_ID && p->view_header_count < SW_MAX_CLASSES) {
                            int i = p->view_header_count++;
                            cf_str_copy(p->view_headers[i].name, 48, cls.text);
                            cf_str_copy(p->view_headers[i].parent, 48, look.t.text);
                        }
                    }
                }
            }
            sw_next(&scan);
        }
    }
    for (int n = 0; n <= p->view_header_count; n++) {
        if (!strcmp(name, "NSView") || !strcmp(name, "NSVisualEffectView") || !strcmp(name, "NSScroller") || !strcmp(name, "NSTextView") || !strcmp(name, "NSButton") || !strcmp(name, "NSSplitView"))
            return sw_named_type(p, name);
        SwClass *known = sw_class_find(p, name);
        if (known) return known->view_dealloc && !known->appkit_controller ? known->view_base : -1;
        int i = 0;
        while (i < p->view_header_count && strcmp(p->view_headers[i].name, name)) i++;
        if (i == p->view_header_count) break;
        name = p->view_headers[i].parent;
    }
    return -1;
}

void sw_class_def(SwiftParser *p) {
    int line = p->lex.t.line;
    sw_next(&p->lex);                       /* class */
    if (p->lex.t.kind != SW_ID) sw_die(line, "expected a class name");
    char cname[48];
    int outer = p->type_scope;
    if (outer) sw_static_name(cname, sizeof(cname), sw_scope_name(p), &p->lex.t);
    else cf_str_copy(cname, sizeof(cname), p->lex.t.text);
    if (sw_class_find(p, cname) || sw_struct_find(p, cname) ||
        sw_enum_find(p, cname) || sw_actor_find(p, cname) ||
        sw_gen_type_find(p, cname))
        sw_die(line, "duplicate type '%s'", cname);
    sw_next(&p->lex);
    if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "<")) {
        sw_declare_generic_type(p, 3, cname, line);
        return;
    }
    if (p->class_count == SW_MAX_CLASSES) sw_die(line, "too many classes");
    int idx = p->class_count;
    SwClass *cd = &p->classes[idx];
    memset(cd, 0, sizeof(*cd));
    cd->is_final = p->final_class;
    p->final_class = 0;
    cd->main_actor = p->main_actor_class;
    p->main_actor_class = 0;
    cd->observable = p->observable_class;
    p->observable_class = 0;
    if (cd->observable) {
        SwProtocol *pr = sw_protocol_find(p, "Observable");
        cd->protos[cd->nproto++] = (int)(pr - p->protocols);
    }
    cf_str_copy(cd->name, sizeof(cd->name), cname);
    cd->type_id = sw_type_intern(p, SW_T_CLASS, idx, 0);
    p->class_count++;
    if (sw_accept_sym(p, ":")) {
        int base = p->imports_appkit && p->lex.t.kind == SW_ID ? sw_named_type(p, p->lex.t.text) : -1;
        if (p->imports_appkit && !outer && p->lex.t.kind == SW_ID &&
            (base < 0 || p->types[base].kind == SW_T_CLASS)) {
            int root = sw_view_root(p, p->lex.t.text);
            if (root >= 0) {
                cf_str_copy(cd->view_parent_name, sizeof(cd->view_parent_name), p->lex.t.text);
                base = root;
            }
        }
        if (p->imports_appkit && base < 0) {
            if (!strcmp(p->lex.t.text, "NSWindowController")) cd->appkit_controller = SW_WINDOW_CONTROLLER;
            if (!strcmp(p->lex.t.text, "NSViewController")) cd->appkit_controller = SW_VIEW_CONTROLLER;
        }
        if (base >= 0 && p->types[base].kind == SW_T_NS_WINDOW) cd->appkit_controller = SW_NATIVE_WINDOW;
        if (cd->appkit_controller || (base >= 0 && p->types[base].kind == SW_T_NS_VIEW)) {
            if (g_cf.target_arch != ARCH_ARM64 || (g_cf.cli_flags & CLI_VERILOG))
                sw_die(line, "NSView subclasses require Apple Silicon");
            cd->main_actor = 1;
            if (g_cf.core_count >= MAX_CORES) sw_die(line, "too many NSView subclasses");
            cd->view_base = cd->appkit_controller ? 0 : base;
            cd->view_dealloc = g_cf.core_count++;
            p->has_deinit = 1;
        }
        cd->url_protocol = p->imports_foundation && p->lex.t.kind == SW_ID &&
                           !strcmp(p->lex.t.text, "URLProtocol") && !sw_class_find(p, "URLProtocol");
        cd->nsobject = p->imports_foundation && p->lex.t.kind == SW_ID &&
                       !strcmp(p->lex.t.text, "NSObject") && !sw_class_find(p, "NSObject");
        if (cd->nsobject) {
            if (!cf_target_darwin() || (g_cf.cli_flags & CLI_VERILOG))
                sw_die(line, "NSObject subclasses require native macOS");
            p->has_deinit = 1;
        }
        if (cd->url_protocol) p->has_deinit = 1;
        SwClass *parent = sw_class_find(p, p->lex.t.text);
        if (!cd->view_dealloc && parent && parent != cd && !(g_cf.cli_flags & CLI_VERILOG)) {
            /* AUDIT[ORANGE] SWIFT-17 (source): class inheritance capped at 1 level; no Bool switch/fallthrough */
            if (parent->is_final || parent->swift_parent || parent->from_generic || parent->nsobject ||
                parent->view_dealloc || parent->url_protocol || !parent->has_init)
                sw_die(line, "class inheritance is not in the subset for superclass '%s'", parent->name);
            cd->swift_parent = parent->type_id;
            cd->main_actor |= parent->main_actor;
            parent->has_children = p->has_deinit = 1;
        }
        int superclass = cd->url_protocol || cd->nsobject || cd->view_dealloc || cd->swift_parent;
        if (superclass) sw_next(&p->lex);
        if (!superclass || sw_accept_sym(p, ","))
            sw_parse_proto_list(p, cd->protos, &cd->nproto, "class", cd->name, line);
    }
    sw_class_members(p, cd, 0);
    if (cd->swift_parent && !cd->has_init) sw_die(line, "subclass requires an explicit initializer");
    if (!cd->has_init) {
        for (int i = 0; i < cd->nfields; i++)
            if (!sw_field_has_default(cd, i)) sw_die(line, "class '%s' requires an explicit init", cd->name);
    }
}

static void sw_class_members(SwiftParser *p, SwClass *cd, int extension) {
    int outer = p->type_scope;
    p->type_scope = cd->type_id;
    sw_expect_sym(p, "{");
    while (!(p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "}"))) {
        int isolated;
        int unavailable = sw_unavailable_method(p);
        int setter = sw_class_access(p, cd, &isolated);
        if (sw_view_observer(p, cd, 1)) continue;
        int action = sw_objc_action(p, cd);
        if (extension && (p->lex.t.kind != SW_ID ||
            (strcmp(p->lex.t.text, "func") && strcmp(p->lex.t.text, "subscript") &&
             strcmp(p->lex.t.text, "var") && strcmp(p->lex.t.text, "static") && strcmp(p->lex.t.text, "typealias") &&
             strcmp(p->lex.t.text, "struct") && strcmp(p->lex.t.text, "class") && strcmp(p->lex.t.text, "enum") &&
             strcmp(p->lex.t.text, "convenience"))))
            sw_die(p->lex.line, "expected a method, computed property or nested type in class extension");
        int weak = sw_weak_property(p);
        int convenience = p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "convenience");
        if (convenience) {
            if (extension && !cd->has_init)
                sw_die(p->lex.line, "convenience initializer in extension requires an explicit designated initializer");
            sw_next(&p->lex);
            if (p->lex.t.kind != SW_ID || strcmp(p->lex.t.text, "init"))
                sw_die(p->lex.line, "expected init after convenience");
        }
        if (sw_class_static(p, cd, 1, isolated)) continue;
        if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "subscript")) {
            int line = p->lex.t.line;
            sw_next(&p->lex);
            if (sw_class_method_index(cd, "[]") >= 0 || strcmp(p->lex.t.text, "(") ||
                setter != SW_SET_DEFAULT || action || weak)
                sw_die(line, "expected one non-generic class subscript without modifiers");
            sw_reserve_class_method(cd, line);
            SwFunc *method = &cd->methods[cd->nmethods++];
            sw_defer_class_member(p, method, "[]", line);
            method->main_actor = isolated;
            method->nonisolated = cd->main_actor && !isolated;
            continue;
        }
        if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "struct")) {
            sw_struct_def(p);
            continue;
        }
        if (sw_nested_class(p, 1)) continue;
        if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "enum")) {
            sw_enum_def(p);
            continue;
        }
        if (p->lex.t.kind == SW_EOF)
            sw_die(p->lex.line, "unterminated class '%s'", cd->name);
        if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "typealias")) {
            int known = 0;
            if (extension) for (int i = 0; i < cd->naliases; i++)
                if (cd->alias_pos[i] == (unsigned)p->lex.pos) known = 1;
            sw_parse_typealias(p, known ? NULL : &cd->naliases, cd->alias_names,
                               cd->alias_types, SW_MAX_TYPEALIASES);
            continue;
        }
        if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "mutating"))
            sw_die(p->lex.t.line, "'mutating' is not allowed on class methods");
        int lazy = p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "lazy");
        if (lazy) {
            sw_next(&p->lex);
            if (weak || strcmp(p->lex.t.text, "var")) sw_die(p->lex.t.line, "lazy requires a stored var");
        }
        if (p->lex.t.kind == SW_ID &&
            (!strcmp(p->lex.t.text, "var") || !strcmp(p->lex.t.text, "let"))) {
            int fline = p->lex.t.line;
            int is_let = !strcmp(p->lex.t.text, "let");
            sw_next(&p->lex);
next_class_binding:
            if (p->lex.t.kind != SW_ID)
                sw_die(fline, "expected a field name");
            char fname[48];
            cf_str_copy(fname, sizeof(fname), p->lex.t.text);
            sw_next(&p->lex);
            if (sw_class_field_index(cd, fname) >= 0 || sw_class_member_index(cd, fname, 1) >= 0)
                sw_die(fline, "duplicate field '%s'", fname);
            char more[SW_MAX_CLASS_FIELDS][48];
            int count = sw_field_group(p, more, SW_MAX_CLASS_FIELDS - cd->nfields, fline);
            int ftype;
            if (count) {
                sw_expect_sym(p, ":");
                ftype = sw_parse_type(p);
                if (p->lex.t.kind == SW_SYM && (!strcmp(p->lex.t.text, "=") || !strcmp(p->lex.t.text, "{")))
                    sw_die(fline, "grouped fields require a shared type without an initializer");
            } else ftype = sw_reference_field_type(p, cd, NULL, cd->nfields, fline, is_let);
            if (lazy && (count || !sw_field_has_default(cd, cd->nfields) ||
                         !strcmp(p->lex.t.text, "{") || !strcmp(p->lex.t.text, ",")))
                sw_die(fline, "lazy requires one stored class initializer");
            SwLexer observer = p->lex;
            int block = observer.t.kind == SW_SYM && !strcmp(observer.t.text, "{");
            if (block) sw_next(&observer);
            int observed = block && observer.t.kind == SW_ID && !strcmp(observer.t.text, "didSet");
            if (block && !observed) {
                if (is_let) sw_die(fline, "computed property requires var");
                if (weak) sw_die(fline, "weak requires a stored property");
                sw_reserve_class_method(cd, fline);
                SwFunc *getter = &cd->methods[cd->nmethods++];
                sw_store_callable(getter, fname, g_cf.core_count++, NULL, NULL, 0, ftype, 0);
                getter->is_getter = 1;
                getter->nonisolated = cd->main_actor && !isolated;
                if (ftype < 0) {
                    SwSave *site = &cd->deferred_fields[cd->nfields];
                    getter->body_pos = site->pos;
                    getter->body_line = site->line;
                    getter->body_tok = site->t;
                    *site = (SwSave){0};
                }
                SwLexer look = p->lex;
                sw_next(&look);
                if (look.t.kind == SW_ID && !strcmp(look.t.text, "get")) {
                    p->lex = look;
                    sw_next(&p->lex);
                    int effects = 0;
                    if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "async")) {
                        effects |= SW_ASYNC;
                        sw_next(&p->lex);
                    }
                    if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "throws")) {
                        effects |= SW_THROWS;
                        sw_next(&p->lex);
                    }
                    if (effects && ftype < 0) sw_die(fline, "effectful getter needs a known return type");
                    if (effects) getter->ret_type = sw_type_intern(p, SW_T_EFFECT_RESULT, effects, ftype);
                    sw_skip_block(p);
                    while (sw_declaration_metadata(p)) {}
                    if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "set")) {
                        if (effects) sw_die(fline, "effectful getter cannot have a setter");
                        if (g_cf.core_count >= MAX_CORES) sw_die(fline, "too many class accessors");
                        getter->setter_core = g_cf.core_count++;
                        sw_next(&p->lex);
                        if (!strcmp(p->lex.t.text, "(")) sw_skip_parameters(p);
                        sw_skip_block(p);
                    }
                    sw_expect_sym(p, "}");
                } else sw_skip_block(p);
                if (setter != SW_SET_DEFAULT && !getter->setter_core)
                    sw_die(fline, "read-only property has no setter");
                if (action) {
                    if (getter->ret_type != SW_TYPE_BOOL && getter->ret_type != SW_TYPE_DOUBLE)
                        sw_die(fline, "@objc computed property requires Bool or Double");
                    unsigned count = getter->setter_core ? 2 : 1;
                    if (g_cf.core_count + count > MAX_CORES) sw_die(fline, "too many Objective-C accessors");
                    cd->objc_actions[cd->nmethods - 1] = g_cf.core_count;
                    g_cf.core_count += count;
                }
                getter->private_set = setter == SW_SET_PRIVATE;
                if (setter == SW_SET_FILE) getter->setter_file = sw_source_file(fline);
                (void)sw_accept_sym(p, ";");
                continue;
            }
            if (cd->main_actor && !isolated && !is_let)
                sw_die(fline, "nonisolated stored properties require an immutable Sendable field");
            if (action) sw_die(fline, "@objc requires a computed property");
            if (extension) sw_die(fline, "stored properties are not allowed in class extensions");
            if (cd->nfields == SW_MAX_CLASS_FIELDS)
                sw_die(fline, "too many fields in class '%s'", cd->name);
            int fi = cd->nfields++;
            snprintf(cd->fields[fi].name, sizeof(cd->fields[fi].name), "%s", fname);
            cd->fields[fi].type = ftype;
            cd->fields[fi].is_let = is_let;
            if (observed) sw_did_set(p, NULL, cd, fi, 1);
            cd->lazy_field[fi] = lazy;
            cd->fields[fi].is_weak = weak == 1;
            cd->fields[fi].unsafe_unowned = weak == 2;
            cd->fields[fi].nonisolated = cd->main_actor && !isolated;
            if (!is_let && sw_is_optional(p, ftype)) sw_default_field(cd, fi);
            cd->fields[fi].private_set = setter == SW_SET_PRIVATE;
            if (setter == SW_SET_FILE) cd->fields[fi].setter_file = sw_source_file(fline);
            cd->deferred_fields[fi].t.line = fline;
            for (int j = 0; j < count; j++) {
                if (sw_class_field_index(cd, more[j]) >= 0 || sw_class_method_index(cd, more[j]) >= 0)
                    sw_die(fline, "duplicate field '%s'", more[j]);
                int next = cd->nfields++;
                cd->fields[next] = cd->fields[fi];
                strcpy(cd->fields[next].name, more[j]);
                cd->deferred_fields[next].t.line = fline;
                if (sw_field_has_default(cd, fi)) sw_default_field(cd, next);
            }
            if (sw_accept_sym(p, ",")) {
                if (observed) sw_die(fline, "observed properties require a separate declaration");
                fline = p->lex.t.line;
                goto next_class_binding;
            }
            (void)sw_accept_sym(p, ";");
        } else if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "deinit")) {
            int dline = p->lex.t.line;
            cd->nonisolated_deinit = cd->main_actor && !isolated;
            if (cd->deinit.name[0]) sw_die(dline, "duplicate deinit in class '%s'", cd->name);
            if (g_cf.core_count >= MAX_CORES) sw_die(dline, "too many class methods");
            sw_store_callable(&cd->deinit, "deinit", g_cf.core_count++, NULL, NULL, 0, SW_TYPE_VOID, 0);
            p->has_deinit = 1;
            sw_next(&p->lex);
            sw_skip_block(p);
            (void)sw_accept_sym(p, ";");
        } else if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "init")) {
            int iline = p->lex.t.line;
            if (cd->has_init) sw_reserve_class_method(cd, iline);
            int index = cd->has_init ? cd->nmethods++ : -1;
            SwFunc *init = index < 0 ? &cd->init : &cd->methods[index];
            cd->has_init = 1;
            sw_next(&p->lex);
            int failable = sw_accept_sym(p, "?");
            if (failable && (convenience || !strcmp(p->lex.t.text, "<")))
                sw_die(iline, "init? requires a non-generic designated initializer");
            sw_defer_class_member(p, init, "init", iline);
            if (isolated && !cd->main_actor && init->is_generic)
                sw_die(iline, "generic @MainActor initializers are unsupported");
            init->main_actor = isolated;
            init->is_failable = failable;
            init->is_convenience = convenience;
        } else if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "func")) {
            int mline = p->lex.t.line;
            sw_next(&p->lex);
            if (p->lex.t.kind != SW_ID)
                sw_die(mline, "expected a method name");
            char mname[48];
            cf_str_copy(mname, sizeof(mname), p->lex.t.text);
            sw_next(&p->lex);
            int prior = sw_class_member_index(cd, mname, 0);
            if (prior >= 0) cd->methods[prior].overloaded = 1;
            sw_reserve_class_method(cd, mline);
            SwFunc *method = &cd->methods[cd->nmethods++];
            sw_defer_class_member(p, method, mname, mline);
            method->unavailable = unavailable;
            if (action) {
                if (method->is_generic || g_cf.core_count >= MAX_CORES)
                    sw_die(mline, "cannot register @objc method '%s'", mname);
                cd->objc_actions[cd->nmethods - 1] = g_cf.core_count++;
            }
            if (isolated && !cd->main_actor && method->is_generic)
                sw_die(mline, "generic @MainActor methods are unsupported");
            method->main_actor = isolated;
            method->nonisolated = cd->main_actor && !isolated;
            if (method->nonisolated && method->is_generic)
                sw_die(mline, "generic nonisolated methods are unsupported");
        } else {
            sw_die(p->lex.t.line,
                   "expected a field, init or func in class '%s'", cd->name);
        }
    }
    sw_expect_sym(p, "}");
    (void)sw_accept_sym(p, ";");
    p->type_scope = outer;
}



/* Enum replies use the tag followed by a fixed number of payload words.
 * Only accept self-contained values, including optional scalar fields. */
static void sw_actor_check_sig(SwiftParser *p, SwActor *ac, const char *kind, SwFunc *f, int line) {
    for (int i = 0; i < f->nparams; i++) {
        if (f->ptypes[i] == SW_TYPE_INT) continue;
        if (!(g_cf.cli_flags & CLI_VERILOG)) {
            int type = f->ptypes[i];
            if (f == &ac->init && sw_is_class(p, type)) {
                SwProtocol *sendable = sw_protocol_find(p, "Sendable");
                if (!sendable || !sw_type_conforms(p, type, (int)(sendable - p->protocols)))
                    sw_die(line, "actor initializer class must conform to Sendable");
                continue;
            }
            int value = sw_is_optional(p, type) ? p->types[type].inner : type;
            if (sw_is_protocol(p, value)) {
                sw_resolve_parent(p, &p->protocols[p->types[value].ref]);
                SwProtocol *sendable = sw_protocol_find(p, "Sendable");
                if (sendable && p->protocols[p->types[value].ref].inherits[sendable - p->protocols])
                    continue;
                sw_die(line, "actor %s protocol must inherit Sendable", f == &ac->init ? "initializer" : kind);
            }
            if (sw_is_actor(p, type)) continue;
            /* Aggregate layout can still depend on later declarations.
             * Validate those recursively at the send site. */
            if (sw_is_struct(p, value) || sw_is_enum(p, value) ||
                p->types[value].kind == SW_T_VALUE_ARRAY || p->types[value].kind == SW_T_CALLBACK ||
                sw_actor_value_type(p, type)) continue;
        }
        sw_die(line, "actor '%s' %s parameters must be Int or native structs, enums, URLs, strings or callbacks", ac->name, kind);
    }
}

void sw_actor_check_result(SwiftParser *p, SwActor *ac, SwFunc *f, int line) {
    if (f->ret_type == SW_TYPE_INT) return;
    if (!(g_cf.cli_flags & CLI_VERILOG)) {
        int type = f->ret_type;
        if (p->types[type].kind == SW_T_EFFECT_RESULT) type = p->types[type].inner;
        if (sw_is_enum(p, type) && p->enums[p->types[type].ref].pending_layout)
            sw_layout_enum(p, &p->enums[p->types[type].ref]);
        /* Replies and requests share the same immutable payload rules. */
        if (sw_type_nvals(p, f->ret_type) <= SW_MAX_WIRES &&
            (p->types[type].kind == SW_T_UNIT || sw_actor_value_type(p, type))) return;
    }
    sw_die(line, "actor '%s' method return type must be Int or a supported native value", ac->name);
}



/* Keep closure defaults inside the parameter list when locating the body. */
static void sw_skip_actor_signature(SwiftParser *p) {
    sw_skip_parameters(p);
    while (p->lex.t.kind == SW_ID && (!strcmp(p->lex.t.text, "async") || !strcmp(p->lex.t.text, "throws")))
        sw_next(&p->lex);
    if (sw_accept_sym(p, "->")) sw_die(p->lex.t.line, "actor init cannot declare a return type");
}

static void sw_resolve_actor_init(SwiftParser *p, SwActor *ac) {
    if (!ac->has_init && ac->delegating_inits)
        sw_die(ac->delegating_inits->signature.line, "actor delegation requires a designated initializer");
    if (!ac->has_init) return;
    p->type_scope = ac->type_id;
    p->lex.pos = ac->init.body_pos;
    p->lex.line = ac->init.body_line;
    p->lex.t = ac->init.body_tok;
    int iline = p->lex.t.line;
    unsigned nparams = 0;
    SwFunc *init = &ac->init;
    strcpy(init->name, "init");
    init->flat_arity = sw_signature(p, init->pnames, init->ptypes, &nparams,
                                    &init->ret_type, iline, init, ac->init_labels, 1);
    init->nparams = (int)nparams;
    int ret_type = init->ret_type;
    if (p->sig_has_result)
        sw_die(iline, "actor init cannot declare a return type");
    if (p->types[ret_type].kind == SW_T_EFFECT_RESULT &&
        (p->types[ret_type].ref & SW_ASYNC))
        sw_die(iline, "async actor initializers are unsupported");
    sw_actor_check_sig(p, ac, "init", &ac->init, iline);
    SwSave body = {p->lex.pos, p->lex.line, p->lex.t};
    ac->init.body_pos = body.pos;
    ac->init.body_line = body.line;
    ac->init.body_tok = body.t;
    for (SwInitializer *d = ac->delegating_inits; d; d = d->next) {
        p->lex.pos = d->signature.pos;
        p->lex.line = d->signature.line;
        p->lex.t = d->signature.t;
        unsigned n = 0;
        int ret;
        sw_signature(p, d->names, d->types, &n, &ret, d->signature.line, NULL, d->labels, 0);
        if (p->sig_inout_mask || p->sig_has_result)
            sw_die(d->signature.line, "invalid actor delegation signature");
        d->nparams = (int)n;
        if (d->nparams == init->nparams && !memcmp(d->labels, ac->init_labels, n * sizeof(d->labels[0])))
            sw_die(d->signature.line, "actor delegation requires distinct argument labels");
        for (SwInitializer *other = ac->delegating_inits; other != d; other = other->next)
            if (other->nparams == d->nparams && !memcmp(d->labels, other->labels, n * sizeof(d->labels[0])))
                sw_die(d->signature.line, "duplicate delegating actor initializer");
        sw_expect_sym(p, "{");
    }
    if (ac->ninstances && ac->has_init &&
        (ac->init.default_mask != (1u << ac->init.nparams) - 1 ||
         p->types[ac->init.ret_type].kind == SW_T_EFFECT_RESULT))
        sw_die(iline, "static actor instances require a nonthrowing zero-argument init");
}

/* Defer zero-argument constructors until all type names are known. */
static int sw_actor_empty_constructor(SwLexer look) {
    if (look.t.kind == SW_SYM && !strcmp(look.t.text, ":")) {
        sw_next(&look);
        if (look.t.kind != SW_ID) return 0;
        sw_next(&look);
    }
    if (look.t.kind != SW_SYM || strcmp(look.t.text, "=")) return 0;
    sw_next(&look);
    if (look.t.kind != SW_ID) return 0;
    sw_next(&look);
    if (look.t.kind != SW_SYM || strcmp(look.t.text, "(")) return 0;
    sw_next(&look);
    return look.t.kind == SW_SYM && !strcmp(look.t.text, ")");
}

/* The caller publishes an immutable reference per handle before sending init. */
static int sw_actor_constructor_field(SwiftParser *p, SwActor *ac, int line, int constructor) {
    if (g_cf.cli_flags & CLI_VERILOG) sw_die(line, "shared actor fields require a native target");
    int fi = ac->nfields;
    SwToken annotation = {0};
    if (sw_accept_sym(p, ":")) {
        annotation = p->lex.t;
        if (annotation.kind != SW_ID) sw_die(line, "expected a type name");
        SwSave site = {p->lex.pos, p->lex.line, p->lex.t};
        sw_next(&p->lex);
        if (!constructor && !(p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "="))) {
            ac->deferred_fields[fi] = site;
            sw_actor_shared_storage(p, ac, fi);
            return SW_TYPE_INVALID;
        }
    }
    sw_expect_sym(p, "=");
    if (p->lex.t.kind != SW_ID) sw_die(line, "expected a constructor name");
    if (annotation.kind && strcmp(annotation.text, p->lex.t.text))
        sw_die(line, "actor field initializer type mismatch");
    ac->deferred_fields[fi] = (SwSave){p->lex.pos, p->lex.line, p->lex.t};
    sw_next(&p->lex);
    sw_expect_sym(p, "(");
    sw_expect_sym(p, ")");
    if (!constructor) sw_actor_shared_storage(p, ac, fi);
    ac->has_default[fi] = 1;
    return SW_TYPE_INVALID;
}

static void sw_declare_actor_static(SwiftParser *p, SwActor *ac) {
    if (ac->nnested == SW_MAX_ACTOR_NESTED) sw_die(p->lex.line, "too many nested actor members");
    ac->nested[ac->nnested++] = (SwSave){p->lex.pos, p->lex.line, p->lex.t};
    sw_static_member(p, ac->type_id, ac->name, 1);
}

void sw_emit_actor_members(SwiftParser *p, SwActor *ac) {
    int outer = p->type_scope;
    for (int j = 0; j < ac->nnested; j++) {
        SwSave site = ac->nested[j];
        p->type_scope = ac->type_id;
        p->lex.pos = site.pos;
        p->lex.line = site.line;
        p->lex.t = site.t;
        if (!strcmp(site.t.text, "static")) sw_static_member(p, ac->type_id, ac->name, 0);
        else if (!strcmp(site.t.text, "class")) sw_class_functions(p);
        else sw_struct_functions(p);
    }
    p->type_scope = outer;
}

static void sw_actor_members(SwiftParser *p, SwActor *ac, int line, int extension) {
    int outer = p->type_scope;
    p->type_scope = ac->type_id;
    sw_expect_sym(p, "{");
    while (!(p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "}"))) {
        int setter = sw_member_access(p);
        int shared = p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "nonisolated");
        if (shared) {
            sw_next(&p->lex);
            if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "static")) {
                SwLexer look = p->lex;
                sw_next(&look);
                if (look.t.kind != SW_ID || strcmp(look.t.text, "func"))
                    sw_die(look.line, "expected nonisolated static func");
                sw_declare_actor_static(p, ac);
                continue;
            }
            if (p->lex.t.kind != SW_ID || strcmp(p->lex.t.text, "let"))
                sw_die(p->lex.t.line, "nonisolated actor fields require let");
        }
        if (p->lex.t.kind == SW_EOF)
            sw_die(line, "unterminated actor '%s'", ac->name);
        if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "static")) {
            SwLexer start = p->lex;
            sw_next(&p->lex);
            if (p->lex.t.kind == SW_ID && (!strcmp(p->lex.t.text, "func") || !strcmp(p->lex.t.text, "var"))) {
                p->lex = start;
                sw_declare_actor_static(p, ac);
                continue;
            }
            sw_expect_word(p, "let");
            SwToken member = p->lex.t;
            if (member.kind != SW_ID || strlen(member.text) >= 48)
                sw_die(member.line, "expected a static actor instance name");
            for (int i = 0; i < ac->ninstances; i++)
                if (!strcmp(ac->inst[i].static_name, member.text))
                    sw_die(member.line, "duplicate static constant '%s'", member.text);
            sw_next(&p->lex);
            if (sw_static_let(p, ac->type_id, member.text))
                sw_die(member.line, "duplicate static constant '%s'", member.text);
            SwLexer look = p->lex;
            if (look.t.kind == SW_SYM && !strcmp(look.t.text, ":")) {
                sw_next(&look);
                if (look.t.kind == SW_ID) sw_next(&look);
            }
            if (look.t.kind == SW_SYM && !strcmp(look.t.text, "=")) sw_next(&look);
            if (look.t.kind != SW_ID || strcmp(look.t.text, ac->name)) {
                p->lex = start;
                sw_declare_actor_static(p, ac);
                continue;
            }
            if (sw_accept_sym(p, ":")) sw_expect_word(p, ac->name);
            sw_expect_sym(p, "=");
            sw_expect_word(p, ac->name);
            sw_expect_sym(p, "(");
            sw_expect_sym(p, ")");
            (void)sw_accept_sym(p, ";");
            SwActorInstance *inst = sw_actor_reserve(p, ac, member.line);
            strcpy(inst->static_name, member.text);
            continue;
        }
        if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "typealias")) {
            sw_parse_typealias(p, &ac->naliases, ac->alias_names,
                               ac->alias_types, SW_MAX_TYPEALIASES);
            continue;
        }
        if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "final")) {
            sw_next(&p->lex);
            if (p->lex.t.kind != SW_ID || strcmp(p->lex.t.text, "class"))
                sw_die(p->lex.t.line, "expected class after final");
        }
        if (p->lex.t.kind == SW_ID && (!strcmp(p->lex.t.text, "class") ||
                                       !strcmp(p->lex.t.text, "struct"))) {
            int is_class = !strcmp(p->lex.t.text, "class");
            SwLexer look = p->lex;
            sw_next(&look);
            if (look.t.kind != SW_ID) sw_die(look.line, "expected a nested type name");
            SwToken name = look.t;
            sw_next(&look);
            if (look.t.kind == SW_SYM && !strcmp(look.t.text, "<")) {
                char nested[48];
                sw_static_name(nested, sizeof(nested), ac->name, &name);
                p->lex = look;
                sw_declare_generic_type(p, is_class ? 3 : 1, nested, name.line);
            } else {
                if (ac->nnested == SW_MAX_ACTOR_NESTED) sw_die(line, "too many nested actor types");
                ac->nested[ac->nnested++] = (SwSave){p->lex.pos, p->lex.line, p->lex.t};
                if (is_class) sw_class_def(p);
                else sw_struct_def(p);
            }
            continue;
        }
        if (p->lex.t.kind == SW_ID &&
            (!strcmp(p->lex.t.text, "var") || !strcmp(p->lex.t.text, "let"))) {
            int fline = p->lex.t.line;
            int is_let = !strcmp(p->lex.t.text, "let");
            sw_next(&p->lex);
            if (p->lex.t.kind != SW_ID)
                sw_die(fline, "expected a field name");
            char fname[48];
            snprintf(fname, sizeof(fname), "%s", p->lex.t.text);
            sw_next(&p->lex);
            if (ac->nfields == SW_MAX_ACTOR_FIELDS)
                sw_die(fline, "too many fields in actor '%s'", ac->name);
            if (sw_actor_field_index(ac, fname) >= 0 || sw_actor_method_index(ac, fname) >= 0)
                sw_die(fline, "duplicate field '%s'", fname);
            int constructor = !shared && sw_actor_empty_constructor(p->lex);
            int ftype = shared || constructor ? sw_actor_constructor_field(p, ac, fline, constructor)
                                              : sw_reference_field_type(p, NULL, ac, ac->nfields, fline, is_let);
            if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "{")) {
                if (is_let) sw_die(fline, "computed property requires var");
                if (setter != SW_SET_DEFAULT) sw_die(fline, "read-only property has no setter");
                if (ac->has_default[ac->nfields])
                    sw_die(fline, "computed property cannot have an initializer");
                if (ac->nmethods == SW_MAX_ACTOR_METHODS)
                    sw_die(fline, "too many methods in actor '%s'", ac->name);
                SwFunc *getter = &ac->methods[ac->nmethods++];
                sw_store_callable(getter, fname, 0, NULL, NULL, 0, ftype, 0);
                getter->is_getter = getter->has_result = 1;
                getter->body_pos = p->lex.pos;
                getter->body_line = p->lex.line;
                getter->body_tok = p->lex.t;
                sw_skip_block(p);
                (void)sw_accept_sym(p, ";");
                continue;
            }
            if (extension) sw_die(fline, "stored properties are not allowed in actor extensions");
            if (sw_is_array(p, ftype))
                sw_die(fline, "array fields are not in the S6a subset");
            if (sw_is_string(p, ftype) && (g_cf.cli_flags & CLI_VERILOG))
                sw_die(fline, "actor string fields require a native target");
            sw_check_actor_optional(p, ftype, fline);
            if (!is_let && sw_is_optional(p, ftype)) ac->has_default[ac->nfields] = 1;
            int fi = ac->nfields++;
            snprintf(ac->fields[fi].name, sizeof(ac->fields[fi].name), "%s", fname);
            ac->fields[fi].type = ftype;
            ac->fields[fi].is_let = is_let;
            (void)sw_accept_sym(p, ";");
        } else if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "init")) {
            if (extension) sw_die(line, "actor initializers in extensions are unsupported");
            int iline = p->lex.t.line;
            sw_next(&p->lex);
            SwSave signature = {p->lex.pos, p->lex.line, p->lex.t};
            sw_skip_actor_signature(p);
            SwLexer look = p->lex;
            sw_next(&look);
            int delegate = look.t.kind == SW_ID && !strcmp(look.t.text, "self");
            if (delegate) {
                sw_next(&look);
                delegate = look.t.kind == SW_SYM && !strcmp(look.t.text, ".");
                sw_next(&look);
                delegate = delegate && look.t.kind == SW_ID && !strcmp(look.t.text, "init");
            }
            if (delegate) {
                if (p->initializer_count == SW_MAX_STRUCTS) sw_die(iline, "too many initializers");
                SwInitializer *d = &p->initializers[p->initializer_count++];
                memset(d, 0, sizeof(*d));
                d->signature = signature;
                d->next = ac->delegating_inits;
                ac->delegating_inits = d;
                p->lex = look;
                sw_next(&p->lex);
                d->body = (SwSave){p->lex.pos, p->lex.line, p->lex.t};
                sw_skip_parameters(p);
                (void)sw_accept_sym(p, ";");
                sw_expect_sym(p, "}");
            } else {
                if (ac->has_init) sw_die(iline, "duplicate init in actor '%s'", ac->name);
                ac->has_init = 1;
                ac->init.body_pos = signature.pos;
                ac->init.body_line = signature.line;
                ac->init.body_tok = signature.t;
                sw_skip_block(p);
            }
            (void)sw_accept_sym(p, ";");
        } else if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "deinit")) {
            if (ac->deinit_body.line) sw_die(p->lex.t.line, "duplicate deinit in actor '%s'", ac->name);
            sw_next(&p->lex);
            ac->deinit_body = (SwSave){p->lex.pos, p->lex.line, p->lex.t};
            sw_skip_block(p);
            (void)sw_accept_sym(p, ";");
        } else if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "func")) {
            int mline = p->lex.t.line;
            sw_next(&p->lex);
            if (p->lex.t.kind != SW_ID)
                sw_die(mline, "expected an actor method name");
            char mname[48];
            cf_str_copy(mname, sizeof(mname), p->lex.t.text);
            sw_next(&p->lex);
            int generic = p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "<");
            if (sw_actor_field_index(ac, mname) >= 0)
                sw_die(mline, "duplicate actor method '%s'", mname);
            for (int i = 0; i < ac->nmethods; i++) {
                SwFunc *other = &ac->methods[i];
                if (!strcmp(other->name, mname) && (other->is_getter || (other->is_generic && generic)))
                    sw_die(mline, "duplicate actor method '%s'", mname);
            }
            if (ac->nmethods == SW_MAX_ACTOR_METHODS)
                sw_die(mline, "too many methods in actor '%s'", ac->name);
            SwFunc *m = &ac->methods[ac->nmethods++];
            if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "<")) {
                strcpy(m->name, mname);
                m->is_generic = 1;
                m->body_pos = p->lex.pos;
                m->body_line = p->lex.line;
                m->body_tok = p->lex.t;
                sw_parse_generic_skip(p);
                continue;
            }
            strcpy(m->name, mname);
            m->body_pos = p->lex.pos;
            m->body_line = p->lex.line;
            m->body_tok = p->lex.t;
            sw_skip_parameters(p);
            sw_parse_generic_skip(p);
        } else {
            sw_die(p->lex.t.line,
                   "expected a field, init or func in actor '%s'", ac->name);
        }
    }
    sw_expect_sym(p, "}");
    (void)sw_accept_sym(p, ";");
    p->type_scope = outer;
    /* Static handles occupy the prefix before ordinary construction sites. */
    ac->next_construct = ac->ninstances;
}

void sw_actor_def(SwiftParser *p) {
    int line = p->lex.t.line;
    if (!(g_cf.cli_flags & CLI_VERILOG) &&
        (g_cf.target_arch != HOST_ARCH || g_cf.target_os != HOST_OS))
        sw_die(line, "actors are only supported for native host and --verilog targets in S5b");
    sw_next(&p->lex);                       /* actor */
    if (p->lex.t.kind != SW_ID) sw_die(line, "expected an actor name");
    if (p->actor_count == SW_MAX_ACTORS)
        sw_die(line, "at most %d actors are supported", SW_MAX_ACTORS);
    char aname[48];
    cf_str_copy(aname, sizeof(aname), p->lex.t.text);
    if (sw_actor_find(p, aname) || sw_struct_find(p, aname) ||
        sw_enum_find(p, aname) || sw_class_find(p, aname) ||
        sw_protocol_find(p, aname))
        sw_die(line, "duplicate type '%s'", aname);
    if (p->actor_count == 0) {
        if (g_cf.core_count >= MAX_CORES)
            sw_die(line, "too many functions for actor dispatch");
        p->actor_dispatch_core = (int)g_cf.core_count++;
        p->actor_reply_off = sw_actor_mailbox_alloc(p, "reply", SW_REPLY_DEPTH);
        p->actor_reply_ready = 1;
    }
    int idx = p->actor_count;
    SwActor *ac = &p->actors[idx];
    memset(ac, 0, sizeof(*ac));
    snprintf(ac->name, sizeof(ac->name), "%s", aname);
    ac->type_id = sw_type_intern(p, SW_T_ACTOR, idx, 0);
    p->actor_count++;
    sw_next(&p->lex);
    sw_reject_generic_suffix(p, "types", p->lex.t.line);
    if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, ":"))
        sw_die(p->lex.t.line, "actor inheritance/protocol conformance is not in the S5b subset");
    sw_actor_members(p, ac, line, 0);
    for (int i = 0; !ac->has_init && i < ac->nfields; i++)
        if (!ac->has_default[i])
            sw_die(line, "actor '%s' requires an explicit init", ac->name);
}



void sw_expect_word(SwiftParser *p, const char *word) {
    if (p->lex.t.kind != SW_ID || strcmp(p->lex.t.text, word))
        sw_die(p->lex.t.line, "expected '%s', found '%s'", word, p->lex.t.text);
    sw_next(&p->lex);
}

/* A compilation unit has one visibility domain. */
/* Version-list availability is declaration metadata. Keep unavailable
 * declarations and the long form out of this path. */
static int sw_declaration_metadata(SwiftParser *p) {
    if (p->lex.t.kind != SW_SYM || strcmp(p->lex.t.text, "@")) return 0;
    SwLexer look = p->lex;
    sw_next(&look);
    if (look.t.kind == SW_ID && !strcmp(look.t.text, "inline")) {
        p->lex = look;
        sw_next(&p->lex);
        sw_expect_sym(p, "(");
        if (p->lex.t.kind != SW_ID || (strcmp(p->lex.t.text, "__always") && strcmp(p->lex.t.text, "never")))
            sw_die(p->lex.t.line, "expected __always or never in @inline");
        sw_next(&p->lex);
        sw_expect_sym(p, ")");
        return 1;
    }
    if (look.t.kind == SW_ID && !strcmp(look.t.text, "_spi")) {
        p->lex = look;
        sw_next(&p->lex);
        sw_expect_sym(p, "(");
        if (p->lex.t.kind != SW_ID) sw_die(p->lex.t.line, "expected SPI group name");
        sw_next(&p->lex);
        sw_expect_sym(p, ")");
        return 1;
    }
    /* The combined unit has no separate serialized inline bodies. */
    if (look.t.kind == SW_ID && (!strcmp(look.t.text, "usableFromInline") ||
        !strcmp(look.t.text, "inlinable") || !strcmp(look.t.text, "preconcurrency") ||
        !strcmp(look.t.text, "frozen"))) {
        sw_next(&look);
        p->lex = look;
        return 1;
    }
    if (look.t.kind != SW_ID || strcmp(look.t.text, "available")) return 0;
    sw_next(&look);
    if (look.t.kind != SW_SYM || strcmp(look.t.text, "(")) return 0;
    sw_next(&look);
    if (look.t.kind == SW_SYM && !strcmp(look.t.text, "*")) {
        sw_next(&look);
        if (look.t.kind != SW_SYM || strcmp(look.t.text, ",")) return 0;
        sw_next(&look);
        if (look.t.kind != SW_ID || strcmp(look.t.text, "deprecated")) return 0;
        sw_next(&look);
        if (look.t.kind == SW_SYM && !strcmp(look.t.text, ",")) {
            sw_next(&look);
            if (look.t.kind != SW_ID || strcmp(look.t.text, "message")) return 0;
            sw_next(&look);
            if (look.t.kind != SW_SYM || strcmp(look.t.text, ":")) return 0;
            sw_next(&look);
            if (look.t.kind != SW_STR || look.t.interp) return 0;
            sw_next(&look);
        }
        if (look.t.kind != SW_SYM || strcmp(look.t.text, ")")) return 0;
        sw_next(&look);
        p->lex = look;
        return 1;
    }
    if (look.t.kind != SW_ID) return 0;
    do {
        sw_next(&look);
        if (look.t.kind != SW_INT && look.t.kind != SW_DOUBLE) return 0;
        sw_next(&look);
        if (look.t.kind == SW_SYM && !strcmp(look.t.text, ".")) {
            sw_next(&look);
            if (look.t.kind != SW_INT) return 0;
            sw_next(&look);
        }
        if (look.t.kind != SW_SYM || strcmp(look.t.text, ",")) return 0;
        sw_next(&look);
    } while (look.t.kind == SW_ID);
    if (look.t.kind != SW_SYM || strcmp(look.t.text, "*")) return 0;
    sw_next(&look);
    if (look.t.kind != SW_SYM || strcmp(look.t.text, ")")) return 0;
    sw_next(&look);
    p->lex = look;
    return 1;
}

void sw_access_modifier(SwiftParser *p) {
    while (sw_declaration_metadata(p)) {}
    /* Unused call results do not produce diagnostics in CFabric. */
    int discardable = 0;
    if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "@")) {
        SwLexer look = p->lex;
        sw_next(&look);
        if (look.t.kind == SW_ID && !strcmp(look.t.text, "discardableResult")) {
            discardable = 1;
            sw_next(&look);
            p->lex = look;
            while (sw_declaration_metadata(p)) {}
        }
    }
    if (!discardable && p->lex.t.kind != SW_ID) return;
    const char *word = p->lex.t.text;
    /* package is contextual. Leave calls and assignments to a variable
     * named package for the ordinary expression parser. */
    if (!strcmp(word, "package") || !strcmp(word, "open")) {
        SwLexer look = p->lex;
        sw_next(&look);
        if (look.t.kind == SW_ID) p->lex = look;
    } else if (!strcmp(word, "public") || !strcmp(word, "internal") ||
        !strcmp(word, "private") || !strcmp(word, "fileprivate")) {
        sw_next(&p->lex);
        if (p->lex.t.kind != SW_ID)
            sw_die(p->lex.t.line, "expected declaration after access modifier");
    }
    /* Arrays already break recursive layout. Direct recursion still
     * requires boxing and is rejected by the layout pass. */
    if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "indirect")) {
        SwLexer look = p->lex;
        sw_next(&look);
        if (look.t.kind == SW_ID && (!strcmp(look.t.text, "enum") || !strcmp(look.t.text, "case")))
            p->lex = look;
    }
    if (discardable) {
        SwLexer look = p->lex;
        while (look.t.kind == SW_ID && (!strcmp(look.t.text, "mutating") || !strcmp(look.t.text, "static") ||
               !strcmp(look.t.text, "override") || !strcmp(look.t.text, "nonisolated") || !strcmp(look.t.text, "final")))
            sw_next(&look);
        if (look.t.kind != SW_ID || (strcmp(look.t.text, "func") && strcmp(look.t.text, "init")))
            sw_die(look.t.line, "@discardableResult requires a function or initializer");
    }
}

static int sw_symbol_type(SwiftParser *p) {
    if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "UnsafePointer")) {
        sw_next(&p->lex);
        sw_expect_sym(p, "<");
        sw_expect_word(p, "CChar");
        sw_expect_sym(p, ">");
        return sw_type_intern(p, SW_T_C_POINTER, 0, sw_type_intern(p, SW_T_C_CHAR, 0, 0));
    }
    if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "mode_t")) {
        sw_next(&p->lex);
        return sw_type_intern(p, SW_T_UINT16, 0, 0);
    }
    int type = sw_parse_type(p);
    if (type != SW_TYPE_INT && p->types[type].kind != SW_T_INT32 && p->types[type].kind != SW_T_UINT16)
        sw_die(p->lex.line, "unsupported native symbol type");
    return type;
}

static int sw_native_type(SwiftParser *p) {
    if (p->lex.t.kind == SW_ID && cf_target_darwin() &&
        ((p->imports_notifications && !strcmp(p->lex.t.text, "UNUserNotificationCenter")) ||
         (p->imports_foundation && (!strcmp(p->lex.t.text, "FileManager") ||
                                    !strcmp(p->lex.t.text, "UserDefaults"))))) {
        int type = sw_named_type(p, p->lex.t.text);
        sw_next(&p->lex);
        return type;
    }
    if (p->imports_foundation && p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "NSString")) {
        sw_next(&p->lex);
        return sw_type_intern(p, SW_T_NSSTRING, 0, 0);
    }
    sw_expect_word(p, "Int");
    return SW_TYPE_INT;
}

static void sw_appkit_flags(SwiftParser *p, const char *source, const char *const *members,
                            int count, int shift, int line) {
    SwLexer saved = p->lex;
    p->lex = (SwLexer){.line = 1, .src = source};
    sw_next(&p->lex);
    sw_struct_def(p);
    p->lex = saved;
    SwStruct *flags = &p->structs[p->struct_count - 1];
    flags->option_set = 1;
    for (int i = 0; i < count; i++) {
        if (p->nstatic_lets >= SW_MAX_STATIC_LETS) sw_die(line, "too many static constants");
        SwStaticLet *item = &p->static_lets[p->nstatic_lets++];
        item->owner = item->type = flags->type_id;
        strcpy(item->name, members[i]);
        item->literal = (SwToken){.kind = SW_INT, .line = line,
            .value = !strcmp(members[i], "deviceIndependentFlagsMask") ? 0xffff0000U : 1U << (shift + i)};
    }
}

/* The macOS UNAuthorizationStatus cases have consecutive NSInteger
 * values starting at zero. The ephemeral case is unavailable on macOS. */
static void sw_import_notifications(SwiftParser *p) {
    if (p->imports_notifications) return;
    p->imports_notifications = 1;
    SwLexer saved = p->lex;
    p->lex = (SwLexer){.line = saved.line,
        .src = "enum UNAuthorizationStatus: Int { case notDetermined, denied, authorized, provisional } "
               "struct UNNotificationContent { let title: String; let userInfo: [String: Any] } "
               "struct UNNotificationRequest { let identifier: String; let content: UNNotificationContent } "
               "struct UNNotification { let request: UNNotificationRequest }"};
    sw_next(&p->lex);
    sw_enum_def(p);
    while (p->lex.t.kind == SW_ID) sw_struct_def(p);
    p->lex = saved;
}

/* Bodyless declarations must be consumed in every top-level scan. */
int sw_native_decl(SwiftParser *p, int declare) {
    int isolated = 0, observable = 0, main_line = 0, dynamic = 0;
    while (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "@")) {
        if (sw_declaration_metadata(p)) continue;
        SwLexer look = p->lex;
        sw_next(&look);
        if (look.t.kind != SW_ID) break;
        /* A universally unavailable extension provides no usable
         * conformance or members to any caller in this compilation. */
        if (!strcmp(look.t.text, "available") && !isolated && !dynamic && !observable) {
            SwLexer saved = p->lex;
            p->lex = look;
            sw_next(&p->lex);
            if (sw_accept_sym(p, "(") && sw_accept_sym(p, "*") && sw_accept_sym(p, ",") &&
                p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "unavailable")) {
                sw_next(&p->lex);
                if (sw_accept_sym(p, ")") && p->lex.t.kind == SW_ID &&
                    !strcmp(p->lex.t.text, "extension")) {
                    sw_skip_definition(p);
                    return 1;
                }
            }
            p->lex = saved;
        }
        /* All inputs in this compilation share import visibility. Reuse
         * ordinary module resolution and still reject missing imports. */
        if ((!strcmp(look.t.text, "_exported") || !strcmp(look.t.text, "_implementationOnly")) &&
            !isolated && !dynamic && !observable) {
            const char *attribute = !strcmp(look.t.text, "_exported") ? "_exported" : "_implementationOnly";
            sw_next(&look);
            if (look.t.kind != SW_ID || strcmp(look.t.text, "import"))
                sw_die(look.t.line, "@%s requires an import", attribute);
            p->lex = look;
            break;
        }
        if (!strcmp(look.t.text, "MainActor") && !isolated) isolated = 1;
        else if (!strcmp(look.t.text, "dynamicMemberLookup") && !dynamic) dynamic = 1;
        else if (!strcmp(look.t.text, "Observable") && !observable && p->imports_observation)
            observable = 1;
        else if (!strcmp(look.t.text, "main") && !isolated && !observable)
            main_line = look.t.line;
        else break;
        p->lex = look;
        sw_next(&p->lex);
        if (main_line) break;
    }
    int internal = p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "internal");
    sw_access_modifier(p);
    if (declare && internal && p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "enum"))
        p->internal_enum_line = p->lex.t.line;
    if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "final")) {
        SwLexer look = p->lex;
        sw_next(&look);
        if (look.t.kind == SW_ID && !strcmp(look.t.text, "class")) {
            p->lex = look;
            if (declare && !sw_current_def_is_generic_type(p)) p->final_class = 1;
        }
    }
    if (dynamic) {
        if (p->lex.t.kind != SW_ID || strcmp(p->lex.t.text, "struct") || sw_current_def_is_generic_type(p))
            sw_die(p->lex.line, "@dynamicMemberLookup requires a non-generic struct");
        if (declare) p->dynamic_lookup = 1;
    }
    if (isolated && !observable && p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "struct") &&
        !sw_current_def_is_generic_type(p) && !(g_cf.cli_flags & CLI_VERILOG)) {
        if (declare) p->main_actor_struct = 1;
        return 0;
    }
    if (isolated && !observable && p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "enum") &&
        !sw_current_def_is_generic_type(p) && !(g_cf.cli_flags & CLI_VERILOG)) {
        if (declare) p->main_actor_enum = 1;
        return 0;
    }
    if (isolated && !observable && p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "protocol") &&
        !(g_cf.cli_flags & CLI_VERILOG)) {
        if (declare) p->main_actor_protocol = 1;
        return 0;
    }
    if (isolated && !observable && p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "extension") &&
        !(g_cf.cli_flags & CLI_VERILOG)) {
        if (declare && p->plain_extension_count < SW_MAX_FUNCS)
            p->extension_main_actor[p->plain_extension_count] = 1;
        return 0;
    }
    if (isolated || observable) {
        if (p->lex.t.kind != SW_ID || strcmp(p->lex.t.text, "class") ||
            sw_current_def_is_generic_type(p) || (g_cf.cli_flags & CLI_VERILOG))
            sw_die(p->lex.line, "%s requires a native non-generic class", observable ? "@Observable" : "@MainActor");
        if (declare) {
            p->main_actor_class = isolated;
            p->observable_class = observable;
        }
        return 0;
    }
    if (!main_line && p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "typealias")) {
        sw_parse_typealias(p, declare ? &p->module_alias_count : NULL,
                           p->module_alias_names, p->module_alias_types, SW_MAX_MODULE_ALIASES);
        return 1;
    }
    if (main_line) {
        /* Leave the type itself to the ordinary declaration and body passes. */
        if (declare) {
            if (p->entry_line) sw_die(main_line, "multiple @main declarations");
            SwLexer look = p->lex;
            if (look.t.kind != SW_ID || (strcmp(look.t.text, "enum") &&
                strcmp(look.t.text, "struct") && strcmp(look.t.text, "class")))
                sw_die(main_line, "@main requires an enum, struct or class");
            sw_next(&look);
            if (look.t.kind != SW_ID || strlen(look.t.text) >= 48)
                sw_die(main_line, "expected an @main type name of at most 47 characters");
            p->entry_line = main_line;
            snprintf(p->entry_name, sizeof(p->entry_name), "%s.main", look.t.text);
        }
        return 0;
    }
    if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "import")) {
        sw_next(&p->lex);
        int scoped = p->lex.t.kind == SW_ID && sw_import_kind(p->lex.t.text);
        if (scoped) sw_next(&p->lex);
        if (p->lex.t.kind != SW_ID)
            sw_die(p->lex.t.line, "expected a module name after 'import'");
        const char *module = p->lex.t.text;
        if (cf_target_darwin() && !strcmp(module, "Carbon") && !scoped) {
            sw_next(&p->lex);
            sw_expect_sym(p, ".");
            if (p->lex.t.kind != SW_ID || strcmp(p->lex.t.text, "HIToolbox"))
                sw_die(p->lex.t.line, "expected Carbon.HIToolbox");
            p->imports_hitoolbox = 1;
        }
        else if (cf_target_darwin() && !strcmp(module, "os")) {
            p->imports_os = p->has_deinit = 1;
            SwLexer look = p->lex;
            sw_next(&look);
            if (!scoped && look.t.kind == SW_SYM && !strcmp(look.t.text, ".")) {
                sw_next(&look);
                if (look.t.kind != SW_ID || strcmp(look.t.text, "log")) sw_die(look.line, "expected os.log");
                p->lex = look;
            }
        }
        else if (cf_target_darwin() && (!strcmp(module, "Metal") || !strcmp(module, "MetalKit"))) {
            if (!strcmp(module, "MetalKit")) p->imports_metalkit = 1;
            if (!p->imports_metal) {
                p->imports_metal = p->imports_foundation = p->has_deinit = 1;
                SwLexer saved = p->lex;
                p->lex = (SwLexer){.line = saved.line, .src =
                    "enum MTLPixelFormat: Int { case r8Unorm = 10, bgra8Unorm = 80, rgba8Unorm = 70 }"};
                sw_next(&p->lex);
                sw_enum_def(p);
                SwEnum *format = &p->enums[p->enum_count - 1];
                for (int i = 0; i < format->ncases; i++)
                    format->cases[i].value = (int)format->cases[i].raw_bits;
                p->lex = saved;
            }
        }
        else if (cf_target_darwin() && (!strcmp(module, "CoreVideo") || !strcmp(module, "QuartzCore") || !strcmp(module, "AppKit") ||
                                   !strcmp(module, "CoreGraphics") ||
                                   !strcmp(module, "CoreText"))) {
            if (!strcmp(module, "CoreVideo")) p->imports_corevideo = 1;
            if (!strcmp(module, "QuartzCore")) p->imports_quartzcore = 1;
            if (!strcmp(module, "CoreText")) p->imports_coretext = 1;
            if (!strcmp(module, "AppKit") && !p->imports_appkit) {
                p->imports_appkit = 1;
                SwLexer saved = p->lex;
                p->lex = (SwLexer){.line = saved.line, .src = "enum NSScrollerStyle: Int { case legacy, overlay }"};
                sw_next(&p->lex);
                sw_enum_def(p);
                strcpy(p->enums[p->enum_count - 1].name, "NSScroller.Style");
                p->lex = (SwLexer){.line = 1, .src =
                    "struct NSModalResponse: Equatable { let rawValue: Int }"};
                sw_next(&p->lex);
                sw_struct_def(p);
                static const struct { const char *name; int value; } responses[] = {
                    {"OK", 1}, {"cancel", 0}, {"stop", -1000}, {"abort", -1001}, {"continue", -1002},
                    {"alertFirstButtonReturn", 1000}, {"alertSecondButtonReturn", 1001}, {"alertThirdButtonReturn", 1002}
                };
                for (size_t i = 0; i < sizeof(responses) / sizeof(*responses); i++) {
                    if (p->nstatic_lets >= SW_MAX_STATIC_LETS) sw_die(saved.line, "too many static constants");
                    SwStaticLet *item = &p->static_lets[p->nstatic_lets++];
                    item->owner = item->type = p->structs[p->struct_count - 1].type_id;
                    strcpy(item->name, responses[i].name);
                    item->literal = (SwToken){.kind = SW_INT, .line = saved.line, .value = responses[i].value};
                }
                p->lex = (SwLexer){.line = 1, .src =
                    "struct NSWindowStyleMask: Equatable { let rawValue: UInt }"};
                sw_next(&p->lex);
                sw_struct_def(p);
                SwStruct *style = &p->structs[p->struct_count - 1];
                style->option_set = 1;
                p->lex = (SwLexer){.line = 1, .src =
                    "struct NSWindowLevel: Equatable { let rawValue: Int }"};
                sw_next(&p->lex);
                sw_struct_def(p);
                int level = p->structs[p->struct_count - 1].type_id;
                static const struct { const char *name; int bits; } masks[] = {
                    {"borderless", 0}, {"titled", 1}, {"closable", 2}, {"miniaturizable", 4},
                    {"resizable", 8}, {"unifiedTitleAndToolbar", 4096}, {"fullScreen", 16384},
                    {"fullSizeContentView", 32768}
                };
                for (size_t i = 0; i < sizeof(masks) / sizeof(*masks); i++) {
                    if (p->nstatic_lets >= SW_MAX_STATIC_LETS) sw_die(saved.line, "too many static constants");
                    SwStaticLet *item = &p->static_lets[p->nstatic_lets++];
                    item->owner = item->type = style->type_id;
                    strcpy(item->name, masks[i].name);
                    item->literal = (SwToken){.kind = SW_INT, .line = saved.line, .value = masks[i].bits};
                }
                for (int i = 0; i < 2; i++) {
                    if (p->nstatic_lets >= SW_MAX_STATIC_LETS) sw_die(saved.line, "too many static constants");
                    SwStaticLet *item = &p->static_lets[p->nstatic_lets++];
                    item->owner = item->type = level;
                    strcpy(item->name, i ? "floating" : "normal");
                    item->literal = (SwToken){.kind = SW_INT, .line = saved.line, .value = i ? 3 : 0};
                }
                static const char *const operations[] = {"copy", "link", "generic", "private", "move", "delete"};
                static const char *const phases[] = {"began", "stationary", "changed", "ended", "cancelled", "mayBegin"};
                static const char *const modifiers[] = {
                    "capsLock", "shift", "control", "option", "command", "numericPad",
                    "help", "function", "deviceIndependentFlagsMask"
                };
                sw_appkit_flags(p, "struct NSDragOperation: Equatable { let rawValue: UInt }",
                                operations, 6, 0, saved.line);
                sw_appkit_flags(p, "struct NSEventPhase: Equatable { let rawValue: UInt }",
                                phases, 6, 0, saved.line);
                sw_appkit_flags(p, "struct NSEventModifierFlags: Equatable { let rawValue: UInt }",
                                modifiers, 9, 16, saved.line);
                p->lex = saved;
            }
            p->imports_foundation = 1;
            if (!p->imports_graphics) {
                p->imports_graphics = 1;
                SwLexer saved = p->lex;
                p->lex = (SwLexer){.line = 1, .src =
                    "struct CGPoint: Equatable { var x: Double; var y: Double } "
                    "struct CGSize: Equatable { var width: Double; var height: Double } "
                    "struct CGRect: Equatable { var origin: CGPoint; var size: CGSize }"};
                sw_next(&p->lex);
                while (p->lex.t.kind != SW_EOF) sw_struct_def(p);
                p->lex = saved;
            }
        }
        else if (cf_target_darwin() && !strcmp(module, "UniformTypeIdentifiers"))
            p->imports_uniform_types = p->imports_foundation = 1;
        else if (cf_target_darwin() && !strcmp(module, "Foundation"))
            p->imports_foundation = 1;
        else if (cf_target_darwin() && !strcmp(module, "Darwin"))
            p->imports_darwin = 1;
        else if (cf_target_darwin() && !strcmp(module, "Dispatch"))
            p->imports_dispatch = 1;
        else if (cf_target_darwin() && !strcmp(module, "Observation")) {
            /* In a closed program without tracking calls the registrar has
             * no readers. Preserve Observable conformance and ordinary storage. */
            if (!p->imports_observation) {
                SwLexer saved = p->lex;
                p->lex = (SwLexer){.line = saved.line, .src = "protocol Observable {}"};
                sw_next(&p->lex);
                sw_protocol_def(p);
                p->lex = saved;
                p->imports_observation = 1;
            }
        } else if (cf_target_darwin() && !strcmp(module, "Security"))
            p->imports_security = 1;
        else if (cf_target_darwin() && !strcmp(module, "IOKit")) {
            sw_next(&p->lex);
            sw_expect_sym(p, ".");
            if (p->lex.t.kind != SW_ID || strcmp(p->lex.t.text, "pwr_mgt"))
                sw_die(p->lex.t.line, "expected IOKit.pwr_mgt");
            p->imports_power = 1;
        } else if (cf_target_darwin() && !strcmp(module, "UserNotifications"))
            sw_import_notifications(p);
        else if (!sw_source_module(module) && !sw_import_c_module(p, module, p->lex.t.line))
            sw_die(p->lex.t.line, "unsupported Swift module '%s' for this target", module);
        sw_next(&p->lex);
        if (scoped) {
            sw_expect_sym(p, ".");
            if (p->lex.t.kind != SW_ID) sw_die(p->lex.t.line, "expected imported declaration name");
            sw_next(&p->lex);
        }
        (void)sw_accept_sym(p, ";");
        return 1;
    }
    if (!sw_accept_sym(p, "@")) return 0;
    int line = p->lex.t.line;
    char symbol[96] = {0};
    if (cf_target_darwin() && p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "_silgen_name")) {
        sw_next(&p->lex);
        sw_expect_sym(p, "(");
        SwToken token = p->lex.t;
        if (token.kind != SW_STR || token.interp || token.value <= 0 ||
            token.value >= (int)sizeof(symbol) || strlen(token.text) != (size_t)token.value ||
            !sw_is_id_start(token.text[0]))
            sw_die(line, "expected a native symbol name");
        for (int i = 1; i < token.value; i++)
            if (!sw_is_id(token.text[i])) sw_die(line, "invalid native symbol name");
        strcpy(symbol, token.text);
        sw_next(&p->lex);
        sw_expect_sym(p, ")");
        sw_access_modifier(p);
    } else {
        sw_expect_word(p, "_extern");
        sw_expect_sym(p, "(");
        sw_expect_word(p, "c");
        sw_expect_sym(p, ")");
    }
    sw_expect_word(p, "func");
    SwFunc fn = {.is_extern = 1, .ret_type = SW_TYPE_INT};
    if (p->lex.t.kind != SW_ID || strlen(p->lex.t.text) >= sizeof(fn.name))
        sw_die(line, "expected a C function name of at most 47 characters");
    strcpy(fn.name, p->lex.t.text);
    sw_next(&p->lex);
    sw_expect_sym(p, "(");
    if (!sw_accept_sym(p, ")")) {
        do {
            if (fn.nparams == 16 || fn.nparams == MAX_CALL_ARGS)
                sw_die(line, "too many C parameters");
            sw_expect_word(p, "_");
            if (p->lex.t.kind != SW_ID) sw_die(line, "expected a parameter name");
            sw_next(&p->lex);
            sw_expect_sym(p, ":");
            fn.ptypes[fn.nparams++] = symbol[0] ? sw_symbol_type(p) : sw_native_type(p);
        } while (sw_accept_sym(p, ","));
        sw_expect_sym(p, ")");
    }
    sw_expect_sym(p, "->");
    fn.ret_type = symbol[0] ? sw_symbol_type(p) : sw_native_type(p);
    if (sw_accept_sym(p, "{")) sw_die(line, "C declarations cannot have a body");
    (void)sw_accept_sym(p, ";");
    if (declare) {
        if (!strcmp(fn.name, "main") || sw_func(p, fn.name) || sw_generic(p, fn.name))
            sw_die(line, "duplicate function '%s'", fn.name);
        if (p->func_count == SW_MAX_FUNCS) sw_die(line, "too many functions (limit %d)", SW_MAX_FUNCS);
        fn.flat_arity = fn.nparams;
        strcpy(p->extern_names[p->func_count], symbol);
        p->funcs[p->func_count++] = fn;
    }
    return 1;
}

static SwToken sw_function_name(SwiftParser *p, const char *owner) {
    SwToken name = p->lex.t;
    int record = sw_is_struct(p, p->type_scope);
    if (name.kind != SW_ID && !(owner && (record || sw_is_enum(p, p->type_scope) || sw_is_class(p, p->type_scope)) &&
        !strcmp(owner, sw_scope_name(p)) && name.kind == SW_SYM &&
        (!strcmp(name.text, "==") || (record && (!strcmp(name.text, "<") || !strcmp(name.text, "~="))))))
        sw_die(name.line, "expected a function name");
    if (owner) sw_static_name(name.text, sizeof(name.text), owner, &p->lex.t);
    return name;
}

void sw_declare_function(SwiftParser *p, const char *owner) {
    int line = p->lex.t.line;
    int getter = owner && !strcmp(p->lex.t.text, "var");
    sw_next(&p->lex);                       /* func or static var */
    if (getter && p->lex.t.kind != SW_ID) sw_die(line, "expected a static property name");
    SwToken name = sw_function_name(p, owner);
    if (!owner && sw_generic(p, name.text))
        sw_die(line, "duplicate function '%s'", name.text);
    sw_next(&p->lex);
    if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "<")) {
        if (!owner && sw_func(p, name.text)) sw_die(line, "duplicate function '%s'", name.text);
        sw_declare_generic_function(p, name, line);
        return;
    }
    if (p->func_count == SW_MAX_FUNCS) sw_die(line, "too many functions (limit %d)", SW_MAX_FUNCS);
    SwFunc *f = &p->funcs[p->func_count];
    memset(f, 0, sizeof(*f));
    snprintf(f->name, sizeof(f->name), "%s", name.text);
    if (g_cf.core_count >= MAX_CORES) sw_die(line, "too many function cores");
    f->core = g_cf.core_count++;
    if (name.kind == SW_SYM && sw_is_class(p, p->type_scope)) {
        SwClass *cd = &p->classes[p->types[p->type_scope].ref];
        if (cd->equality_core) sw_die(line, "duplicate equality operator in class '%s'", cd->name);
        cd->equality_core = f->core;
    } else if (name.kind == SW_SYM && sw_is_enum(p, p->type_scope)) {
        SwEnum *en = &p->enums[p->types[p->type_scope].ref];
        if (en->equality_core) sw_die(line, "duplicate equality operator in enum '%s'", en->name);
        en->equality_core = f->core;
    } else if (name.kind == SW_SYM) {
        SwStruct *sd = &p->structs[p->types[p->type_scope].ref];
        if (!strcmp(strrchr(name.text, '.') + 1, "<")) sd->less_core = f->core;
        else if (!strcmp(strrchr(name.text, '.') + 1, "~=")) sd->array_pattern_core = f->core;
        /* Resolve == after parsing the right operand's type. */
    }
    p->function_signatures[p->func_count] = (SwSave){p->lex.pos, p->lex.line, p->lex.t};
    p->function_param_pos[p->func_count] = p->lex.pos;
    p->function_scopes[p->func_count++] = p->type_scope;
    f->is_getter = getter;
    if (getter) sw_expect_sym(p, ":");
    else sw_skip_parameters(p);
    while (p->lex.t.kind != SW_EOF && !(p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "{"))) {
        if (getter && p->lex.t.kind == SW_SYM && (!strcmp(p->lex.t.text, "=") || !strcmp(p->lex.t.text, "}")))
            sw_die(line, "stored static var is unsupported");
        sw_next(&p->lex);
    }
    sw_skip_block(p);
    (void)sw_accept_sym(p, ";");
}



static void sw_bind_inout(SwiftParser *p, SwVar *v, int line) {
    v->is_inout = v->is_var = 1;
    /* Array elements are already shared. Only the live count changes.
     * Struct parameters use copy-in/copy-out for their entire layout. */
    int first = sw_is_array(p, v->type) ? 1 : 0;
    if (!v->n) sw_die(line, "empty inout struct is unsupported");
    if (p->ninout_count + v->n - first > SW_RETBUF_WORDS)
        sw_die(line, "inout write-back exceeds the return buffer");
    for (int j = first; j < v->n; j++)
        p->inout_slots[p->ninout_count++] = v->slots[j];
}

static int sw_bind_slots(SwiftParser *p, SwVar *v, int slot, int indirect) {
    if (!indirect) {
        for (int j = 0; j < v->n; j++) v->slots[j] = (unsigned)slot++;
        return slot;
    }
    uint16_t address = sw_read_slot(slot);
    for (int j = 0; j < v->n; j++) {
        v->slots[j] = sw_new_slot(p->core);
        sw_write_slot(v->slots[j], sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), address,
                                          WIRE_NONE, WIRE_NONE, j * 8));
    }
    return slot + 1;
}

static int sw_bind_value_slots(SwiftParser *p, SwVar *v, int slot) {
    return sw_bind_slots(p, v, slot, sw_indirect_value(v->n));
}

static void sw_emit_function_body(SwiftParser *p, const char *func_name,
                                       const char *core_name, unsigned core_id,
                                       char params[][48], int ptypes[],
                                       unsigned nparams, int ret_type, int flat,
                                       unsigned inout_mask, int has_result, int line, SwInitializer *initializer, int expression, int c_callback) {
    if (sw_type_nvals(p, ret_type) > 1) sw_ensure_retbuf(p);
    IPCore *core = &g_cf.cores[core_id];
    cf_reset_core(core);
    snprintf(core->name, sizeof(core->name), "%s", core_name);
    if (!strcmp(func_name, "main"))
        sw_die(line, "define functions other than main; top-level code is the entry");
    core->is_defined = true;
    core->is_static = true;
    core->ret_type = (CType){.base = TY_I64};
    core->num_params = (uint8_t)flat;
    core->param_offset = cf_reserve_param_types((uint8_t)flat);
    for (int i = 0; i < flat; i++)
        g_cf.param_types[core->param_offset + i] = (CType){.base = TY_I64};
    for (int i = 0; i < flat; i++) (void)sw_new_slot(core);

    IPCore *saved_core = p->core;
    unsigned saved_vars = p->var_count;
    int saved_ret = p->cur_ret_type;
    int saved_top = p->in_top_level;
    int saved_val = p->in_value_method;
    int saved_mut = p->in_mutating_method;
    int saved_actor = p->in_actor_method;
    int saved_ninout = p->ninout_count;
    p->core = core;
    p->var_count = 0;
    p->cur_ret_type = ret_type;
    p->in_top_level = 0;
    p->in_value_method = 0;
    p->in_mutating_method = 0;
    p->in_actor_method = 0;
    p->ninout_count = 0;
    if (CF_DEBUG) cf_debug_location(NULL, p->lex.t.line);
    core->start_node = g_cf.node_count;
    int slot = 0;
    for (unsigned i = 0; i < nparams; i++) {
        SwVar *v = &p->vars[p->var_count++];
        memset(v, 0, sizeof(*v));
        snprintf(v->name, sizeof(v->name), "%s", params[i]);
        v->type = ptypes[i];
        v->n = sw_type_nvals(p, ptypes[i]);
        if (c_callback) {
            /* The C ABI uses one register per nullable pointer. Expand its
             * presence flag for Swift, and discard unspecified high bits. */
            uint16_t raw = sw_read_slot(i);
            if (sw_is_optional(p, v->type)) {
                v->slots[0] = sw_new_slot(core);
                v->slots[1] = i;
                sw_write_slot(v->slots[0], sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE,
                                                  raw, sw_const(0), WIRE_NONE, 0));
            } else {
                v->slots[0] = i;
                if (p->types[v->type].kind == SW_T_INT32) {
                    raw = sw_node(OP_SHL, FLAG_PURE, 0, raw, sw_const(32), WIRE_NONE, 0);
                    raw = sw_node(OP_ASR_IMM, FLAG_PURE, 32, raw, WIRE_NONE, WIRE_NONE, 0);
                } else raw = sw_node(OP_AND, FLAG_PURE, 0, raw, sw_const(p->types[v->type].kind == SW_T_UINT16 ? UINT16_MAX : UINT32_MAX), WIRE_NONE, 0);
                sw_write_slot(i, raw);
            }
            continue;
        }
        slot = initializer ? sw_bind_slots(p, v, slot, (initializer->indirect >> i) & 1)
                           : sw_bind_value_slots(p, v, slot);
        if (!initializer && ((inout_mask >> i) & 1u)) sw_bind_inout(p, v, line);
        else sw_copy_value_param(p, v, ptypes[i], line);
    }
    if (nparams && !strcmp(params[nparams - 1], "__closure_environment")) {
        uint16_t base = sw_read_slot(slot - 1);
        for (int i = 0; i < p->default_closure_count; i++) {
            if (p->default_closures[i].core != core_id) continue;
            int offset = 1;
            for (int k = 0; k < p->default_closures[i].count; k++) {
                int type = p->default_closures[i].captures[k].type;
                SwVal field = {.type = type, .n = sw_type_nvals(p, type)};
                for (int j = 0; j < field.n; j++)
                    field.w[j] = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), base, WIRE_NONE, WIRE_NONE, offset++ * 8);
                int weak = p->default_closures[i].captures[k].weak;
                /* Actor handles are stable for the dispatcher lifetime,
                 * including instance zero. No class retain is needed. */
                if (weak && sw_is_actor(p, type))
                    field = sw_convert(p, field, sw_type_intern(p, SW_T_OPTIONAL, 0, type), line);
                else if (weak) field = sw_load_weak(p, type, field.w[0], line);
                sw_add_local(p, p->default_closures[i].captures[k].name, field.type, field, line);
                if (weak || p->default_closures[i].captures[k].transferred) sw_release_value(p, field, line);
                SwVar *local = &p->vars[p->var_count - 1];
                local->is_var = p->default_closures[i].captures[k].mutable;
                if (local->is_var) {
                    local->capture_base = slot - 1;
                    local->capture_offset = (offset - field.n) * 8;
                }
            }
        }
    }
    int owner = initializer && (initializer->throwing || initializer->failable) ?
                p->types[ret_type].inner : ret_type;
    if (expression) {
        SwCleanup scope;
        sw_cleanup_begin(p, &scope);
        int closure = ret_type >= 0 && (p->types[ret_type].kind == SW_T_CALLBACK ||
                      p->types[ret_type].kind == SW_T_MAIN_CALLBACK) &&
                      p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "{");
        SwVal value = closure ? sw_return_closure(p, ret_type, line) : sw_typed_expr(p, ret_type);
        sw_emit_return(p, 1, value, line);
        sw_cleanup_end(p, &scope, line);
    } else if (initializer && sw_is_enum(p, owner)) {
        int saved_owner = p->static_owner;
        p->static_owner = owner;
        sw_expect_sym(p, "{");
        sw_enum_init_path(p, owner, 0);
        sw_expect_sym(p, "}");
        p->static_owner = saved_owner;
    } else if (initializer) {
        SwCleanup scope;
        sw_cleanup_begin(p, &scope);
        sw_initializer_body(p, &p->structs[p->types[owner].ref], line);
        sw_cleanup_end(p, &scope, line);
    }
    else sw_function_block(p, has_result);
    sw_emit_return(p, 0, (SwVal){0}, line);
    core->end_node = g_cf.node_count;
    sw_batch_boundary();
    p->core = saved_core;
    p->var_count = saved_vars;
    p->cur_ret_type = saved_ret;
    p->in_top_level = saved_top;
    p->in_value_method = saved_val;
    p->in_mutating_method = saved_mut;
    p->in_actor_method = saved_actor;
    p->ninout_count = saved_ninout;
}



/* Emit one initializer function per expression and call it on each
 * construction. Unlike static lets, stored fields have no shared cache. */
static void sw_emit_field_expression(SwiftParser *p, unsigned core, int type, int line, int owner) {
    if (sw_accept_sym(p, ":")) (void)sw_parse_type(p);
    sw_expect_sym(p, "=");
    char name[64];
    snprintf(name, sizeof(name), "__swift_field_%u", core);
    char params[1][48] = {"self"};
    sw_emit_function_body(p, name, name, core, params, &owner, !!owner, type, !!owner, 0, 1, line, NULL, 1, 0);
}

void sw_emit_free_function_body(SwiftParser *p, const char *func_name,
                                       const char *core_name, unsigned core_id,
                                       char params[][48], int ptypes[],
                                       unsigned nparams, int ret_type, int flat,
                                       unsigned inout_mask, int has_result, int line, SwInitializer *initializer) {
    sw_emit_function_body(p, func_name, core_name, core_id, params, ptypes, nparams, ret_type,
                          flat, inout_mask, has_result, line, initializer, 0, 0);
}

void sw_function(SwiftParser *p, const char *owner) {
    int line = p->lex.t.line;
    sw_next(&p->lex);                        /* func */
    SwToken name = sw_function_name(p, owner);
    sw_next(&p->lex);
    if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "<") && sw_generic(p, name.text)) {
        /* S8a: generic bodies are emitted once per instantiation after
         * top-level emission, so skip the definition in pass 2a. */
        while (p->lex.t.kind != SW_EOF &&
               !(p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "{")))
            sw_next(&p->lex);
        if (p->lex.t.kind == SW_EOF)
            sw_die(p->lex.t.line, "unterminated definition");
        sw_skip_block(p);
        (void)sw_accept_sym(p, ";");
        return;
    }
    /* Match each body by the position of its signature. */
    SwFunc *f = NULL;
    for (unsigned i = 0; i < p->func_count; i++)
        if (p->function_param_pos[i] == p->lex.pos) { f = &p->funcs[i]; break; }
    if (!f) sw_die(line, "undeclared function '%s'", name.text);
    SwSave body = p->function_signatures[f - p->funcs];
    p->lex.pos = body.pos;
    p->lex.line = body.line;
    p->lex.t = body.t;
    if (f->isolated_param) {
        sw_skip_block(p);
        return;
    }
    char core_name[64];
    cf_str_copy(core_name, sizeof(core_name), name.text);
    if (sw_func(p, name.text) != f || strlen(name.text) >= sizeof(g_cf.cores[f->core].name) ||
        strlen(name.text) >= sizeof(core_name))
        snprintf(core_name, sizeof(core_name), "sw_%u_%.32s", f->core, name.text);
    sw_emit_free_function_body(p, name.text, core_name, f->core, f->pnames, f->ptypes,
                               f->nparams, f->ret_type, f->flat_arity, f->inout_mask,
                               f->has_result, line, NULL);
}



void sw_check_callable_sig(SwFunc *f, int ptypes[16], unsigned nparams,
                                  int ret_type, int line) {
    if ((int)nparams != f->nparams)
        sw_die(line, "method '%s' signature changed between passes", f->name);
    for (unsigned i = 0; i < nparams; i++)
        if (ptypes[i] != f->ptypes[i])
            sw_die(line, "method '%s' parameter type changed between passes", f->name);
    if (ret_type != f->ret_type)
        sw_die(line, "method '%s' return type changed between passes", f->name);
}



void sw_emit_default_callable(SwiftParser *p, SwProtocol *pr, SwFunc *f,
                                     char params[16][48], int ptypes[16],
                                     unsigned nparams, int line) {
    IPCore *core = &g_cf.cores[f->core];
    cf_reset_core(core);
    snprintf(core->name, sizeof(core->name), "__proto_default_%s_%s_%u",
             pr->name, f->name, nparams);
    core->is_defined = true;
    core->is_static = true;
    core->ret_type = (CType){.base = TY_I64};
    int flat = 0;
    for (unsigned i = 0; i < nparams; i++) flat += sw_value_arg_count(sw_type_nvals(p, ptypes[i]));
    if (flat + 2 > MAX_CALL_ARGS)
        sw_die(line, "too many flattened parameters in default method '%s.%s'",
               pr->name, f->name);
    core->num_params = (uint8_t)(flat + 2);
    core->param_offset = cf_reserve_param_types(core->num_params);
    for (int i = 0; i < flat + 2; i++)
        g_cf.param_types[core->param_offset + (unsigned)i] = (CType){.base = TY_I64};
    for (int i = 0; i < flat + 2; i++) (void)sw_new_slot(core);

    IPCore *saved_core = p->core;
    unsigned saved_vars = p->var_count;
    int saved_ret = p->cur_ret_type;
    int saved_main_actor = p->in_main_actor;
    p->in_main_actor = (pr->main_actor || f->main_actor) && !f->nonisolated;
    int saved_top = p->in_top_level;
    p->core = core;
    p->var_count = 0;
    p->ninout_count = 0;
    p->cur_ret_type = f->ret_type;
    p->in_top_level = 0;
    if (CF_DEBUG) cf_debug_location(NULL, p->lex.t.line);
    core->start_node = g_cf.node_count;
    SwVar *selfv = &p->vars[p->var_count++];
    memset(selfv, 0, sizeof(*selfv));
    snprintf(selfv->name, sizeof(selfv->name), "self");
    selfv->type = pr->type_id;
    selfv->n = 2;
    selfv->slots[0] = 0;
    selfv->slots[1] = 1;
    int slot = 2;
    for (unsigned i = 0; i < nparams; i++) {
        SwVar *v = &p->vars[p->var_count++];
        memset(v, 0, sizeof(*v));
        snprintf(v->name, sizeof(v->name), "%s", params[i]);
        v->type = ptypes[i];
        v->n = sw_type_nvals(p, ptypes[i]);
        slot = sw_bind_value_slots(p, v, slot);
        sw_copy_value_param(p, v, ptypes[i], line);
    }
    sw_function_block(p, f->has_result);
    sw_emit_return(p, 0, (SwVal){0}, line);
    core->end_node = g_cf.node_count;
    sw_batch_boundary();
    p->core = saved_core;
    p->var_count = saved_vars;
    p->cur_ret_type = saved_ret;
    p->in_main_actor = saved_main_actor;
    p->in_top_level = saved_top;
}



void sw_extension_functions(SwiftParser *p) {
    if (sw_constrained_extension(p, 0)) return;
    SwLexer look = p->lex;
    sw_next(&look);
    if (p->imports_foundation && look.t.kind == SW_ID && !strcmp(look.t.text, "NSAttributedString")) {
        p->lex = look;
        sw_next(&p->lex);
        sw_expect_sym(p, ".");
        sw_expect_word(p, "Key");
        sw_builtin_members(p, "NSAttributedString.Key", sw_type_intern(p, SW_T_ATTRIBUTE_KEY, 0, 0), 0);
        return;
    }
    int builtin = look.t.kind == SW_ID ? sw_builtin_extension(p, look.t.text) : -1;
    if (builtin >= 0) {
        p->lex = look;
        sw_next(&p->lex);
        sw_builtin_members(p, look.t.text, builtin, 0);
        return;
    }
    if (look.t.kind == SW_ID && sw_enum_find(p, look.t.text)) {
        sw_enum_functions(p);
        return;
    }
    if (look.t.kind == SW_ID && sw_struct_find(p, look.t.text)) {
        sw_struct_functions(p);
        return;
    }
    if (look.t.kind == SW_ID && sw_actor_find(p, look.t.text)) {
        /* The actor dispatcher emits the collected extension members. */
        sw_skip_definition(p);
        return;
    }
    if (look.t.kind == SW_ID && sw_class_find(p, look.t.text)) {
        sw_class_functions(p);
        return;
    }
    int line = p->lex.t.line;
    sw_next(&p->lex);                       /* extension */
    if (p->lex.t.kind != SW_ID)
        sw_die(line, "expected a protocol name after 'extension'");
    char pname[48];
    cf_str_copy(pname, sizeof(pname), p->lex.t.text);
    sw_next(&p->lex);
    SwProtocol *pr = sw_protocol_find(p, pname);
    if (!pr) {
        if (sw_class_find(p, pname))
            sw_die(line, "class extensions are unsupported");
        sw_die(line, "unknown protocol '%s' in extension", pname);
    }
    sw_expect_sym(p, "{");
    while (!(p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "}"))) {
        sw_access_modifier(p);
        int isolated = sw_protocol_method_attribute(p);
        if (sw_protocol_static_site(p, pr, isolated, 0)) continue;
        if (sw_protocol_getter_site(p, pr, isolated, 0)) continue;
        (void)sw_nonisolated_extension_method(p, isolated);
        if (p->lex.t.kind == SW_EOF)
            sw_die(line, "unterminated extension of '%s'", pr->name);
        if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "mutating"))
            sw_die(p->lex.t.line, "mutating protocol extension methods are not in the S4d subset");
        int mline = p->lex.t.line;
        if (!(p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "func")))
            sw_die(mline, "expected 'func' in protocol extension");
        sw_next(&p->lex);
        if (p->lex.t.kind != SW_ID)
            sw_die(mline, "expected a protocol extension method name");
        char mname[48];
        cf_str_copy(mname, sizeof(mname), p->lex.t.text);
        sw_next(&p->lex);
        int mi = sw_protocol_method_index(pr, mname);
        if (mi < 0)
            sw_die(mline, "protocol '%s' has no requirement '%s'", pr->name, mname);
        SwFunc *req = &pr->methods[mi];
        if (req->is_generic) {
            sw_parse_generic_skip(p);
            continue;
        }
        char params[16][48];
        int ptypes[16];
        unsigned nparams = 0;
        int ret_type = 0;
        char labels[16][48] = {0};
        (void)sw_default_signature(p, pr, req, labels, params, ptypes, &nparams, &ret_type, mline);
        mi = sw_labeled_method(pr->methods, pr->method_labels, pr->nmethods, mname, (int)nparams, labels);
        if (mi >= 0) req = &pr->methods[mi];
        if (isolated && !pr->main_actor && !req->main_actor)
            sw_die(mline, "isolated default cannot satisfy a nonisolated protocol method");
        req->has_result = p->sig_has_result;
        sw_check_callable_sig(req, ptypes, nparams, ret_type, mline);
        if (!req->has_default)
            sw_die(mline, "internal: missing default core for '%s.%s'",
                   pr->name, mname);
        sw_emit_default_callable(p, pr, req, params, ptypes, nparams, mline);
        (void)sw_accept_sym(p, ";");
    }
    sw_expect_sym(p, "}");
    (void)sw_accept_sym(p, ";");
}



void sw_emit_class_subscript(SwiftParser *p, SwClass *cd, SwFunc *m, int line) {
    SwLexer look = p->lex;
    sw_next(&look);
    int explicit_get = look.t.kind == SW_ID && !strcmp(look.t.text, "get");
    if (explicit_get) {
        p->lex = look;
        sw_next(&p->lex);
    }
    sw_emit_class_callable(p, cd, m, m->pnames, m->ptypes, 1, line, -1);
    if (m->setter_core) {
        sw_expect_word(p, "set");
        SwFunc setter;
        sw_class_subscript_setter(&setter, m);
        if (sw_accept_sym(p, "(")) {
            if (p->lex.t.kind != SW_ID) sw_die(line, "expected setter parameter");
            cf_str_copy(setter.pnames[1], sizeof(setter.pnames[1]), p->lex.t.text);
            sw_next(&p->lex);
            sw_expect_sym(p, ")");
        }
        sw_emit_class_callable(p, cd, &setter, setter.pnames, setter.ptypes, 2, line, -1);
    }
    if (explicit_get) sw_expect_sym(p, "}");
}

void sw_emit_class_callable(SwiftParser *p, SwClass *cd, SwFunc *f,
                                   char params[16][48], int ptypes[16],
                                   unsigned nparams, int line, int gen_idx) {
    IPCore *core = &g_cf.cores[f->core];
    cf_reset_core(core);
    if (gen_idx >= 0)
        snprintf(core->name, sizeof(core->name), "__generic_%s_%s_%d",
                 cd->name, f->name, gen_idx);
    else if (!strcmp(f->name, "init") || (sw_class_method_index(cd, f->name) >= 0 &&
             f != &cd->methods[sw_class_method_index(cd, f->name)]))
        snprintf(core->name, sizeof(core->name), "%s_%s_%u", cd->name, f->name, f->core);
    else
        snprintf(core->name, sizeof(core->name), "%s_%s", cd->name, f->name);
    core->is_defined = true;
    core->is_static = true;
    core->ret_type = (CType){.base = TY_I64};
    int flat = 0;
    int value_abi = f->is_setter || (!strcmp(f->name, "init") && !cd->from_generic && gen_idx < 0);
    for (unsigned i = 0; i < nparams; i++) {
        int width = sw_type_nvals(p, ptypes[i]);
        flat += value_abi ? sw_value_arg_count(width) : width;
    }
    if (flat + 1 > MAX_CALL_ARGS)
        sw_die(line, "too many flattened arguments in '%s'", core->name);
    core->num_params = (uint8_t)(flat + 1);
    core->param_offset = cf_reserve_param_types(core->num_params);
    for (int i = 0; i < flat + 1; i++)
        g_cf.param_types[core->param_offset + (unsigned)i] = (CType){.base = TY_I64};
    for (int i = 0; i < flat + 1; i++) (void)sw_new_slot(core);

    int saved_main_actor = p->in_main_actor;
    p->in_main_actor = (cd->main_actor || f->main_actor) && !f->nonisolated &&
                       !(f == &cd->deinit && cd->nonisolated_deinit);
    IPCore *saved_core = p->core;
    unsigned saved_vars = p->var_count;
    int saved_ret = p->cur_ret_type;
    int saved_top = p->in_top_level;
    int saved_val = p->in_value_method;
    int saved_mut = p->in_mutating_method;
    p->core = core;
    p->var_count = 0;
    p->ninout_count = 0;
    p->cur_ret_type = f->ret_type;
    p->in_top_level = 0;
    p->in_value_method = 0;
    p->in_mutating_method = 0;
    if (CF_DEBUG) cf_debug_location(NULL, p->lex.t.line);
    core->start_node = g_cf.node_count;
    SwVar *selfv = &p->vars[p->var_count++];
    memset(selfv, 0, sizeof(*selfv));
    snprintf(selfv->name, sizeof(selfv->name), "self");
    selfv->type = cd->type_id;
    selfv->n = 1;
    selfv->slots[0] = 0;
    int slot = 1;
    for (unsigned i = 0; i < nparams; i++) {
        SwVar *v = &p->vars[p->var_count++];
        memset(v, 0, sizeof(*v));
        snprintf(v->name, sizeof(v->name), "%s", params[i]);
        v->type = ptypes[i];
        v->n = sw_type_nvals(p, ptypes[i]);
        slot = sw_bind_slots(p, v, slot, value_abi && sw_indirect_value(v->n));
        if ((f->inout_mask >> i) & 1u) sw_bind_inout(p, v, line);
        else sw_copy_value_param(p, v, ptypes[i], line);
    }
    IPCore *saved_init = p->class_init_core;
    p->class_init_core = !strcmp(f->name, "init") ? core : NULL;
    unsigned saved_mask = p->class_init_mask_slot;
    p->class_init_mask_slot = 0;
    if (p->class_init_core && cd->deinit.name[0] &&
        (f->is_failable || (f->ret_type >= 0 && p->types[f->ret_type].kind == SW_T_EFFECT_RESULT))) {
        /* Allocate adjacent words before emitting any initialization code.
         * Even an empty class needs the failure-cleanup marker. */
        int words = cd->nfields ? (cd->nfields + 63) / 64 : 1;
        p->class_init_mask_slot = sw_new_slot(core);
        for (int i = 1; i < words; i++) (void)sw_new_slot(core);
        for (int i = 0; i < words; i++)
            sw_write_slot(p->class_init_mask_slot + i, sw_const(cd->default_mask[i]));
    }
    if (cd->appkit_controller == SW_NATIVE_WINDOW && p->class_init_core) {
        sw_die(line, "explicit NSWindow initializers are unsupported");
    } else if (cd->appkit_controller && p->class_init_core) {
        if (f->is_convenience || f->is_generic || p->types[f->ret_type].kind == SW_T_EFFECT_RESULT)
            sw_die(line, "expected designated AppKit controller initializer");
        if (f->is_failable) {
            SwLexer look = p->lex;
            sw_next(&look);
            if (nparams != 1 || ptypes[0] != sw_named_type(p, "NSCoder") || strcmp(look.t.text, "fatalError"))
                sw_die(line, "expected unsupported coder initializer to call fatalError");
            sw_function_block(p, 0);
        } else sw_subclass_block(p, cd, line);
    } else if (cd->view_dealloc && p->class_init_core) {
        if (f->is_convenience || f->is_generic || nparams != 1 ||
            ptypes[0] != sw_named_type(p, f->is_failable ? "NSCoder" : "CGRect") ||
            p->types[f->ret_type].kind == SW_T_EFFECT_RESULT)
            sw_die(line, "expected NSView init(frame:) or init?(coder:)");
        sw_expect_sym(p, "{");
        sw_super_init(p, f->is_failable, line);
        sw_block_contents(p, 0, line);
    } else if (cd->swift_parent && p->class_init_core && !f->is_convenience) {
        if (f->is_generic || f->is_failable || p->types[f->ret_type].kind == SW_T_EFFECT_RESULT)
            sw_die(line, "expected a nonthrowing designated subclass initializer");
        sw_subclass_block(p, cd, line);
    } else if (f->is_convenience) {
        sw_convenience_block(p, cd, line);
    } else if (f->is_getter && !f->setter_core && p->types[f->ret_type].kind != SW_T_EFFECT_RESULT) {
        SwLexer look = p->lex;
        sw_next(&look);
        int explicit_get = look.t.kind == SW_ID && !strcmp(look.t.text, "get");
        if (explicit_get) {
            sw_expect_sym(p, "{");
            sw_expect_word(p, "get");
        }
        sw_function_block(p, 1);
        if (explicit_get) sw_expect_sym(p, "}");
    } else if (f->is_getter) {
        SwCleanup scope;
        sw_cleanup_begin(p, &scope);
        sw_expect_sym(p, "{");
        int explicit_get = p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "get");
        if (explicit_get) {
            sw_next(&p->lex);
            if (p->types[f->ret_type].kind == SW_T_EFFECT_RESULT) {
                int effects = p->types[f->ret_type].ref;
                if (effects & SW_ASYNC) sw_expect_word(p, "async");
                if (effects & SW_THROWS) sw_expect_word(p, "throws");
            }
            sw_expect_sym(p, "{");
        }
        if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "return")) sw_next(&p->lex);
        SwVal value = sw_expr(p, 1);
        sw_emit_return(p, 1, value, line);
        sw_cleanup_end(p, &scope, line);
        (void)sw_accept_sym(p, ";");
        if (explicit_get) sw_expect_sym(p, "}");
        if (!f->setter_core) sw_expect_sym(p, "}");
    } else {
        if (f != &cd->deinit || !cd->implicit_deinit) sw_function_block(p, f->has_result);
    }
    sw_emit_return(p, 0, (SwVal){0}, line);
    core->end_node = g_cf.node_count;
    sw_batch_boundary();
    p->class_init_core = saved_init;
    p->class_init_mask_slot = saved_mask;
    p->in_main_actor = saved_main_actor;
    p->core = saved_core;
    p->var_count = saved_vars;
    p->cur_ret_type = saved_ret;
    p->in_top_level = saved_top;
    p->in_value_method = saved_val;
    p->in_mutating_method = saved_mut;
}



void sw_class_functions(SwiftParser *p) {
    int extension = !strcmp(p->lex.t.text, "extension");
    int first_method = 0;
    if (extension) {
        int i = 0;
        while (i < p->plain_extension_count && p->plain_extensions[i].pos != p->lex.pos) i++;
        if (i == p->plain_extension_count) sw_die(p->lex.line, "missing class extension declaration");
        first_method = p->extension_first_method[i];
    }
    int line = p->lex.t.line;
    sw_next(&p->lex);
    if (p->lex.t.kind != SW_ID) sw_die(line, "expected a class name");
    char cname[48];
    int outer = p->type_scope;
    if (outer) sw_static_name(cname, sizeof(cname), sw_scope_name(p), &p->lex.t);
    else cf_str_copy(cname, sizeof(cname), p->lex.t.text);
    SwClass *cd = sw_class_find(p, cname);
    if (!cd) sw_die(line, "undeclared class '%s'", cname);
    sw_next(&p->lex);
    if (sw_accept_sym(p, ":")) {
        while (p->lex.t.kind != SW_EOF &&
               !(p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "{")))
            sw_next(&p->lex);
    }
    p->type_scope = cd->type_id;
    /* Class extension initializers always follow the primary declaration. */
    int next_method = first_method, saw_init = extension;
    sw_expect_sym(p, "{");
    while (!(p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "}"))) {
        int isolated;
        (void)sw_unavailable_method(p);
        sw_class_access(p, cd, &isolated);
        if (sw_view_observer(p, cd, 0)) continue;
        (void)sw_weak_property(p);
        if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "lazy")) sw_next(&p->lex);
        (void)sw_objc_action(p, cd);
        if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "convenience")) sw_next(&p->lex);
        if (sw_class_static(p, cd, 0, isolated)) continue;
        if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "subscript")) {
            int line = p->lex.t.line;
            while (next_method < cd->nmethods && cd->methods[next_method].is_getter) next_method++;
            if (next_method >= cd->nmethods || strcmp(cd->methods[next_method].name, "[]"))
                sw_die(line, "undeclared class subscript");
            SwFunc *m = &cd->methods[next_method++];
            p->lex.pos = m->body_pos;
            p->lex.line = m->body_line;
            p->lex.t = m->body_tok;
            sw_emit_class_subscript(p, cd, m, line);
            (void)sw_accept_sym(p, ";");
            continue;
        }
        if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "struct")) {
            sw_struct_functions(p);
            continue;
        }
        if (sw_nested_class(p, 0)) continue;
        if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "enum")) {
            sw_enum_functions(p);
            continue;
        }
        if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "typealias")) {
            sw_next(&p->lex);
            if (p->lex.t.kind == SW_ID) sw_next(&p->lex);
            if (sw_accept_sym(p, "=")) (void)sw_parse_type(p);
            (void)sw_accept_sym(p, ";");
            continue;
        }
        if (p->lex.t.kind == SW_ID &&
            (!strcmp(p->lex.t.text, "var") || !strcmp(p->lex.t.text, "let"))) {
            sw_next(&p->lex);
next_class_initializer:
            if (p->lex.t.kind != SW_ID) sw_die(p->lex.t.line, "expected a field name");
            SwToken field = p->lex.t;
            sw_next(&p->lex);
            (void)sw_field_group(p, NULL, SW_MAX_CLASS_FIELDS, field.line);
            int fi = sw_class_field_index(cd, field.text);
            if (fi >= 0 && cd->field_core[fi]) {
                int saved_isolation = p->in_main_actor;
                p->in_main_actor = cd->main_actor;
                sw_emit_field_expression(p, cd->field_core[fi], cd->fields[fi].type, field.line,
                                         cd->lazy_field[fi] ? cd->type_id : 0);
                p->in_main_actor = saved_isolation;
            } else if (fi >= 0 && sw_is_actor(p, cd->fields[fi].type) && sw_field_has_default(cd, fi)) {
                if (sw_accept_sym(p, ":")) (void)sw_parse_type(p);
                sw_expect_sym(p, "=");
                sw_next(&p->lex);
                sw_skip_parameters(p);
            } else (void)sw_reference_field_type(p, NULL, NULL, 0, field.line, 0);
            if (fi >= 0 && cd->did_set[fi]) sw_did_set(p, NULL, cd, fi, 0);
            else if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "{")) {
                int mi = sw_class_method_index(cd, field.text);
                if (mi < 0 || !cd->methods[mi].is_getter)
                    sw_die(field.line, "undeclared getter '%s'", field.text);
                SwFunc *getter = &cd->methods[mi];
                sw_emit_class_callable(p, cd, getter, NULL, NULL, 0, field.line, -1);
                if (getter->setter_core) {
                    while (sw_declaration_metadata(p)) {}
                    sw_expect_word(p, "set");
                    char params[16][48] = {"newValue"};
                    if (sw_accept_sym(p, "(")) {
                        if (p->lex.t.kind != SW_ID) sw_die(field.line, "expected setter parameter");
                        cf_str_copy(params[0], sizeof(params[0]), p->lex.t.text);
                        sw_next(&p->lex);
                        sw_expect_sym(p, ")");
                    }
                    int types[16] = {getter->ret_type};
                    SwFunc setter;
                    sw_store_callable(&setter, getter->name, getter->setter_core, params, types, 1,
                                      SW_TYPE_VOID, sw_value_arg_count(sw_type_nvals(p, types[0])));
                    setter.is_setter = 1;
                    setter.nonisolated = getter->nonisolated;
                    sw_emit_class_callable(p, cd, &setter, params, types, 1, field.line, -1);
                    sw_expect_sym(p, "}");
                }
            }
            if (sw_accept_sym(p, ",")) goto next_class_initializer;
            (void)sw_accept_sym(p, ";");
        } else if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "deinit")) {
            int dline = p->lex.t.line;
            sw_next(&p->lex);
            sw_emit_class_callable(p, cd, &cd->deinit, NULL, NULL, 0, dline, -1);
            (void)sw_accept_sym(p, ";");
        } else if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "init")) {
            int iline = p->lex.t.line;
            if (!cd->has_init) sw_die(iline, "undeclared init");
            sw_next(&p->lex);
            SwFunc *m = &cd->init;
            if (saw_init) {
                while (next_method < cd->nmethods && cd->methods[next_method].is_getter) next_method++;
                if (next_method >= cd->nmethods || strcmp(cd->methods[next_method].name, "init"))
                    sw_die(iline, "undeclared initializer overload");
                m = &cd->methods[next_method++];
            }
            saw_init = 1;
            if (m->is_generic) {
                sw_parse_generic_skip(p);
                continue;
            }
            p->lex.pos = m->body_pos;
            p->lex.line = m->body_line;
            p->lex.t = m->body_tok;
            sw_emit_class_callable(p, cd, m, m->pnames, m->ptypes, m->nparams, iline, -1);
            (void)sw_accept_sym(p, ";");
        } else if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "func")) {
            int mline = p->lex.t.line;
            sw_next(&p->lex);
            if (p->lex.t.kind != SW_ID) sw_die(mline, "expected a method name");
            char mname[48];
            cf_str_copy(mname, sizeof(mname), p->lex.t.text);
            sw_next(&p->lex);
            while (next_method < cd->nmethods && cd->methods[next_method].is_getter) next_method++;
            if (next_method >= cd->nmethods || strcmp(cd->methods[next_method].name, mname))
                sw_die(mline, "undeclared method '%s'", mname);
            SwFunc *m = &cd->methods[next_method++];
            if (m->is_generic) {
                sw_parse_generic_skip(p);
                continue;
            }
            p->lex.pos = m->body_pos;
            p->lex.line = m->body_line;
            p->lex.t = m->body_tok;
            sw_emit_class_callable(p, cd, m, m->pnames, m->ptypes, m->nparams, mline, -1);
            (void)sw_accept_sym(p, ";");
        } else {
            sw_die(p->lex.t.line, "expected a field, init or func in class '%s'",
                   cd->name);
        }
    }
    sw_expect_sym(p, "}");
    (void)sw_accept_sym(p, ";");
    if (!extension && cd->implicit_deinit)
        sw_emit_class_callable(p, cd, &cd->deinit, NULL, NULL, 0, line, -1);
    p->type_scope = outer;
}



void sw_emit_value_callable(SwiftParser *p, const char *type_name,
                                   int type_id, SwFunc *f, char params[16][48],
                                   int ptypes[16], unsigned nparams, int line,
                                   int gen_idx) {
    IPCore *core = &g_cf.cores[f->core];
    cf_reset_core(core);
    if (gen_idx >= 0)
        snprintf(core->name, sizeof(core->name), "__generic_%s_%s_%d",
                 type_name, f->name, gen_idx);
    else {
        SwStruct *sd = sw_is_struct(p, type_id) ? &p->structs[p->types[type_id].ref] : NULL;
        SwEnum *en = sw_is_enum(p, type_id) ? &p->enums[p->types[type_id].ref] : NULL;
        int first = sd ? sw_struct_method_index(sd, f->name) : en ? sw_enum_method_index(en, f->name) : -1;
        if (first >= 0 && (sd ? &sd->methods[first] : &en->methods[first]) != f)
            snprintf(core->name, sizeof(core->name), "%s_%s_%u", type_name, f->name, f->core);
        else
            snprintf(core->name, sizeof(core->name), "%s_%s", type_name, f->name);
    }
    core->is_defined = true;
    core->is_static = true;
    core->ret_type = (CType){.base = TY_I64};
    int self_n = sw_type_nvals(p, type_id);
    int total = sw_value_arg_count(self_n);
    for (unsigned i = 0; i < nparams; i++) {
        int n = sw_type_nvals(p, ptypes[i]);
        total += sw_value_arg_count(n);
    }
    if (total > MAX_CALL_ARGS)
        sw_die(line, "too many flattened parameters in '%s'", core->name);
    core->num_params = (uint8_t)total;
    core->param_offset = cf_reserve_param_types(core->num_params);
    for (int i = 0; i < total; i++)
        g_cf.param_types[core->param_offset + (unsigned)i] = (CType){.base = TY_I64};
    for (int i = 0; i < total; i++) (void)sw_new_slot(core);

    IPCore *saved_core = p->core;
    unsigned saved_vars = p->var_count;
    int saved_ret = p->cur_ret_type;
    int saved_val = p->in_value_method;
    int saved_top = p->in_top_level;
    int saved_mut = p->in_mutating_method;
    int saved_mut_self = p->mut_self_n;
    p->core = core;
    p->var_count = 0;
    p->ninout_count = 0;
    p->cur_ret_type = f->ret_type;
    p->in_top_level = 0;
    if (CF_DEBUG) cf_debug_location(NULL, p->lex.t.line);
    core->start_node = g_cf.node_count;
    SwVar *selfv = &p->vars[p->var_count++];
    memset(selfv, 0, sizeof(*selfv));
    snprintf(selfv->name, sizeof(selfv->name), "self");
    selfv->type = type_id;
    selfv->n = self_n;
    int slot = sw_bind_value_slots(p, selfv, 0);
    for (unsigned i = 0; i < nparams; i++) {
        SwVar *v = &p->vars[p->var_count++];
        memset(v, 0, sizeof(*v));
        snprintf(v->name, sizeof(v->name), "%s", params[i]);
        v->type = ptypes[i];
        v->n = sw_type_nvals(p, ptypes[i]);
        slot = sw_bind_value_slots(p, v, slot);
        if ((f->inout_mask >> i) & 1u) sw_bind_inout(p, v, line);
        else sw_copy_value_param(p, v, ptypes[i], line);
    }
    p->in_value_method = 1;
    /* Copyable consuming receivers are private values. Only mutating
     * methods publish an updated receiver in their result buffer. */
    if (f->is_consuming) sw_copy_value_param(p, selfv, type_id, line);
    p->in_mutating_method = f->is_mutating || f->is_consuming;
    p->mut_self_n = f->is_consuming ? -1 : f->is_mutating ? self_n : 0;
    int saved_actor = p->in_main_actor;
    if (sw_is_struct(p, type_id) && p->structs[p->types[type_id].ref].main_actor) p->in_main_actor = 1;
    if (f->is_getter) {
        SwLexer look = p->lex;
        sw_next(&look);
        int explicit_get = f->is_mutating || (look.t.kind == SW_ID && !strcmp(look.t.text, "get"));
        if (explicit_get) {
            sw_expect_sym(p, "{");
            if (f->is_mutating) sw_expect_word(p, "mutating");
            sw_expect_word(p, "get");
        }
        sw_function_block(p, 1);
        if (explicit_get) sw_expect_sym(p, "}");
    } else {
        sw_function_block(p, f->has_result);
    }
    p->in_main_actor = saved_actor;
    p->in_value_method = saved_val;
    sw_emit_return(p, 0, (SwVal){0}, line);
    p->ninout_count = 0;
    p->in_mutating_method = saved_mut;
    p->mut_self_n = saved_mut_self;
    core->end_node = g_cf.node_count;
    sw_batch_boundary();
    p->core = saved_core;
    p->var_count = saved_vars;
    p->cur_ret_type = saved_ret;
    p->in_top_level = saved_top;
}


static SwInitializer *sw_emit_initializer(SwiftParser *p, SwInitializer *init, const char *owner, int type) {
    if (!init) sw_die(p->lex.t.line, "missing initializer signature");
    SwSave body = init->body;
    p->lex.pos = body.pos;
    p->lex.line = body.line;
    p->lex.t = body.t;
    char name[96];
    snprintf(name, sizeof(name), "%s__init_%u", owner, init->core);
    if (init->throwing) type = sw_type_intern(p, SW_T_EFFECT_RESULT, SW_THROWS, type);
    if (init->failable) type = sw_type_intern(p, SW_T_OPTIONAL, 0, type);
    int saved_main_actor = p->in_main_actor;
    p->in_main_actor = init->main_actor;
    sw_emit_free_function_body(p, name, name, init->core,
        init->names, init->types, init->nparams,
        type, init->flat, 0, 0, body.line, init);
    p->in_main_actor = saved_main_actor;
    (void)sw_accept_sym(p, ";");
    return init->next;
}

/* Replay the initializer against the concrete type arguments, using the
 * same labels, defaults and definite initialization checks as plain structs. */
void sw_specialize_initializer(SwiftParser *p, SwStruct *sd, SwGenericType *gt, int line) {
    SwLexer saved = p->lex;
    int outer = p->type_gen_active;
    int types[SW_MAX_GEN_PARAMS];
    memcpy(types, p->type_gen_active_types, sizeof(types));
    p->type_gen_active = sd->gen_tpl;
    memcpy(p->type_gen_active_types, sd->gen_types, sizeof(types));
    SwInitializer **tail = &sd->initializers;
    for (int i = 0; i < gt->nstruct_inits; i++) {
        SwSave site = gt->struct_inits[i];
        p->lex.pos = site.pos;
        p->lex.line = site.line;
        p->lex.t = site.t;
        sw_declare_initializer(p, tail, line);
        if ((*tail)->signature.t.kind == SW_SYM && !strcmp((*tail)->signature.t.text, "<"))
            sw_die(site.line, "initializer-specific generic parameters require argument specialization");
        sw_resolve_initializer(p, sd->type_id, *tail);
        tail = &(*tail)->next;
    }
    p->lex = saved;
    p->type_gen_active = outer;
    memcpy(p->type_gen_active_types, types, sizeof(types));
}

void sw_emit_specialized_initializer(SwiftParser *p, SwStruct *sd) {
    SwLexer saved = p->lex;
    for (SwInitializer *init = sd->initializers; init;)
        init = sw_emit_initializer(p, init, sd->name, sd->type_id);
    p->lex = saved;
}

void sw_struct_functions(SwiftParser *p) {
    int line = p->lex.t.line;
    sw_next(&p->lex);
    if (p->lex.t.kind != SW_ID) sw_die(line, "expected a struct name");
    char sname[48];
    int outer = p->type_scope;
    if (outer) sw_static_name(sname, sizeof(sname), sw_scope_name(p), &p->lex.t);
    else cf_str_copy(sname, sizeof(sname), p->lex.t.text);
    if (outer && sw_gen_type_find(p, sname)) {
        sw_parse_generic_skip(p);
        return;
    }
    SwStruct *sd = sw_struct_find(p, sname);
    if (!sd) sw_die(line, "undeclared struct '%s'", sname);
    sw_next(&p->lex);
    if (sw_accept_sym(p, ":")) {
        while (p->lex.t.kind != SW_EOF &&
               !(p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "{")))
            sw_next(&p->lex);
    }
    int field_index = 0;
    p->type_scope = sd->type_id;
    sw_expect_sym(p, "{");
    while (!(p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "}"))) {
        (void)sw_member_access(p);
        (void)sw_struct_ownership(p);
        if (sd->dynamic_base[0] && p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "subscript")) {
            sw_dynamic_subscript(p, sd);
            continue;
        }
        if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "struct")) {
            sw_struct_functions(p);
            continue;
        }
        if (sw_nested_class(p, 0)) continue;
        if (sw_value_static(p, sd->type_id, sd->name, sd->main_actor, 0)) continue;
        if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "enum")) {
            sw_enum_functions(p);
            continue;
        }
        if (p->lex.t.kind == SW_EOF)
            sw_die(line, "unterminated struct '%s'", sd->name);
        if ((p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "init")) || sw_main_actor_init(p)) {
            /* Each extension starts a fresh pass over this type. */
            SwLexer signature = p->lex;
            sw_next(&signature);
            SwInitializer *init = sd->initializers;
            while (init && init->signature.pos != signature.pos) init = init->next;
            sw_emit_initializer(p, init, sd->name, sd->type_id);
            continue;
        }
        if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "typealias")) {
            sw_next(&p->lex);
            if (p->lex.t.kind == SW_ID) sw_next(&p->lex);
            if (sw_accept_sym(p, "=")) (void)sw_parse_type(p);
            (void)sw_accept_sym(p, ";");
            continue;
        }
        if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "consuming")) sw_next(&p->lex);
        int is_mutating = 0;
        if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "mutating")) {
            is_mutating = 1;
            sw_next(&p->lex);
            sw_access_modifier(p);
        }
        if (!is_mutating && p->lex.t.kind == SW_ID &&
            (!strcmp(p->lex.t.text, "var") || !strcmp(p->lex.t.text, "let"))) {
            sw_next(&p->lex);
            if (p->lex.t.kind != SW_ID) sw_die(p->lex.t.line, "expected a field name");
            int mi = sw_struct_member_index(sd, p->lex.t.text, 1);
            sw_next(&p->lex);
            if (mi >= 0 && sd->methods[mi].is_getter) {
                int property_line = p->lex.t.line;
                sw_expect_sym(p, ":");
                (void)sw_parse_type(p);
                sw_emit_value_callable(p, sd->name, sd->type_id, &sd->methods[mi],
                                       NULL, NULL, 0, property_line, -1);
                (void)sw_accept_sym(p, ";");
                continue;
            }
            int count = sw_field_group(p, NULL, sd->nfields - field_index, line);
            SwToken *def = &sd->defaults[field_index];
            if (def->kind == SW_FIELD_INIT)
                sw_emit_field_expression(p, (unsigned)def->value, sd->fields[field_index].type, def->line, 0);
            else (void)sw_struct_field_type(p, sd, field_index, 0, NULL);
            sw_did_set(p, sd, NULL, field_index, 0);
            field_index += count + 1;
            (void)sw_accept_sym(p, ";");
        } else if (sw_struct_callable_token(&p->lex.t)) {
            int mline = p->lex.t.line;
            char mname[48];
            sw_struct_callable_name(p, mname);
            if (!is_mutating && !strcmp(mname, "encode") && sw_encoder_witness(p, &sd->encoder_body, sd->encoder_name, 0)) continue;
            int mi = sw_struct_method_index(sd, mname);
            if (mi >= 0) {
                while (mi < sd->nmethods && sd->method_signatures[mi].pos != p->lex.pos) mi++;
            }
            if (mi < 0 || mi == sd->nmethods) sw_die(mline, "undeclared method '%s'", mname);
            SwFunc *m = &sd->methods[mi];
            if (m->is_generic) {
                sw_parse_generic_skip(p);
                continue;
            }
            p->lex.pos = m->body_pos;
            p->lex.line = m->body_line;
            p->lex.t = m->body_tok;
            SwLexer look = p->lex;
            sw_next(&look);
            int accessors = !strcmp(mname, "[]") && look.t.kind == SW_ID && !strcmp(look.t.text, "get");
            if (accessors) {
                sw_expect_sym(p, "{");
                sw_expect_word(p, "get");
            }
            sw_emit_value_callable(p, sd->name, sd->type_id, m, m->pnames, m->ptypes,
                                   m->nparams, mline, -1);
            if (accessors) {
                int si = sw_struct_method_index(sd, "[]=");
                if (si >= 0) {
                    SwFunc *setter = &sd->methods[si];
                    sw_expect_word(p, "set");
                    if (sw_accept_sym(p, "(")) {
                        sw_expect_word(p, setter->pnames[1]);
                        sw_expect_sym(p, ")");
                    }
                    sw_emit_value_callable(p, sd->name, sd->type_id, setter, setter->pnames,
                                           setter->ptypes, setter->nparams, mline, -1);
                }
                sw_expect_sym(p, "}");
            }
            (void)sw_accept_sym(p, ";");
        } else {
            sw_die(p->lex.t.line, "expected a field or func in struct '%s'", sd->name);
        }
    }
    sw_expect_sym(p, "}");
    (void)sw_accept_sym(p, ";");
    p->type_scope = outer;
}



void sw_enum_functions(SwiftParser *p) {
    int line = p->lex.t.line;
    sw_next(&p->lex);
    if (p->lex.t.kind != SW_ID) sw_die(line, "expected an enum name");
    char ename[SW_QUALIFIED_NAME_SIZE];
    const char *owner = sw_scope_name(p);
    if (owner) sw_static_name(ename, sizeof(ename), owner, &p->lex.t);
    else cf_str_copy(ename, sizeof(ename), p->lex.t.text);
    SwEnum *en = sw_enum_find(p, ename);
    if (!en) sw_die(line, "undeclared enum '%s'", ename);
    sw_next(&p->lex);
    if (sw_accept_sym(p, ":")) {
        while (p->lex.t.kind != SW_EOF &&
               !(p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "{")))
            sw_next(&p->lex);
    }
    SwInitializer *init = en->initializers;
    int outer = p->type_scope;
    p->type_scope = en->type_id;
    sw_expect_sym(p, "{");
    while (!(p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "}"))) {
        sw_enum_access(p, 0);
        if (p->lex.t.kind == SW_EOF)
            sw_die(line, "unterminated enum '%s'", en->name);
        if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "struct")) {
            sw_struct_functions(p);
            continue;
        }
        if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "enum")) {
            sw_enum_functions(p);
            continue;
        }
        if (sw_nested_class(p, 0)) continue;
        if (sw_value_static(p, en->type_id, en->name, en->main_actor, 0)) continue;
        if (sw_enum_getter(p, en, 0)) continue;
        if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "init")) {
            init = sw_emit_initializer(p, init, en->name, en->type_id);
            continue;
        }
        if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "typealias")) {
            sw_next(&p->lex);
            if (p->lex.t.kind == SW_ID) sw_next(&p->lex);
            if (sw_accept_sym(p, "=")) (void)sw_parse_type(p);
            (void)sw_accept_sym(p, ";");
            continue;
        }
        if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "case")) {
            sw_next(&p->lex);
            /* The declaration pass validated these cases. Follow their
             * delimiters so contextual names like final remain identifiers. */
            do {
                if (p->lex.t.kind != SW_ID) sw_die(line, "expected enum case name");
                sw_next(&p->lex);
                if (sw_accept_sym(p, "=")) {
                    if (en->double_raw || en->integer_raw) (void)sw_accept_sym(p, "-");
                    sw_next(&p->lex);
                } else if (sw_accept_sym(p, "(")) {
                    int depth = 1;
                    while (depth) {
                        if (p->lex.t.kind == SW_EOF) sw_die(line, "unterminated enum payload");
                        if (sw_accept_sym(p, "(")) depth++;
                        else if (sw_accept_sym(p, ")")) depth--;
                        else sw_next(&p->lex);
                    }
                }
            } while (sw_accept_sym(p, ","));
            (void)sw_accept_sym(p, ";");
            continue;
        }
        if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "mutating")) {
            sw_next(&p->lex);
        }
        if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "func")) {
            int mline = p->lex.t.line;
            sw_next(&p->lex);
            if (p->lex.t.kind != SW_ID) sw_die(mline, "expected an enum method name");
            char mname[48];
            cf_str_copy(mname, sizeof(mname), p->lex.t.text);
            sw_next(&p->lex);
            int mi = sw_enum_method_index(en, mname);
            if (mi >= 0 && !en->methods[mi].is_generic)
                while (mi < en->nmethods && en->method_pos[mi] != p->lex.pos) mi++;
            if (mi < 0 || mi == en->nmethods) sw_die(mline, "undeclared method '%s'", mname);
            SwFunc *m = &en->methods[mi];
            if (m->is_generic) {
                sw_parse_generic_skip(p);
                continue;
            }
            p->lex.pos = m->body_pos;
            p->lex.line = m->body_line;
            p->lex.t = m->body_tok;
            sw_emit_value_callable(p, en->name, en->type_id, m, m->pnames, m->ptypes,
                                   m->nparams, mline, -1);
            (void)sw_accept_sym(p, ";");
        } else {
            sw_die(p->lex.t.line, "expected case or func in enum '%s'", en->name);
        }
    }
    sw_expect_sym(p, "}");
    (void)sw_accept_sym(p, ";");
    p->type_scope = outer;
}

