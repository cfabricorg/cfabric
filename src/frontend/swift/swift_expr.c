#include "swift_internal.h"
static void sw_capture_writeback(SwCaptureUpdates *updates);
static void sw_index_check(uint16_t valid, int line);
static uint16_t sw_compare(uint8_t cc, uint16_t a, uint16_t b);
#include <ctype.h>
#include "swift_objc.inc"



/* --- expressions --------------------------------------------------------- */

int sw_precedence(const char *op) {
    if (!strcmp(op, "<<") || !strcmp(op, ">>")) return 8;
    if (!strcmp(op, "&*")) return 7;
    if (!strcmp(op, "&+") || !strcmp(op, "&-")) return 6;
    if (!strcmp(op, "||")) return 1;
    if (!strcmp(op, "&&")) return 2;
    if (!strcmp(op, "==") || !strcmp(op, "!=") ||
        !strcmp(op, "===") || !strcmp(op, "!==") || !strcmp(op, "~=")) return 3;
    if (!strcmp(op, "<") || !strcmp(op, "<=") || !strcmp(op, ">") || !strcmp(op, ">=")) return 4;
    if (!strcmp(op, "..<") || !strcmp(op, "...")) return 5;
    if (!strcmp(op, "??")) return 5;
    if (!strcmp(op, "+") || !strcmp(op, "-") || !strcmp(op, "|") || !strcmp(op, "^")) return 6;
    if (!strcmp(op, "*") || !strcmp(op, "/") || !strcmp(op, "%") || !strcmp(op, "&")) return 7;
    return 0;
}



/* A shorthand constructor has no type of its own. Use a parameter type
 * only when every overload matching the label prefix agrees on it. */
static int sw_argument_context(SwiftParser *p, SwFunc *first, SwFunc *methods,
                               char (*names)[16][48], int count, char labels[16][48], unsigned n) {
    if (!first) return -1;
    /* An identifier can begin a condition whose two arms both use
     * shorthand enum cases. Resolve the common parameter type first. */
    int condition = p->lex.t.kind == SW_ID;
    if (!condition && p->lex.t.kind != SW_SYM) return -1;
    int array = !strcmp(p->lex.t.text, "[");
    int closure = !strcmp(p->lex.t.text, "{");
    int path = !strcmp(p->lex.t.text, "\\");
    if (!condition && !path && !closure && !array && strcmp(p->lex.t.text, ".")) return -1;
    SwLexer look = p->lex;
    sw_next(&look);
    if (condition && strcmp(look.t.text, "?") && strcmp(p->lex.t.text, "if")) return -1;
    int numeric = array && (look.t.kind == SW_INT || !strcmp(look.t.text, "-"));
    if (array && !numeric && strcmp(look.t.text, ".")) return -1;
    if (!condition && !path && !closure && !array && look.t.kind != SW_ID) return -1;
    int type = -1;
    for (int i = 0; i < count; i++) {
        SwFunc *m = &methods[i];
        if (m->is_getter || (m->is_generic && first != m) || strcmp(first->name, m->name)) continue;
        unsigned used = 0;
        for (int j = 0; j < m->nparams; j++) {
            if (strcmp(names[i][j], labels[used])) {
                if (m->default_mask & (1u << j)) continue;
                break;
            }
            if (used++ != n) continue;
            int candidate = m->ptypes[j];
            if (sw_is_optional(p, candidate)) candidate = p->types[candidate].inner;
            if (path) {
                if (candidate < 0 || p->types[candidate].kind != SW_T_KEY_PATH) return -1;
                if (type >= 0 && p->types[type].ref != p->types[candidate].ref) return -1;
            } else if (type >= 0 && candidate != type) return -1;
            type = candidate;
            break;
        }
    }
    if (condition) return sw_is_enum(p, type) ? type : -1;
    if (path) return type;
    if (numeric && (type < 0 || p->types[type].kind != SW_T_VALUE_ARRAY || p->types[type].inner != SW_TYPE_FLOAT)) return -1;
    if (closure) return type >= 0 && p->types[type].kind == SW_T_CALLBACK ? type : -1;
    if (array) return type >= 0 && (p->types[type].kind == SW_T_VALUE_ARRAY || p->types[type].kind == SW_T_SET) ? type : -1;
    if (type == SW_TYPE_INT || type == SW_TYPE_DOUBLE || type == SW_TYPE_FLOAT) return type;
    if (sw_is_enum(p, type) || (type >= 0 && (p->types[type].kind == SW_T_FILE_MANAGER ||
        p->types[type].kind == SW_T_ATTRIBUTE_KEY || p->types[type].kind == SW_T_PASTEBOARD_TYPE ||
        p->types[type].kind == SW_T_COCOA_CODE || p->types[type].kind == SW_T_URL_ERROR_CODE))) return type;
    return sw_is_struct(p, type) ? type : -1;
}

static int sw_match_labels(SwFunc *f, char expected[16][48], char labels[16][48],
                           unsigned n, int positions[16]);

/* A nonescaping parameter borrows the receiver through this call.
 * Recognize a simple local.method argument without consuming field reads. */
static uint16_t sw_bound_method(SwiftParser *p, SwFunc *m, uint16_t receiver, uint16_t method, int line) {
    int width = 0;
    for (int i = 0; i < m->nparams; i++) {
        int n = sw_type_nvals(p, m->ptypes[i]);
        if (n != sw_value_arg_count(n)) sw_die(line, "indirect bound method argument");
        width += n;
    }
    if (width >= MAX_CALL_ARGS) sw_die(line, "too many bound method arguments");
    if (!p->method_thunks[width]) {
        if (g_cf.core_count == MAX_CORES) sw_die(line, "too many method adapters");
        p->method_thunks[width] = g_cf.core_count++;
    }
    uint16_t env = sw_stack_buffer(p, 24);
    uint16_t thunk = sw_node(OP_CORE_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, p->method_thunks[width]);
    sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), env, WIRE_NONE, thunk, 0);
    sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), env, WIRE_NONE, method, 8);
    sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), env, WIRE_NONE, receiver, 16);
    return sw_node(OP_SUB, FLAG_PURE, 0, sw_const(0), env, WIRE_NONE, 0);
}

static int sw_bound_argument(SwiftParser *p, SwFunc *req, unsigned index, SwVal *arg, int line, SwCaptureUpdates *updates) {
    if (req->is_generic || index >= (unsigned)req->nparams || (req->escaping_mask & (1u << index)) ||
        p->lex.t.kind != SW_ID || !cf_target_darwin() || (g_cf.cli_flags & CLI_VERILOG)) return 0;
    int type = req->ptypes[index];
    if (type < 0 || p->types[type].kind != SW_T_CALLBACK) return 0;
    SwVar *local = sw_find_var(p, p->lex.t.text);
    SwLexer look = p->lex;
    if (local && local->local_function.line && updates) {
        sw_next(&look);
        if (strcmp(look.t.text, ",") && strcmp(look.t.text, ")")) return 0;
        if (updates->count) sw_die(line, "multiple mutable callback environments in one call");
        *arg = sw_local_callback(p, local, type, line, updates);
        p->lex = look;
        return 1;
    }
    if (local) {
        sw_next(&look);
        if (strcmp(look.t.text, ".")) return 0;
        sw_next(&look);
    } else {
        local = sw_find_var(p, "self");
    }
    if (!local || !sw_is_class(p, local->type) || look.t.kind != SW_ID) return 0;
    SwClass *cd = &p->classes[p->types[local->type].ref];
    SwToken member = look.t;
    sw_next(&look);
    if (strcmp(look.t.text, ",") && strcmp(look.t.text, ")")) return 0;
    SwFunc *m = NULL;
    for (int i = 0; i < cd->nmethods; i++) {
        SwFunc *candidate = &cd->methods[i];
        if (strcmp(candidate->name, member.text) || candidate->is_getter ||
            candidate->is_generic || candidate->inout_mask) continue;
        int ret = candidate->ret_type;
        if (!candidate->has_result && !(ret >= 0 && p->types[ret].kind == SW_T_EFFECT_RESULT))
            ret = sw_type_intern(p, SW_T_UNIT, 0, 0);
        if (ret != p->types[type].inner ||
            sw_callback_parameters(p, candidate->ptypes, candidate->nparams) != p->types[type].ref) continue;
        if (m) sw_die(line, "ambiguous method reference '%s'", member.text);
        m = candidate;
    }
    if (!m) return 0;
    if (!m->nonisolated) sw_check_class_isolation(p, cd, line);
    if (m->main_actor && p->types[type].kind != SW_T_MAIN_CALLBACK &&
        !p->in_top_level && !p->in_main_actor)
        sw_die(line, "method '%s.%s' requires main actor isolation", cd->name, m->name);
    SwVal receiver = sw_read_var(p, local);
    sw_retain_value(p, receiver, line);
    sw_owned_result(p, receiver, line);
    uint16_t method = sw_node(OP_CORE_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, m->core);
    *arg = (SwVal){.type = type, .n = 1, .w = {sw_bound_method(p, m, receiver.w[0], method, line)}};
    p->lex = look;
    return 1;
}

static void sw_contextual_args(SwiftParser *p, SwVal *args, unsigned *out_n,
                               int line, char labels[16][48], SwFunc *first, SwFunc *methods,
                               char (*names)[16][48], int count, SwGeneric *generic, SwCaptureUpdates *updates) {
    unsigned n = 0;
    int bare = first && methods && p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "{");
    if (!bare) sw_expect_sym(p, "(");
    if (!bare && !(p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, ")"))) {
        for (;;) {
            if (n == 64 || (labels && n == 16)) sw_die(line, "too many arguments");
            if (labels) strcpy(labels[n], "_");
            SwSave save = {p->lex.pos, p->lex.line, p->lex.t};
            if (p->lex.t.kind == SW_ID) {
                sw_next(&p->lex);
                if (!sw_accept_sym(p, ":")) {
                    p->lex.pos = save.pos;
                    p->lex.line = save.line;
                    p->lex.t = save.t;
                } else if (labels) cf_str_copy(labels[n], sizeof(labels[n]), save.t.text);
            }
            if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "&")) {
                int aline = p->lex.t.line;
                sw_next(&p->lex);
                if (p->lex.t.kind != SW_ID)
                    sw_die(aline, "'&' requires a variable name");
                SwToken vname = p->lex.t;
                sw_next(&p->lex);
                SwVar *bv = sw_find_var(p, vname.text);
                const char *field = NULL;
                int explicit_field = 0;
                if (!bv && p->in_actor_method && sw_is_actor(p, p->vars[0].type)) {
                    SwActor *ac = &p->actors[p->types[p->vars[0].type].ref];
                    int fi = sw_actor_field_index(ac, vname.text);
                    if (fi >= 0 && !ac->nonisolated[fi]) bv = &ac->inst[p->actor_self_id].state[fi];
                }
                if (!bv && p->in_mutating_method) {
                    bv = sw_find_var(p, "self");
                    field = vname.text;
                } else if (bv && sw_accept_sym(p, ".")) {
                    if (p->lex.t.kind != SW_ID) sw_die(aline, "expected a stored property");
                    field = p->lex.t.text;
                    explicit_field = 1;
                }
                if (!bv) sw_die(aline, "unknown variable '%s'", vname.text);
                if (bv->is_pending)
                    sw_die(aline, "cannot pass async let value '%s' inout", vname.text);
                args[n] = sw_read_var(p, bv);
                if (field) {
                    int fi = sw_is_struct(p, bv->type) ?
                        sw_struct_field_index(&p->structs[p->types[bv->type].ref], field) : -1;
                    if (fi < 0) sw_die(aline, "unknown stored property '%s'", field);
                    args[n] = sw_struct_field(p, args[n], fi);
                    if (p->structs[p->types[bv->type].ref].fields[fi].is_let || !args[n].lv_var ||
                        args[n].observer_owner || !sw_mutable_receiver(p, args[n]))
                        sw_die(aline, "inout requires a mutable unobserved stored property");
                    if (sw_is_array(p, args[n].type)) sw_die(aline, "only whole variables can be passed inout");
                    if (explicit_field) sw_next(&p->lex);
                }
                if (!sw_inout_type(p, args[n].type))
                    sw_die(aline, "unsupported inout variable type");
                if (p->lex.t.kind == SW_SYM &&
                    (!strcmp(p->lex.t.text, "[") || !strcmp(p->lex.t.text, ".")))
                    sw_die(aline, "only whole variables can be passed inout");
                args[n].is_borrow = 1;
                n++;
            } else if (first && sw_bound_argument(p, first, n, &args[n], line, updates)) {
                n++;
            } else {
                int context = sw_argument_context(p, first, methods, names, count, labels, n);
                if (generic && n < (unsigned)generic->nparams && p->lex.t.kind == SW_SYM &&
                    !strcmp(p->lex.t.text, ".") && sw_is_param(p, generic->ptypes[n])) {
                    /* A preceding argument can bind T before a shorthand case
                     * is parsed, e.g. (KeyedDecodingContainer<T>, T). */
                    for (unsigned i = 0; i < n; i++) {
                        int pattern = generic->ptypes[i];
                        if (sw_inference_pattern(p, pattern) != generic->ptypes[n]) continue;
                        int actual = args[i].type;
                        if (pattern != generic->ptypes[n]) actual = sw_inference_pattern(p, actual);
                        if (sw_is_enum(p, actual)) {
                            context = actual;
                            break;
                        }
                    }
                }
                args[n++] = context < 0 ? sw_expr(p, 1) : sw_typed_expr(p, context);
            }
            if (!sw_accept_sym(p, ",")) break;
            if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, ")")) break;
        }
    }
    if (!bare) sw_expect_sym(p, ")");
    /* Match a required trailing callback against the full label list.
     * An already complete call may be followed by an if/guard body. */
    if (first && n < 16 && p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "{")) {
        int callback = -1, escaping = 0;
        char label[48] = "";
        for (int i = 0; i < count; i++) {
            SwFunc *m = &methods[i];
            if (m->is_getter || m->is_generic || strcmp(first->name, m->name)) continue;
            int positions[16];
            if (!bare && sw_match_labels(m, names[i], labels, n, positions)) {
                callback = -1;
                break;
            }
            for (int k = m->nparams - 1; k >= 0; k--) {
                int type = m->ptypes[k];
                if (sw_is_optional(p, type)) type = p->types[type].inner;
                if (type < 0 || p->types[type].kind != SW_T_CALLBACK) continue;
                strcpy(labels[n], names[i][k]);
                if (!sw_match_labels(m, names[i], labels, n + 1, positions) || positions[n] != k) continue;
                if (callback >= 0 && (callback != type || strcmp(label, labels[n])))
                    sw_die(line, "ambiguous trailing closure for '%s'", first->name);
                callback = type;
                escaping |= (m->escaping_mask & (1u << k)) || sw_is_optional(p, m->ptypes[k]);
                strcpy(label, labels[n]);
                break;
            }
        }
        if (callback >= 0) {
            strcpy(labels[n], label);
            args[n++] = escaping ? sw_closure_value(p, callback, p->lex.t.line) :
                                   sw_argument_closure(p, callback, p->lex.t.line, updates);
        } else if (bare) sw_die(line, "no matching trailing closure for '%s'", first->name);
    }
    *out_n = n;
}



void sw_isolated_args(SwiftParser *p, SwFunc *m, char labels[16][48], SwVal *args, unsigned *n, int line) {
    SwGeneric *g = &p->generics[m->gen_index];
    sw_contextual_args(p, args, n, line, labels, m, m, &g->param_labels, 1, g, NULL);
}

void sw_labeled_args(SwiftParser *p, SwVal *args, unsigned *out_n,
                            int line, char labels[16][48]) {
    sw_contextual_args(p, args, out_n, line, labels, NULL, NULL, NULL, 0, NULL, NULL);
}

void sw_parse_call_args(SwiftParser *p, SwVal *args, unsigned *out_n, int line) {
    sw_labeled_args(p, args, out_n, line, NULL);
}

/* Top-level code runs on the main thread. Do not silently dispatch a
 * synchronous class access from an unrelated function or actor handler. */
int sw_struct_setter_visible(SwiftParser *p, SwStruct *sd, int fi, int line) {
    SwField *field = &sd->fields[fi];
    if (field->setter_file) return field->setter_file == sw_source_file(line);
    return !field->private_set || p->type_scope == sd->type_id;
}

int sw_class_setter_visible(SwiftParser *p, SwClass *cd, int fi, int line) {
    if (cd->fields[fi].setter_file) return cd->fields[fi].setter_file == sw_source_file(line);
    if (!cd->fields[fi].private_set) return 1;
    SwVar *self = sw_find_var(p, "self");
    return self && self->type == cd->type_id;
}

void sw_check_class_isolation(SwiftParser *p, SwClass *cd, int line) {
    if (cd->main_actor && !p->in_top_level && !p->in_main_actor)
        sw_die(line, "access to @MainActor class '%s' requires main actor isolation", cd->name);
}

static uint16_t sw_make_lock(SwiftParser *p, int type, int line) {
    if (!p->types[type].ref) return sw_alloc_words(p, 1, "NSLock", line);
    uint16_t cls = sw_objc_lookup(p, "objc_getClass", "NSRecursiveLock");
    return sw_objc_send(p, "NSRecursiveLock", "new", cls, NULL, 0);
}

static uint16_t sw_actor_initialize(SwiftParser *p, SwActor *ac, int id,
                                    SwVal *args, unsigned nargs, int line);

static void sw_init_class_fields(SwiftParser *p, SwClass *cd, uint16_t obj, int line) {
    if (!cd->has_init && cd->view_parent)
        sw_init_class_fields(p, &p->classes[p->types[cd->view_parent].ref], obj, line);
    for (int i = 0; i < cd->nfields - cd->inherited_fields; i++) {
        if (!sw_field_has_default(cd, i) || cd->lazy_field[i]) continue;
        /* The zero-filled object already contains the empty (base, count) pair. */
        if (!cd->field_core[i] && p->types[cd->fields[i].type].kind == SW_T_DICT) continue;
        SwTKind kind = p->types[cd->fields[i].type].kind;
        if (cd->field_core[i]) {
            int type = cd->fields[i].type;
            SwVal field = sw_call_flat(p, cd->field_core[i], NULL, 0, type, NULL, 0, line);
            field = sw_copy_aggregate_field(p, field, type, line);
            /* The call result is temporary. Give the stored field its own
             * reference before the construction statement is cleaned up. */
            SwVal target = {.type = type, .n = field.n, .lv_mem = 1, .lv_base = obj,
                            .lv_byte_off = cd->field_off[i] * 8};
            sw_store_binding(p, target, field, line);
            continue;
        }
        if (kind == SW_T_DATA && cd->deferred_fields[i].t.kind != SW_STR) continue;
        if (kind == SW_T_STRING || kind == SW_T_DATA) {
            SwVal str = sw_literal_value(p, &cd->deferred_fields[i].t, line);
            for (int j = 0; j < str.n; j++)
                sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), obj, WIRE_NONE, str.w[j], (cd->field_off[i] + j) * 8);
            continue;
        }
        uint16_t initial;
        if (kind == SW_T_ACTOR) {
            SwActor *child = &p->actors[p->types[cd->fields[i].type].ref];
            if (child->scalar_storage) {
                uint16_t state = sw_alloc_words(p, child->nfields + 1, child->name, line);
                for (int j = 0; j < child->nfields; j++)
                    sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), state, WIRE_NONE, sw_const(child->defaults[j]), (j+1)*8);
                sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), obj, WIRE_NONE, state, cd->field_off[i]*8);
                continue;
            }
            if (!p->in_top_level || child->next_construct >= child->ninstances)
                sw_die(line, "class with actor fields requires a top-level construction site");
            int id = child->next_construct++;
            SwVal empty[1];
            (void)sw_actor_initialize(p, child, id, empty, 0, line);
            initial = sw_const(id);
        } else if (kind == SW_T_LOCK) initial = sw_make_lock(p, cd->fields[i].type, line);
        else if (kind == SW_T_NS_APPLICATION || kind == SW_T_USER_DEFAULTS || kind == SW_T_NOTIFICATION_CENTER ||
                 kind == SW_T_FILE_MANAGER || kind == SW_T_URL_SESSION)
            initial = sw_system_singleton(p, kind, line);
        else initial = sw_const(cd->defaults[i]);
        sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), obj, WIRE_NONE, initial, cd->field_off[i] * 8);
    }
}

static SwVal sw_make_class(SwiftParser *p, SwClass *cd, SwVal *args, unsigned nargs, int line) {
    return sw_make_class_with_init(p, cd, cd->has_init ? &cd->init : NULL, args, nargs, line);
}

static SwVal sw_invoke_initializer(SwiftParser *p, SwClass *cd, SwFunc *init, uint16_t obj,
                                   SwVal *args, unsigned nargs, int value_abi, int line) {
    if (init->main_actor && !p->in_top_level && !p->in_main_actor)
        sw_die(line, "initializer of '%s' requires main actor isolation", cd->name);
    uint16_t flat[MAX_CALL_ARGS];
    unsigned nf = 0;
    flat[nf++] = obj;
    for (unsigned i = 0; i < nargs; i++) {
        SwVal a = sw_convert(p, args[i], init->ptypes[i], line);
        if (a.n != sw_type_nvals(p, init->ptypes[i]))
            sw_die(line, "argument %u of class '%s' init has the wrong shape",
                   i, cd->name);
        if (value_abi) {
            if (nf + sw_value_arg_count(a.n) > MAX_CALL_ARGS)
                sw_die(line, "too many flattened arguments");
            nf += sw_value_args(p, &a, flat + nf, line);
            continue;
        }
        for (int j = 0; j < a.n; j++) {
            if (nf == MAX_CALL_ARGS) sw_die(line, "too many flattened arguments");
            flat[nf++] = a.w[j];
        }
    }
    return sw_call_flat(p, init->core, flat, nf, init->ret_type, NULL, 0, line);
}

SwVal sw_make_class_with_init(SwiftParser *p, SwClass *cd, SwFunc *init, SwVal *args, unsigned nargs, int line) {
    if (cd->url_protocol) sw_die(line, "URLProtocol instance construction requires Foundation runtime dispatch");
    sw_check_class_isolation(p, cd, line);
    int value_abi = init && !cd->from_generic && !init->is_generic;
    if (init && init->is_generic)
        init = sw_generic_instantiate(p, &p->generics[init->gen_index],
                                      args, nargs, line);
    if (init) {
        nargs = sw_fill_defaults(p, init, args, nargs, line);
        if ((int)nargs != init->nparams)
            sw_die(line, "class '%s' init expects %d arguments, got %u",
                   cd->name, init->nparams, nargs);
    } else if (cd->appkit_controller == SW_NATIVE_WINDOW) {
        if (nargs != 3) sw_die(line, "expected NSWindow content rectangle, style and backing arguments");
    } else if (nargs != 0 && !(cd->view_dealloc && nargs == 1)) {
        sw_die(line, "class '%s' has no init taking arguments", cd->name);
    }
    uint16_t obj = sw_alloc_object(p, cd, line);
    sw_init_class_fields(p, cd, obj, line);
    if (!init && cd->appkit_controller == SW_NATIVE_WINDOW) {
        uint16_t native = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), obj, WIRE_NONE, WIRE_NONE, 0);
        uint16_t actual = sw_window_init(p, native, args);
        sw_require_objc(sw_compare(CC_EQ, actual, native), line);
    } else if (!init && cd->appkit_controller) sw_die(line, "expected explicit AppKit controller initializer");
    else if (!init && cd->view_dealloc) {
        uint16_t native = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), obj, WIRE_NONE, WIRE_NONE, 0);
        SwVal frame = {.type = sw_named_type(p, "CGRect"), .n = 4};
        if (nargs) frame = args[0];
        else for (int i = 0; i < 4; i++) frame.w[i] = sw_const(0);
        uint16_t actual = sw_view_frame(p, native, frame, line);
        sw_require_objc(sw_compare(CC_EQ, actual, native), line);
    }
    if (init) {
        SwVal status = sw_invoke_initializer(p, cd, init, obj, args, nargs, value_abi, line);
        if (init->is_failable) {
            uint16_t instance = sw_node(OP_MUX, FLAG_PURE, 0, obj, sw_const(0), status.w[0], 0);
            SwVal result = {.type = sw_type_intern(p, SW_T_OPTIONAL, 0, cd->type_id),
                            .n = 2, .w = {status.w[0], instance}};
            sw_owned_result(p, result, line);
            return result;
        }
        if (init->ret_type >= 0 && p->types[init->ret_type].kind == SW_T_EFFECT_RESULT) {
            /* The initializer returns a success tag and Void. On failure
             * the partially constructed object must never escape. */
            int type = sw_type_intern(p, SW_T_EFFECT_RESULT, SW_THROWS, cd->type_id);
            uint16_t instance = sw_node(OP_MUX, FLAG_PURE, 0, obj, sw_const(0), sw_effect_success(status.w[0]), 0);
            SwVal tagged = {.type = type, .n = 2, .w = {status.w[0], instance}};
            sw_owned_result(p, tagged, line);
            return sw_effect_result(p, tagged, p->try_mode, line);
        }
    }
    SwVal out;
    memset(&out, 0, sizeof(out));
    out.type = cd->type_id;
    out.n = 1;
    out.w[0] = obj;
    sw_owned_result(p, out, line);
    return out;
}



static unsigned sw_labeled_defaults(SwiftParser *p, SwFunc *f, char expected[16][48],
                                    char labels[16][48], SwVal *args, unsigned n, int line);

static SwFunc *sw_class_init_arguments(SwiftParser *p, SwClass *cd, SwVal *args, unsigned *nargs, int line) {
    char labels[16][48];
    sw_labeled_args(p, args, nargs, line, labels);
    SwFunc *chosen = NULL;
    int best = 0, tied = 0;
    char (*expected)[48] = NULL;
    for (int i = -1; i < cd->nmethods; i++) {
        SwFunc *m = i < 0 ? &cd->init : &cd->methods[i];
        char (*names)[48] = i < 0 ? cd->init_labels : cd->method_labels[i];
        int positions[16];
        if (strcmp(m->name, "init") || !sw_match_labels(m, names, labels, *nargs, positions)) continue;
        int cost = m->nparams - (int)*nargs;
        for (unsigned j = 0; j < *nargs; j++) {
            int want = m->ptypes[positions[j]];
            if (args[j].type != want) cost += sw_is_param(p, want) ? 1 : 2;
        }
        if (chosen && cost > best) continue;
        if (chosen && cost == best) { tied = 1; continue; }
        best = cost;
        tied = 0;
        chosen = m;
        expected = names;
    }
    if (tied) sw_die(line, "ambiguous initializer for '%s'", cd->name);
    if (!chosen) sw_die(line, "no matching initializer for '%s'", cd->name);
    *nargs = sw_labeled_defaults(p, chosen, expected, labels, args, *nargs, line);
    return chosen;
}

void sw_super_init(SwiftParser *p, int coder, int line) {
    SwClass *cd = &p->classes[p->types[p->type_scope].ref];
    int parent = cd->swift_parent ? cd->swift_parent : cd->view_parent;
    if (!parent) {
        sw_native_view_init(p, coder, line);
        return;
    }
    SwClass *base = &p->classes[p->types[parent].ref];
    sw_expect_word(p, "super");
    sw_expect_sym(p, ".");
    sw_expect_word(p, "init");
    SwVal args[16];
    unsigned n = 0;
    SwFunc *init = sw_class_init_arguments(p, base, args, &n, line);
    if (init->is_convenience || init->is_generic || (init->is_failable && !coder) ||
        (init->ret_type >= 0 && p->types[init->ret_type].kind == SW_T_EFFECT_RESULT))
        sw_die(line, "expected compatible designated superclass initializer");
    uint16_t state = sw_read_slot(0);
    sw_init_class_fields(p, base, state, line);
    SwVal status = sw_invoke_initializer(p, base, init, state, args, n, 1, line);
    if (init->is_failable) {
        uint32_t ok = cf_new_label(line);
        sw_node(OP_BRNZ, 0, 0, status.w[0], WIRE_NONE, WIRE_NONE, ok);
        sw_node(OP_RET, 0, 0, sw_const(0), WIRE_NONE, WIRE_NONE, 0);
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, ok);
    }
    (void)sw_accept_sym(p, ";");
}

/* A forwarding convenience initializer passes its allocated receiver to
 * the designated initializer. Only the latter owns partial-field cleanup. */
void sw_delegate_class_init(SwiftParser *p, SwClass *cd, int line) {
    int mode = 0;
    if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "try")) {
        sw_next(&p->lex);
        mode = sw_accept_sym(p, "!") ? 2 : 3;
    }
    sw_expect_word(p, "self");
    sw_expect_sym(p, ".");
    sw_expect_word(p, "init");
    SwVal args[16];
    unsigned n = 0;
    SwFunc *init = sw_class_init_arguments(p, cd, args, &n, line);
    if (init->is_convenience || init->is_generic || init->is_failable)
        sw_die(line, "expected delegation to a non-generic designated initializer");
    SwVal status = sw_invoke_initializer(p, cd, init, sw_read_slot(0), args, n, 1, line);
    unsigned mask = p->class_init_mask_slot;
    p->class_init_mask_slot = 0;
    (void)sw_effect_result(p, status, mode, line);
    p->class_init_mask_slot = mask;
    if (mask) for (int i = 0; i * 64 < cd->nfields; i++) sw_write_slot(mask + i, sw_const(sw_field_mask(cd, i)));
    (void)sw_accept_sym(p, ";");
}

SwVal sw_class_construct(SwiftParser *p, SwClass *cd, int line) {
    SwVal args[64];
    unsigned nargs = 0;
    if (cd->view_dealloc && !cd->has_init) {
        sw_expect_sym(p, "(");
        if (cd->appkit_controller == SW_NATIVE_WINDOW) nargs = sw_window_arguments(p, args, line);
        else if (!sw_accept_sym(p, ")")) {
            sw_foundation_label(p, "frame");
            args[nargs++] = sw_typed_expr(p, sw_named_type(p, "CGRect"));
            sw_expect_sym(p, ")");
        }
        return sw_make_class(p, cd, args, nargs, line);
    }
    if (!cd->from_generic && (cd->init.is_failable || sw_class_method_index(cd, "init") >= 0)) {
        SwFunc *chosen = sw_class_init_arguments(p, cd, args, &nargs, line);
        return sw_make_class_with_init(p, cd, chosen, args, nargs, line);
    }
    sw_parse_call_args(p, args, &nargs, line);
    return sw_make_class(p, cd, args, nargs, line);
}


static SwVal sw_string_array_constant(SwiftParser *p, int type, const SwToken *token, int line) {
    SwLexer saved = p->lex;
    p->lex.pos = token->raw_pos;
    p->lex.line = token->line;
    SwToken items[SW_MAX_ARRAY];
    int n = sw_static_strings(p, (int)token->value, items);
    p->lex = saved;
    uint16_t base = n ? sw_field_arena_alloc_words(p, sw_const(2 * n), line) : sw_const(0);
    for (int i = 0; i < n; i++) {
        SwVal value = sw_literal_value(p, &items[i], line);
        for (int j = 0; j < 2; j++)
            sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), base, WIRE_NONE,
                    value.w[j], (2 * i + j) * 8);
    }
    return (SwVal){.type = type, .n = 2, .w = {base, sw_const(n)}};
}

static SwVal sw_static_init_value(SwiftParser *p, SwStaticLet *item, int line) {
    if (item->main_actor && !p->in_top_level && !p->in_main_actor)
        sw_die(line, "access to '%s' requires main actor isolation", item->name);
    uint16_t base = sw_call_raw(p, item->init_core, NULL, 0, line);
    SwVal value = {.type = item->type, .n = sw_type_nvals(p, item->type)};
    if (item->mutable_storage && (!item->private_set || p->static_owner == item->owner)) {
        value.lv_mem = 1;
        value.lv_base = sw_node(OP_ADD, FLAG_PURE, 0, base, sw_const(8), WIRE_NONE, 0);
    }
    for (int i = 0; i < value.n; i++)
        value.w[i] = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), base, WIRE_NONE, WIRE_NONE, 8 * (i + 1));
    return value;
}

static SwVal sw_format_uuid(SwiftParser *p, SwVal uuid, int lower, int persistent, int line);

static int sw_init_matches(SwLexer lex, SwInitializer *init, uint64_t *mask);

static SwVal sw_construct_struct(SwiftParser *p, SwStruct *sd, int line) {
    if (sd->main_actor && !p->in_top_level && !p->in_main_actor)
        sw_die(line, "constructing '%s' requires main actor isolation", sd->name);
    if (sd->from_generic && !sd->initializers && p->gen_types[sd->gen_tpl].has_init)
        sw_specialize_initializer(p, sd, &p->gen_types[sd->gen_tpl], line);
    sw_expect_sym(p, "(");
    if (p->imports_graphics && !strcmp(sd->name, "CGRect") && sd->total_nvals == 4 &&
        p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "x")) {
        static const char *const labels[] = {"x", "y", "width", "height"};
        SwVal rect = {.type = sd->type_id, .n = 4};
        for (int i = 0; i < 4; i++) {
            if (i) sw_expect_sym(p, ",");
            sw_foundation_label(p, labels[i]);
            rect.w[i] = sw_convert(p, sw_typed_expr(p, SW_TYPE_DOUBLE), SW_TYPE_DOUBLE, line).w[0];
        }
        sw_expect_sym(p, ")");
        return rect;
    }
    if (!strcmp(sd->name, "SIMD16<UInt8>")) {
        sw_expect_word(p, "repeating");
        sw_expect_sym(p, ":");
        int byte = sw_type_intern(p, SW_T_UINT8, 0, 0);
        SwVal value = sw_convert(p, sw_typed_expr(p, byte), byte, line);
        sw_expect_sym(p, ")");
        uint16_t word = sw_node(OP_MUL, FLAG_PURE, 0, value.w[0], sw_const(0x0101010101010101LL), WIRE_NONE, 0);
        return (SwVal){.type = sd->type_id, .n = 2, .w = {word, word}};
    }
    if (sd->option_set && sw_accept_sym(p, ")"))
        return sw_option_value(p, sd->type_id, sw_const(0), line);
    /* Extension initializers preserve the synthesized memberwise initializer. */
    for (SwInitializer *it = sd->initializers; it; it = it->next)
        if (!it->in_extension || sw_init_matches(p->lex, it, NULL))
            return sw_explicit_init(p, sd->type_id, 0, line);
    SwVal init;
    memset(&init, 0, sizeof(init));
    init.type = sd->type_id;
    init.n = sd->total_nvals;
    int set[SW_MAX_STRUCT_FIELDS];
    memset(set, 0, sizeof(set));
    int next_field = 0;
    if (!(p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, ")"))) {
        for (;;) {
            int idx = -1;
            SwSave save = {p->lex.pos, p->lex.line, p->lex.t};
            if (p->lex.t.kind == SW_ID) {
                SwToken lab = p->lex.t;
                sw_next(&p->lex);
                if (sw_accept_sym(p, ":")) {
                    for (int f = 0; f < sd->nfields; f++)
                        if (!strcmp(sd->fields[f].name, lab.text)) { idx = f; break; }
                    if (idx < 0)
                        sw_die(lab.line, "struct '%s' has no field '%s'",
                               sd->name, lab.text);
                } else {
                    p->lex.pos = save.pos;
                    p->lex.line = save.line;
                    p->lex.t = save.t;
                }
            }
            if (idx < 0) idx = next_field;
            if (idx >= sd->nfields)
                sw_die(p->lex.t.line, "too many arguments to '%s'", sd->name);
            if (set[idx]) sw_die(line, "duplicate initializer argument '%s'", sd->fields[idx].name);
            if (sd->fields[idx].is_let && sd->defaults[idx].kind != SW_EOF)
                sw_die(line, "cannot override a constant field default");
            next_field = idx + 1;
            SwVal arg = sw_typed_expr(p, sd->fields[idx].type);
            arg = sw_convert(p, arg, sd->fields[idx].type, line);
            int fn = sw_type_nvals(p, sd->fields[idx].type);
            if (arg.n != fn)
                sw_die(line, "struct field has the wrong shape");
            arg = sw_copy_aggregate_field(p, arg, sd->fields[idx].type, line);
            for (int j = 0; j < fn; j++)
                init.w[sd->field_off[idx] + j] = arg.w[j];
            set[idx] = 1;
            if (!sw_accept_sym(p, ",")) break;
        }
    }
    sw_expect_sym(p, ")");
    for (int f = 0; f < sd->nfields; f++) {
        if (set[f]) continue;
        SwVal value = sw_struct_default(p, sd, f, line);
        value = sw_copy_aggregate_field(p, value, sd->fields[f].type, line);
        for (int j = 0; j < value.n; j++) init.w[sd->field_off[f] + j] = value.w[j];
    }
    return init;
}

SwVal sw_default_struct(SwiftParser *p, int type, int pos, int line) {
    SwLexer saved = p->lex;
    sw_nest_enter(p, line);
    p->lex.pos = pos;
    p->lex.line = line;
    sw_next(&p->lex);
    SwVal value = sw_construct_struct(p, &p->structs[p->types[type].ref], line);
    p->lex = saved;
    sw_nest_leave(p);
    return sw_convert(p, value, type, line);
}

static int sw_builtin_visible(SwiftParser *p, int i, int owner, int line) {
    return p->builtin_method_owner[i] == owner &&
           (!p->builtin_method_file[i] || p->builtin_method_file[i] == sw_source_file(line)) &&
           (!p->builtin_private[i] || p->type_scope == owner);
}

static SwFunc *sw_builtin_method(SwiftParser *p, int owner, const char *name, int line) {
    int hidden = 0;
    for (int i = 0; i < p->builtin_method_count; i++) {
        if (p->builtin_method_owner[i] != owner || strcmp(p->builtin_methods[i].name, name)) continue;
        if (sw_builtin_visible(p, i, owner, line)) return &p->builtin_methods[i];
        if (p->builtin_private[i] && p->builtin_method_file[i] == sw_source_file(line))
            hidden = 1;
    }
    if (hidden) sw_die(line, "private extension method '%s'", name);
    return NULL;
}

static SwVal sw_default_value(SwiftParser *p, int type, SwToken *token, int line) {
    if (p->types[type].kind == SW_T_FILE_MANAGER)
        return (SwVal){.type = type, .n = 1, .w = {sw_system_singleton(p, SW_T_FILE_MANAGER, line)}};
    if (token->kind == SW_ACTOR_DEFAULT)
        return sw_actor_instance(p, &p->actors[p->types[type].ref], token->value, line);
    if (token->kind == SW_STRUCT_DEFAULT)
        return sw_default_struct(p, type, token->value, token->line);
    if (token->kind == SW_UUID_DEFAULT)
        return sw_format_uuid(p, sw_make_uuid(p, line), token->value, 1, line);
    if (token->kind == SW_ENUM_LITERAL_DEFAULT) {
        SwEnum *en = &p->enums[p->types[type].ref];
        int ci = sw_enum_case_index(p, en, token->text, line);
        SwLexer saved = p->lex;
        sw_nest_enter(p, line);
        p->lex.pos = token->value;
        p->lex.line = token->line;
        sw_next(&p->lex);
        SwVal value = sw_enum_value(p, en, ci, token->line);
        p->lex = saved;
        sw_nest_leave(p);
        return value;
    }
    if (token->kind == SW_ENUM_DEFAULT || token->kind == SW_ENUM_SCALAR_DEFAULT) {
        SwVal value = {.type = type, .n = sw_type_nvals(p, type), .w = {sw_const(token->value)}};
        for (int i = 1; i < value.n; i++) value.w[i] = sw_const(0);
        if (token->kind == SW_ENUM_SCALAR_DEFAULT) {
            SwEnum *en = &p->enums[p->types[type].ref];
            int ci = sw_enum_case_index(p, en, token->text, line);
            value.w[0] = sw_const(en->cases[ci].value);
            value.w[1] = sw_const(token->value);
        }
        return value;
    }
    if (token->kind == SW_FIELD_INIT)
        return sw_call_flat(p, (unsigned)token->value, NULL, 0, type, NULL, 0, line);
    if (token->kind == SW_STATIC_INIT)
        return sw_static_init_value(p, &p->static_lets[token->value], line);
    if (sw_is_class(p, type)) {
        SwVal args[16];
        return sw_make_class(p, &p->classes[p->types[type].ref], args, 0, line);
    }
    if (p->types[type].kind == SW_T_JSON_ENCODER) return sw_new_json_encoder(p, line);
    if (p->types[type].kind == SW_T_DATE) return sw_date_now(p, line);
    if (p->types[type].kind == SW_T_UUID) return sw_make_uuid(p, line);
    if (sw_is_optional(p, type)) {
        if (token->kind == SW_SYM && !strcmp(token->text, "[")) {
            int dict = p->types[p->types[type].inner].kind == SW_T_DICT;
            SwVal empty = {.type = dict ? SW_TYPE_EMPTY_DICT : SW_TYPE_EMPTY_ARRAY, .n = 2,
                           .w = {sw_const(0), sw_const(0)}};
            return sw_convert(p, empty, type, line);
        }
        return sw_optional_none(p, type, line);
    }
    if (p->types[type].kind == SW_T_DATA && token->kind == SW_STR) {
        SwVal bytes = sw_literal_value(p, token, line);
        bytes.type = sw_type_intern(p, SW_T_UTF8, 0, 0);
        return sw_materialize_field_payload(p, bytes, type, line);
    }
    if (sw_is_string(p, type))
        return sw_literal_value(p, token, line);
    if (token->kind == SW_STATIC_STRINGS)
        return sw_string_array_constant(p, type, token, line);
    if (p->types[type].kind == SW_T_CALLBACK && token->kind == SW_SYM)
        return sw_noop_value(p, type, line);
    if (token->kind == SW_SYM)
        return sw_convert(p, (SwVal){.type = p->types[type].kind == SW_T_DICT ?
                          SW_TYPE_EMPTY_DICT : SW_TYPE_EMPTY_ARRAY, .n = 2,
                          .w = {sw_const(0), sw_const(0)}}, type, line);
    return (SwVal){.type = type, .n = 1, .w = {sw_const(token->value)}};
}

SwVal sw_struct_default(SwiftParser *p, SwStruct *sd, int i, int line) {
    if (sd->defaults[i].kind == SW_EOF && !sd->fields[i].is_let && sw_is_optional(p, sd->fields[i].type))
        return sw_convert(p, (SwVal){.type = SW_TYPE_NIL}, sd->fields[i].type, line);
    if (sd->defaults[i].kind == SW_EOF)
        sw_die(line, "missing field '%s' in '%s' initializer", sd->fields[i].name, sd->name);
    return sw_default_value(p, sd->fields[i].type, &sd->defaults[i], line);
}

static int sw_init_argument(SwLexer *lex, const char *label) {
    if (lex->t.kind == SW_SYM && !strcmp(lex->t.text, ")")) return 0;
    if (lex->t.kind == SW_ID) {
        SwLexer look = *lex;
        sw_next(&look);
        if (look.t.kind == SW_SYM && !strcmp(look.t.text, ":")) {
            if (strcmp(lex->t.text, label)) return 0;
            sw_next(&look);
            *lex = look;
            return 1;
        }
    }
    return !strcmp(label, "_");
}

unsigned sw_pack_value(SwiftParser *p, const SwVal *value, uint16_t *args, int indirect, int line) {
    if (indirect) {
        uint16_t address = sw_stack_buffer(p, value->n * 8);
        for (int i = 0; i < value->n; i++)
            sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), address, WIRE_NONE, value->w[i], i * 8);
        args[0] = address;
        return 1;
    }
    if (value->n > MAX_CALL_ARGS) sw_die(line, "too many flattened arguments");
    memcpy(args, value->w, value->n * sizeof(*args));
    return value->n;
}

/* Match labels before emitting argument expressions. Nested calls and
 * collection literals can contain commas of their own. */
static int sw_call_matches(SwLexer lex, int count, char labels[][48], SwToken *defaults, uint64_t *mask) {
    if (mask) *mask = 0;
    for (int i = 0; i < count; i++) {
        if (!sw_init_argument(&lex, labels[i])) {
            if (!defaults || defaults[i].kind == SW_EOF) return 0;
            continue;
        }
        if (mask) *mask |= UINT64_C(1) << i;
        int depth = 0;
        while (lex.t.kind != SW_EOF) {
            if (lex.t.kind == SW_SYM) {
                const char *s = lex.t.text;
                if (!depth && (!strcmp(s, ",") || !strcmp(s, ")"))) break;
                if (!strcmp(s, "(") || !strcmp(s, "[") || !strcmp(s, "{")) depth++;
                if (!strcmp(s, ")") || !strcmp(s, "]") || !strcmp(s, "}")) depth--;
            }
            sw_next(&lex);
        }
        if (lex.t.kind == SW_SYM && !strcmp(lex.t.text, ",")) sw_next(&lex);
    }
    return lex.t.kind == SW_SYM && !strcmp(lex.t.text, ")");
}

static int sw_init_matches(SwLexer lex, SwInitializer *init, uint64_t *mask) {
    return sw_call_matches(lex, init->nparams, init->labels, init->defaults, mask);
}

static SwVal sw_call_initializer(SwiftParser *p, int owner, int delegating, int line,
                                 SwInitializer *list, SwInitializer *init, const char *owner_name,
                                 SwVal *supplied, uint64_t mask) {
    uint16_t args[MAX_CALL_ARGS];
    unsigned n = 0;
    if (init->main_actor && !p->in_top_level && !p->in_main_actor)
        sw_die(line, "call to @MainActor initializer outside the main actor");
    if (delegating) {
        SwInitializer *caller = list;
        while (caller && &g_cf.cores[caller->core] != p->core) caller = caller->next;
        if (!caller) sw_die(line, "self.init outside a struct initializer");
        for (SwInitializer *target = init; target; target = target->delegate)
            if (target == caller) sw_die(line, "cyclic initializer delegation in '%s'", owner_name);
        caller->delegate = init;
    }
    int next = 0, trailing = 0;
    for (int i = 0; i < init->nparams; i++) {
        int type = init->types[i];
        const char *name = init->labels[i];
        SwVal value;
        if (supplied && (mask & (UINT64_C(1) << i))) {
            value = sw_convert(p, supplied[next++], type, line);
        } else if (!supplied && sw_init_argument(&p->lex, name)) {
            value = sw_convert(p, sw_typed_expr(p, type), type, line);
            if (!sw_accept_sym(p, ",") && !(p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, ")")))
                sw_die(line, "expected comma between initializer arguments");
        } else if (!supplied && i + 1 == init->nparams && p->types[type].kind == SW_T_CALLBACK &&
                   init->defaults[i].kind == SW_EOF && sw_accept_sym(p, ")")) {
            if (p->lex.t.kind != SW_SYM || strcmp(p->lex.t.text, "{"))
                sw_die(line, "missing initializer argument '%s'", name);
            trailing = 1;
            value = sw_closure_value(p, type, line);
        } else {
            SwToken *token = &init->defaults[i];
            if (token->kind == SW_EOF) sw_die(line, "missing initializer argument '%s'", name);
            value = sw_default_value(p, type, token, line);
        }
        int indirect = (init->indirect >> i) & 1;
        if (value.n != sw_type_nvals(p, type) || n + (indirect ? 1 : value.n) > MAX_CALL_ARGS)
            sw_die(line, "initializer argument has the wrong shape");
        n += sw_pack_value(p, &value, args + n, indirect, line);
    }
    if (!trailing) sw_expect_sym(p, ")");
    int result = init->throwing ? sw_type_intern(p, SW_T_EFFECT_RESULT, SW_THROWS, owner) : owner;
    if (init->failable) result = sw_type_intern(p, SW_T_OPTIONAL, 0, owner);
    SwVal value = sw_call_flat(p, init->core, args, n, result, NULL, 0, line);
    return sw_effect_result(p, value, p->try_mode, line);
}

/* When labels alone cannot distinguish overloads, evaluate supplied
 * expressions once. Emit omitted defaults only for the selected signature. */
static SwVal sw_overloaded_init(SwiftParser *p, int owner, int delegating, int line,
                                SwInitializer *list, SwInitializer *first, const char *name) {
    SwLexer start = p->lex;
    SwVal supplied[SW_MAX_STRUCT_FIELDS];
    int collections[SW_MAX_STRUCT_FIELDS];
    int conflicting[SW_MAX_STRUCT_FIELDS] = {0};
    int expected[SW_MAX_STRUCT_FIELDS];
    int matched = 0;
    for (SwInitializer *it = list; it; it = it->next) {
        uint64_t mask;
        if (!sw_init_matches(start, it, &mask)) continue;
        int j = 0;
        for (int i = 0; i < it->nparams; i++) {
            if (!(mask & (UINT64_C(1) << i))) continue;
            if (!matched) expected[j] = it->types[i];
            else if (expected[j] != it->types[i]) expected[j] = SW_TYPE_INVALID;
            if (!matched) collections[j] = SW_TYPE_INVALID;
            int type = it->types[i];
            if (sw_is_optional(p, type)) type = p->types[type].inner;
            if (type >= 0) {
                SwTKind kind = p->types[type].kind;
                if (kind == SW_T_ARRAY || kind == SW_T_VALUE_ARRAY || kind == SW_T_DICT || kind == SW_T_SET) {
                    if (collections[j] >= 0 && collections[j] != type) conflicting[j] = 1;
                    collections[j] = type;
                }
            }
            j++;
        }
        matched++;
    }
    int count = 0;
    for (int i = 0; i < first->nparams; i++) {
        if (!sw_init_argument(&p->lex, first->labels[i])) continue;
        /* A collection literal still provides context when overloads
         * disagree on scalar versus collection parameters. */
        if (expected[count] < 0 && !conflicting[count] && p->lex.t.kind == SW_SYM &&
            !strcmp(p->lex.t.text, "[")) expected[count] = collections[count];
        supplied[count] = sw_typed_expr(p, expected[count]);
        count++;
        if (!sw_accept_sym(p, ",")) break;
    }
    SwInitializer *best = NULL;
    int score = 0, tied = 0;
    uint64_t selected = 0;
    for (SwInitializer *it = list; it; it = it->next) {
        uint64_t mask;
        if (!sw_init_matches(start, it, &mask)) continue;
        int cost = it->nparams - count, j = 0;
        for (int i = 0; i < it->nparams; i++) {
            if (!(mask & (UINT64_C(1) << i))) continue;
            if (j == count) { j = -1; break; }
            int have = supplied[j++].type, want = it->types[i];
            if (have == want || (sw_is_array(p, have) && sw_is_array(p, want))) continue;
            if (sw_is_optional(p, want) && (have == SW_TYPE_NIL || p->types[want].inner == have)) cost++;
            else { j = -1; break; }
        }
        if (j != count) continue;
        if (!best || cost < score) {
            best = it;
            selected = mask;
            score = cost;
            tied = 0;
        } else if (cost == score) tied = 1;
    }
    if (!best) sw_die(line, "no matching initializer for '%s'", name);
    if (tied) sw_die(line, "ambiguous initializer for '%s'", name);
    return sw_call_initializer(p, owner, delegating, line, list, best, name, supplied, selected);
}

SwVal sw_explicit_init(SwiftParser *p, int owner, int delegating, int line) {
    int ref = p->types[owner].ref;
    int is_enum = sw_is_enum(p, owner);
    SwInitializer *list = is_enum ? p->enums[ref].initializers : p->structs[ref].initializers;
    const char *owner_name = is_enum ? p->enums[ref].name : p->structs[ref].name;
    SwInitializer *init = list;
    if (init->next) {
        init = NULL;
        for (SwInitializer *candidate = list; candidate; candidate = candidate->next) {
            if (!sw_init_matches(p->lex, candidate, NULL)) continue;
            if (init) return sw_overloaded_init(p, owner, delegating, line, list, init, owner_name);
            init = candidate;
        }
        if (!init) sw_die(line, "no matching initializer for '%s'", owner_name);
    }
    return sw_call_initializer(p, owner, delegating, line, list, init, owner_name, NULL, 0);
}

/* Match supplied arguments once, in source order. A missing label may
 * skip a default before a required parameter. */
static int sw_match_labels(SwFunc *f, char expected[16][48], char labels[16][48],
                           unsigned n, int positions[16]) {
    unsigned used = 0;
    for (int i = 0; i < f->nparams; i++) {
        if (used < n && !strcmp(labels[used], expected[i])) positions[used++] = i;
        else if (!(f->default_mask & (1u << i))) return 0;
    }
    return used == n;
}

/* Arguments have already been evaluated once. Prefer exact matches to
 * optional promotion or a call that needs trailing defaults. */
static SwFunc *sw_select_method(SwiftParser *p, SwFunc *methods, char (*names)[16][48],
                                int count, const char *owner, SwFunc *first,
                                SwVal *args, unsigned n, char labels[16][48], int line) {
    SwFunc *best = NULL;
    int score = 0, tied = 0, candidates = 0;
    for (int i = 0; i < count; i++) {
        SwFunc *m = &methods[i];
        if (m->unavailable || m->is_getter || strcmp(first->name, m->name)) continue;
        if (methods == p->builtin_methods &&
            !sw_builtin_visible(p, i, p->builtin_method_owner[first - methods], line)) continue;
        char (*expected)[48] = names[i];
        candidates++;
        int positions[16];
        if (!sw_match_labels(m, expected, labels, n, positions)) continue;
        int cost = m->nparams - (int)n;
        unsigned j = 0;
        for (; j < n; j++) {
            int want = m->ptypes[positions[j]], have = args[j].type;
            if (want == have) continue;
            if (m->is_generic && have >= 0 &&
                (sw_is_param(p, want) ||
                 (want >= 0 && p->types[want].kind == SW_T_VALUE_ARRAY && sw_is_param(p, p->types[want].inner) &&
                  (sw_is_array(p, have) || p->types[have].kind == SW_T_VALUE_ARRAY)))) {
                /* A concrete exact match wins over a generic fallback. */
                cost++;
                continue;
            }
            if (sw_is_protocol(p, want) && sw_type_conforms(p, have, p->types[want].ref))
                cost++;
            else if (sw_is_optional(p, want) && (have == SW_TYPE_NIL || p->types[want].inner == have))
                cost++;
            else if (sw_is_array(p, want) && sw_is_array(p, have)) continue;
            else if (p->types[want].kind == SW_T_VALUE_ARRAY && have == SW_TYPE_EMPTY_ARRAY) cost++;
            else if (p->types[want].kind == SW_T_SET &&
                     (have == SW_TYPE_EMPTY_ARRAY || (args[j].array_literal && have >= 0 &&
                      p->types[have].inner == p->types[want].inner))) cost++;
            else break;
        }
        if (j != n) continue;
        if (!best || cost < score) {
            best = m;
            score = cost;
            tied = 0;
        } else if (cost == score) tied = 1;
    }
    if (candidates == 1) return first;
    if (!owner && (!best || tied))
        sw_die(line, "%s overload for '%s'", tied ? "ambiguous" : "no matching", first->name);
    if (!best || tied) sw_die(line, "%s overload for '%s.%s'",
                               tied ? "ambiguous" : "no matching", owner, first->name);
    return best;
}

/* Prefer a concrete overload when it accepts the supplied labels. */
static int sw_prefer_generic(SwiftParser *p, SwFunc *f, SwGeneric *g) {
    if (!g) return 0;
    if (!f) return 1;
    if (p->lex.t.kind != SW_SYM || strcmp(p->lex.t.text, "(")) return 0;
    SwLexer arguments = p->lex;
    sw_next(&arguments);
    for (unsigned i = 0; i < p->func_count; i++) {
        SwFunc *other = &p->funcs[i];
        if (other->is_getter || strcmp(other->name, f->name)) continue;
        if (sw_call_matches(arguments, other->nparams, p->function_labels[i], NULL, NULL)) return 0;
    }
    for (SwGeneric *other = g; other < p->generics + p->generic_count; other++)
        if (!other->owner_kind && !strcmp(other->name, g->name) &&
            sw_call_matches(arguments, other->nparams, other->param_labels, NULL, NULL)) return 1;
    return 0;
}

static SwVal sw_generic_call(SwiftParser *p, SwGeneric *g, int line) {
    if (g->static_owner && p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "(")) {
        SwGeneric *match = NULL;
        SwLexer arguments = p->lex;
        sw_next(&arguments);
        for (SwGeneric *other = g; other < p->generics + p->generic_count; other++) {
            if (other->owner_kind || other->static_owner != g->static_owner || strcmp(other->name, g->name)) continue;
            if (!sw_call_matches(arguments, other->nparams, other->param_labels, NULL, NULL)) continue;
            if (match) sw_die(line, "ambiguous generic overload '%s'", g->name);
            match = other;
        }
        if (match) g = match;
    }
    SwVal args[16];
    char labels[16][48];
    unsigned n = 0;
    sw_contextual_args(p, args, &n, line, labels, NULL, NULL, NULL, 0, g, NULL);
    /* A trailing () throws -> T argument can take its result type from
     * the surrounding typed expression before the generic is specialized. */
    if (g->nparams == (int)n + 1 &&
        p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "{") && g->ntypes == 1) {
        int result = p->expression_type;
        SwType callback = p->types[g->ptypes[n]];
        if (result >= 0 && result != SW_TYPE_VOID &&
            (callback.kind == SW_T_CALLBACK || callback.kind == SW_T_INOUT_CALLBACK) &&
            sw_is_param(p, sw_inference_pattern(p, g->ptypes[n]))) {
            int type = sw_subst_type(p, g->ptypes[n], &result, 1);
            if (g->rethrows_param == (int)n + 1 && !p->try_mode) type = sw_type_intern(p, callback.kind, callback.ref, result);
            args[n] = (g->escaping_mask & (1u << n)) ? sw_closure_value(p, type, line) :
                                                     sw_argument_closure(p, type, line, NULL);
            strcpy(labels[n], g->param_labels[n]);
            n++;
        }
    }
    if (g->static_owner && n == (unsigned)g->nparams)
        for (unsigned i = 0; i < n; i++)
            if (strcmp(labels[i], g->param_labels[i]))
                sw_die(line, "expected argument label '%s' for '%s'", g->param_labels[i], g->name);
    SwFunc *inst = sw_generic_instantiate(p, g, args, n, line);
    return sw_call(p, inst, args, n, line);
}

/* A computed property can share a base name with a static method.
 * Select the right declaration kind before resolving argument labels. */
static SwFunc *sw_static_overload(SwiftParser *p, const char *name, int getter) {
    SwFunc *first = NULL;
    for (unsigned i = 0; i < p->func_count; i++) {
        SwFunc *f = &p->funcs[i];
        if (strcmp(f->name, name)) continue;
        if (f->is_getter == getter) return f;
        if (!first) first = f;
    }
    return first;
}

static SwFunc *sw_static_callable(SwiftParser *p, const SwToken *member, SwGeneric **generic) {
    if (!p->static_owner) return NULL;
    char owner[48], qualified[SW_FUNCTION_NAME_SIZE];
    sw_type_display(p, p->static_owner, owner, sizeof(owner));
    if (strlen(owner) + strlen(member->text) + 1 >= sizeof(qualified)) return NULL;
    sw_static_name(qualified, sizeof(qualified), owner, member);
    if (generic) *generic = sw_generic(p, qualified);
    return sw_static_overload(p, qualified, !generic);
}

static unsigned sw_labeled_defaults(SwiftParser *p, SwFunc *f, char expected[16][48],
                                    char labels[16][48], SwVal *args, unsigned n, int line) {
    if (f->default_mask && n < (unsigned)f->nparams) {
        int positions[16];
        if (!sw_match_labels(f, expected, labels, n, positions))
            sw_die(line, "missing or mislabeled argument to '%s'", f->name);
        for (int i = f->nparams - 1; i >= 0; i--) {
            if (n && positions[n - 1] == i) args[i] = args[--n];
            else args[i] = sw_default_argument(p, f, i, line);
        }
        n = f->nparams;
    }
    return n;
}

static SwVal sw_invoke_class_method(SwiftParser *p, SwClass *cd, SwFunc *m,
                                    uint16_t self_wire, SwVal *args, unsigned nargs, SwCaptureUpdates *updates, int direct, int line) {
    if (!m->nonisolated) sw_check_class_isolation(p, cd, line);
    if (m->main_actor && !p->in_top_level && !p->in_main_actor)
        sw_die(line, "method '%s.%s' requires main actor isolation", cd->name, m->name);
    if (m->is_generic)
        m = sw_generic_instantiate(p, &p->generics[m->gen_index], args, nargs,
                                   line);
    nargs = sw_fill_defaults(p, m, args, nargs, line);
    if ((int)nargs != m->nparams)
        sw_die(line, "method '%s.%s' expects %d arguments, got %u",
               cd->name, m->name, m->nparams, nargs);
    uint16_t flat[MAX_CALL_ARGS];
    unsigned nf = 0;
    flat[nf++] = self_wire;
    SwBorrow borrowed[16];
    unsigned nborrow = 0;
    for (unsigned i = 0; i < nargs; i++) {
        SwVal a = sw_call_argument(p, m, i, args[i], borrowed, &nborrow, line);
        if (a.n != sw_type_nvals(p, m->ptypes[i]))
            sw_die(line, "argument %u of method '%s.%s' has the wrong shape",
                   i, cd->name, m->name);
        for (int j = 0; j < a.n; j++) {
            if (nf == MAX_CALL_ARGS) sw_die(line, "too many flattened arguments");
            flat[nf++] = a.w[j];
        }
    }
    uint16_t target = WIRE_NONE;
    if (!direct && (cd->has_children || cd->view_dealloc)) {
        uint16_t tag = WIRE_NONE;
        for (int i = 0; i < p->class_count; i++) {
            SwClass *child = &p->classes[i];
            if (cd->view_dealloc) {
                int ancestor = child->view_parent;
                while (ancestor && ancestor != cd->type_id)
                    ancestor = p->classes[p->types[ancestor].ref].view_parent;
                if (!ancestor) continue;
            } else if (child->swift_parent != cd->type_id) continue;
            int k = sw_class_method_index(child, m->name);
            if (k < 0 || !child->method_override[k] || child->methods[k].core == m->core) continue;
            if (target == WIRE_NONE) {
                if (cd->view_dealloc) {
                    uint16_t obj = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), self_wire, WIRE_NONE, WIRE_NONE, 0);
                    tag = sw_call_import(p, cf_objc_extern("object_getClass", '@', "@"), &obj, 1);
                } else tag = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), self_wire, WIRE_NONE, WIRE_NONE, (cd->class_tag - 1) * 8);
                target = sw_node(OP_CORE_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, m->core);
            }
            uint16_t override = sw_node(OP_CORE_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, child->methods[k].core);
            uint16_t expected = cd->view_dealloc ?
                sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), sw_glob_addr(child->objc_class_off), WIRE_NONE, WIRE_NONE, 0) :
                sw_const(child->type_id);
            uint16_t match = sw_compare(CC_EQ, tag, expected);
            target = sw_node(OP_MUX, FLAG_PURE, 0, override, target, match, 0);
        }
    }
    SwVal r = sw_call_target(p, m->core, target, flat, nf, m->ret_type, borrowed, nborrow, line);
    if (updates) sw_capture_writeback(updates);
    r = sw_effect_result(p, r, p->try_mode, line);
    if (r.type >= 0) sw_detach_return(p, r.type, &r, line);
    return r;
}

void sw_class_subscript_setter(SwFunc *setter, SwFunc *getter) {
    char params[16][48] = {{0}, "newValue"};
    strcpy(params[0], getter->pnames[0]);
    int types[16] = {getter->ptypes[0], getter->ret_type};
    sw_store_callable(setter, "[]=", getter->setter_core, params, types, 2, SW_TYPE_VOID, 0);
    setter->main_actor = getter->main_actor;
    setter->nonisolated = getter->nonisolated;
}

SwVal sw_class_subscript(SwiftParser *p, SwVal base, int write, int line) {
    SwClass *cd = &p->classes[p->types[base.type].ref];
    int mi = sw_class_method_index(cd, "[]");
    if (mi < 0) sw_die(line, "class '%s' has no subscript", cd->name);
    SwFunc *m = &cd->methods[mi], setter;
    SwVal args[2];
    sw_expect_sym(p, "[");
    args[0] = sw_typed_expr(p, m->ptypes[0]);
    sw_expect_sym(p, "]");
    if (write) {
        if (!m->setter_core) sw_die(line, "cannot assign to a read-only subscript");
        sw_expect_sym(p, "=");
        args[1] = sw_typed_expr(p, m->ret_type);
        sw_class_subscript_setter(&setter, m);
        m = &setter;
    }
    return sw_invoke_class_method(p, cd, m, base.w[0], args, write ? 2 : 1, NULL, 0, line);
}

static SwVal sw_class_call_impl(SwiftParser *p, SwClass *cd, SwFunc *m,
                                uint16_t self_wire, int direct, int line) {
    /* Dispatch AppKit overrides through the concrete Objective-C class,
     * including calls made through a Swift superclass reference. */
    if (!direct && cd->view_dealloc) {
        for (SwClass *base = cd; base; base = base->view_parent ? &p->classes[p->types[base->view_parent].ref] : NULL) {
            for (int i = 0; i < SW_VIEW_OVERRIDE_COUNT; i++) {
                if (!base->view_overrides[i] || strcmp(m->name, sw_view_names[i])) continue;
                uint16_t obj = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), self_wire, WIRE_NONE, WIRE_NONE, 0);
                if (i >= SW_WINDOW_SEND && i <= SW_WINDOW_FULLSCREEN)
                    return sw_view_update(p, obj, m->name, 0, line);
                if (i == SW_WINDOW_CONSTRAIN) return sw_window_constrain(p, obj, 0, line);
                if (i == SW_WINDOW_KEY || i == SW_WINDOW_MAIN) return sw_window_flag(p, obj, m->name, line);
                return sw_view_member(p, obj, cd->view_base, m->name, line);
            }
        }
    }
    SwCaptureUpdates updates = {0};
    SwVal args[64];
    unsigned nargs = 0;
    if (!m->is_getter && (!m->is_generic || m->overloaded) && !cd->from_generic) {
        char labels[16][48];
        sw_contextual_args(p, args, &nargs, line, labels, m, cd->methods, cd->method_labels, cd->nmethods, NULL, &updates);
        m = sw_select_method(p, cd->methods, cd->method_labels, cd->nmethods, cd->name,
                             m, args, nargs, labels, line);
        nargs = sw_labeled_defaults(p, m, cd->method_labels[m - cd->methods], labels, args, nargs, line);
    } else if (!m->is_getter) sw_parse_call_args(p, args, &nargs, line);
    return sw_invoke_class_method(p, cd, m, self_wire, args, nargs, &updates, direct, line);
}

SwVal sw_class_call_method(SwiftParser *p, SwClass *cd, SwFunc *m, uint16_t self_wire, int line) {
    return sw_class_call_impl(p, cd, m, self_wire, 0, line);
}

static SwVal sw_pack_array_items(SwiftParser *p, int type, int elem, SwVal *items, unsigned n, int line) {
    int width = sw_type_nvals(p, elem);
    uint16_t base = n ? sw_field_arena_alloc_words(p, sw_const(n * width), line) : sw_const(0);
    for (unsigned i = 0; i < n; i++)
        for (int j = 0; j < width; j++)
            sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), base, WIRE_NONE, items[i].w[j], (i * width + j) * 8);
    return (SwVal){.type = type, .n = 2, .array_literal = 1, .w = {base, sw_const(n)}};
}

static unsigned sw_pack_variadic(SwiftParser *p, SwFunc *f, SwVal *args, unsigned n,
                                 char labels[16][48], int line) {
    unsigned first = f->nparams - 1;
    if (n < first) sw_die(line, "missing fixed arguments to '%s'", f->name);
    int type = f->ptypes[first];
    int elem = sw_is_array(p, type) ? SW_TYPE_INT : p->types[type].inner;
    if (sw_managed_type(p, elem)) sw_die(line, "managed variadic elements are unsupported");
    for (unsigned i = 0; i < n; i++) {
        const char *label = i <= first ? p->function_labels[f - p->funcs][i] : "_";
        if (strcmp(labels[i], label)) sw_die(line, "mislabeled argument to '%s'", f->name);
        if (i < first) continue;
        if (args[i].is_borrow) sw_die(line, "variadic arguments cannot be inout");
        SwVal value = sw_convert(p, args[i], elem, line);
        args[i] = sw_copy_aggregate_field(p, value, elem, line);
    }
    args[first] = sw_pack_array_items(p, type, elem, args + first, n - first, line);
    return f->nparams;
}

static SwVal sw_unary_case(SwiftParser *p, SwEnum *en, SwEnumCase *ec, SwVal item, int line) {
    if (en->pending_layout) sw_layout_enum(p, en);
    SwVal value = {.type = en->type_id, .n = 1 + en->payload_nvals, .w = {sw_const(ec->value)}};
    SwVal field = sw_copy_aggregate_field(p, item, item.type, line);
    for (int j = 0; j < en->payload_nvals; j++)
        value.w[j + 1] = j < field.n ? field.w[j] : sw_const(0);
    return value;
}

static SwVal sw_function_reference(SwiftParser *p, SwFunc *fn, int line) {
    SwType ret = p->types[fn->ret_type];
    int effectful = ret.kind == SW_T_EFFECT_RESULT;
    int result = !effectful && !fn->has_result ? sw_type_intern(p, SW_T_UNIT, 0, 0) : fn->ret_type;
    if (!cf_target_darwin() || (g_cf.cli_flags & CLI_VERILOG))
        sw_die(line, "function references require native macOS");
    int param = sw_callback_parameters(p, fn->ptypes, fn->nparams);
    int type = sw_type_intern(p, fn->inout_mask ? SW_T_INOUT_CALLBACK :
                              fn->main_actor ? SW_T_MAIN_CALLBACK : SW_T_CALLBACK, param, result);
    uint16_t address = sw_node(OP_CORE_ADDR, FLAG_PURE, 0, WIRE_NONE,
                               WIRE_NONE, WIRE_NONE, fn->core);
    return (SwVal){.type = type, .n = 1, .w = {address}};
}

static SwVal sw_named_call(SwiftParser *p, SwFunc *f, int line) {
    if (f->is_getter) {
        if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "("))
            sw_die(line, "computed property '%s' is not callable", f->name);
        return sw_call(p, f, NULL, 0, line);
    }
    SwVal args[16];
    char labels[16][48];
    unsigned n = 0;
    sw_contextual_args(p, args, &n, line, labels, f, p->funcs, p->function_labels, p->func_count, NULL, NULL);
    /* An enum case is a fixed-arity constructor. Prefer an exact payload
     * match to packing one argument into a same-named variadic factory. */
    if (f->variadic && n == 1 && !strcmp(labels[0], "_") && sw_is_enum(p, f->ret_type)) {
        SwEnum *en = &p->enums[p->types[f->ret_type].ref];
        for (int i = 0; i < en->ncases; i++) {
            SwEnumCase *ec = &en->cases[i];
            if (ec->nfields != 1 || ec->field_types[0] != args[0].type) continue;
            char qualified[SW_FUNCTION_NAME_SIZE];
            snprintf(qualified, sizeof(qualified), "%s.%s", en->name, ec->name);
            if (strcmp(qualified, f->name)) continue;
            return sw_unary_case(p, en, ec, args[0], line);
        }
    }
    if (f->variadic) n = sw_pack_variadic(p, f, args, n, labels, line);
    else if (f->overloaded || strchr(f->name, '.')) f = sw_select_method(p, p->funcs, p->function_labels, p->func_count, NULL, f, args, n, labels, line);
    n = sw_labeled_defaults(p, f, p->function_labels[f - p->funcs], labels, args, n, line);
    return sw_call(p, f, args, n, line);
}

unsigned sw_value_args(SwiftParser *p, const SwVal *value, uint16_t *args, int line) {
    return sw_pack_value(p, value, args, sw_indirect_value(value->n), line);
}

static SwVal sw_invoke_value_method(SwiftParser *p, const char *type_name, SwFunc *m,
                                    SwVal self, SwVal *args, unsigned nargs, SwCaptureUpdates *updates, int line) {
    int type_id = self.type, self_n = self.n;
    if ((int)nargs != m->nparams)
        sw_die(line, "method '%s.%s' expects %d arguments, got %u",
               type_name, m->name, m->nparams, nargs);
    uint16_t flat[MAX_CALL_ARGS];
    unsigned nf = sw_value_args(p, &self, flat, line);
    SwBorrow borrowed[16];
    unsigned nborrow = 0;
    for (unsigned i = 0; i < nargs; i++) {
        SwVal a = sw_call_argument(p, m, i, args[i], borrowed, &nborrow, line);
        if (a.n != sw_type_nvals(p, m->ptypes[i]))
            sw_die(line, "argument %u of method '%s.%s' has the wrong shape",
                   i, type_name, m->name);
        if (nf + (sw_value_arg_count(a.n)) > MAX_CALL_ARGS)
            sw_die(line, "too many flattened arguments");
        nf += sw_value_args(p, &a, flat + nf, line);
    }
    if (!m->is_mutating) {
        SwVal r = sw_call_flat(p, m->core, flat, nf, m->ret_type, borrowed, nborrow,
                               line);
        if (updates) sw_capture_writeback(updates);
        r = sw_effect_result(p, r, p->try_mode, line);
        if (r.type >= 0) sw_detach_return(p, r.type, &r, line);
        return r;
    }
    if ((m->is_getter || p->types[type_id].kind == SW_T_VALUE_ARRAY) && self.lv_var && !self.lv_var->is_var &&
        !(p->in_mutating_method && !strcmp(self.lv_var->name, "self")))
        sw_die(line, m->is_getter ? "mutating getter requires a mutable receiver" : "mutating array method requires a mutable receiver");
    if (!self.lv_var && !self.lv_mem)
        sw_die(line, "mutating method '%s.%s' requires a variable or field receiver",
               type_name, m->name);
    if (self.lv_off < 0 || self.lv_off + self_n > SW_MAX_WIRES)
        sw_die(line, "mutating method receiver is out of bounds");
    uint16_t buf = sw_call_raw(p, m->core, flat, nf, line);
    uint8_t aux = MEM_AUX(MEM_I64, 0) | MEM_AUX_RESULT;
    SwVal updated = {.type = type_id, .n = self_n};
    for (int j = 0; j < self_n; j++)
        updated.w[j] = sw_node(OP_MEM_LD, FLAG_PURE, aux, buf, WIRE_NONE,
                               WIRE_NONE, j * 8);
    int ret_n = sw_type_nvals(p, m->ret_type);
    if (ret_n > SW_MAX_WIRES)
        sw_die(line, "mutating method return exceeds the wire limit");
    SwVal out;
    memset(&out, 0, sizeof(out));
    out.type = m->ret_type;
    out.n = ret_n;
    for (int j = 0; j < ret_n; j++)
        out.w[j] = sw_node(OP_MEM_LD, FLAG_PURE, aux, buf, WIRE_NONE,
                           WIRE_NONE, (self_n + j) * 8);
    /* Read the entire return buffer before a field release can issue another call. */
    if (self.lv_mem) sw_store_binding(p, self, updated, line);
    else for (int j = 0; j < self_n; j++)
        sw_write_slot(self.lv_var->slots[self.lv_off + j], updated.w[j]);
    if (updates) sw_capture_writeback(updates);
    out = sw_effect_result(p, out, p->try_mode, line);
    if (out.type >= 0) sw_detach_return(p, out.type, &out, line);
    return out;
}

SwVal sw_value_call_method(SwiftParser *p, int type_id, const char *type_name,
                                   SwFunc *m, SwVal self, int line) {
    int self_n = sw_type_nvals(p, type_id);
    if (sw_is_struct(p, type_id) && p->structs[p->types[type_id].ref].main_actor && !p->in_top_level && !p->in_main_actor)
        sw_die(line, "method '%s.%s' requires main actor isolation", type_name, m->name);
    if (self.n != self_n)
        sw_die(line, "malformed %s self value", type_name);
    SwCaptureUpdates updates = {0};
    SwVal args[64];
    unsigned nargs = 0;
    if (!strcmp(m->name, "[]") || !strcmp(m->name, "[]=")) {
        sw_expect_sym(p, "[");
        args[nargs++] = sw_typed_expr(p, m->ptypes[0]);
        sw_expect_sym(p, "]");
        if (m->is_mutating) {
            sw_expect_sym(p, "=");
            args[nargs++] = sw_typed_expr(p, m->ptypes[1]);
        }
    } else if (!m->is_getter && (!m->is_generic || m->overloaded) && sw_is_struct(p, type_id)) {
        char labels[16][48];
        SwStruct *sd = &p->structs[p->types[type_id].ref];
        sw_contextual_args(p, args, &nargs, line, labels, m, sd->methods, sd->method_labels, sd->nmethods, NULL, &updates);
        m = sw_select_method(p, sd->methods, sd->method_labels, sd->nmethods, sd->name, m, args, nargs, labels, line);
        nargs = sw_labeled_defaults(p, m, sd->method_labels[m - sd->methods], labels, args, nargs, line);
    } else if (!m->is_getter && !m->is_generic && sw_is_enum(p, type_id)) {
        char labels[16][48];
        SwEnum *en = &p->enums[p->types[type_id].ref];
        sw_contextual_args(p, args, &nargs, line, labels, m, en->methods, en->method_labels, en->nmethods, NULL, &updates);
        m = sw_select_method(p, en->methods, en->method_labels, en->nmethods, en->name, m, args, nargs, labels, line);
        nargs = sw_labeled_defaults(p, m, en->method_labels[m - en->methods], labels, args, nargs, line);
    } else if (!m->is_getter && !m->is_generic) {
        char labels[16][48];
        sw_contextual_args(p, args, &nargs, line, labels, m, p->builtin_methods,
                           p->builtin_method_labels, p->builtin_method_count, NULL, &updates);
        m = sw_select_method(p, p->builtin_methods, p->builtin_method_labels, p->builtin_method_count,
                             type_name, m, args, nargs, labels, line);
        char (*expected)[48] = p->builtin_method_labels[m - p->builtin_methods];
        int positions[16];
        if (!sw_match_labels(m, expected, labels, nargs, positions))
            sw_die(line, "missing or mislabeled argument to '%s.%s'", type_name, m->name);
        nargs = sw_labeled_defaults(p, m, expected, labels, args, nargs, line);
    } else if (!m->is_getter) sw_parse_call_args(p, args, &nargs, line);
    if (m->is_mutating && p->in_value_method && !p->in_mutating_method && self.lv_var == &p->vars[0])
        sw_die(line, "mutating method '%s.%s' cannot be called from a non-mutating method",
               type_name, m->name);
    if (m->is_generic) {
        SwGeneric *generic = &p->generics[m->gen_index];
        while (nargs < (unsigned)generic->nparams && (generic->nil_defaults & (1u << nargs)))
            args[nargs++] = (SwVal){.type = SW_TYPE_NIL};
        m = sw_generic_instantiate(p, generic, args, nargs, line);
    }
    return sw_invoke_value_method(p, type_name, m, self, args, nargs, &updates, line);
}



SwVal sw_promote_weak_field(SwiftParser *p, int ft, uint16_t obj, int line) {
    unsigned slot = sw_new_slot(p->core);
    uint32_t done = cf_new_label(line);
    sw_write_slot(slot, sw_const(0));
    sw_node(OP_BRZ, 0, 0, obj, WIRE_NONE, WIRE_NONE, done);
    SwVal promoted = sw_load_weak(p, p->types[ft].inner, obj, line);
    sw_write_slot(slot, promoted.w[1]);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
    uint16_t value = sw_read_slot(slot);
    uint16_t live = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE, value, sw_const(0), WIRE_NONE, 0);
    SwVal result = {.type = ft, .n = 2, .lv_weak = 1, .w = {live, value}};
    sw_owned_result(p, result, line);
    return result;
}

SwVal sw_read_class_storage(SwiftParser *p, SwClass *cd, int fi, uint16_t ptr, int line) {
    int ft = cd->fields[fi].type;
    if (cd->fields[fi].is_weak) {
        /* Arena addresses stay valid after deinit. Promote only live objects
         * under the reference lock and own the result through this statement. */
        uint16_t obj = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), ptr, WIRE_NONE,
                               WIRE_NONE, (cd->field_off[fi] + 1) * 8);
        return sw_promote_weak_field(p, ft, obj, line);
    }
    int fn = sw_type_nvals(p, ft);
    if (fn > SW_MAX_WIRES) sw_die(line, "class field exceeds the wire limit");
    SwVal out;
    memset(&out, 0, sizeof(out));
    out.type = ft;
    out.n = fn;
    uint8_t aux = sw_mem_aux_i64();
    for (int j = 0; j < fn; j++)
        out.w[j] = sw_node(OP_MEM_LD, FLAG_PURE, aux, ptr, WIRE_NONE,
                           WIRE_NONE, (cd->field_off[fi] + j) * 8);
    return out;
}



SwVal sw_class_load_field(SwiftParser *p, SwClass *cd, int fi, uint16_t ptr, int line) {
    if (!cd->fields[fi].nonisolated) sw_check_class_isolation(p, cd, line);
    /* Nonoptional class fields use the zero-filled reference as the
     * uninitialized state. A direct assignment bypasses the factory. */
    if (cd->lazy_field[fi] && strcmp(p->lex.t.text, "=")) {
        uint32_t ready = cf_new_label(line);
        int type = cd->fields[fi].type;
        int offset = cd->field_off[fi] * 8;
        uint16_t old = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), ptr, WIRE_NONE, WIRE_NONE, offset);
        sw_node(OP_BRNZ, 0, 0, old, WIRE_NONE, WIRE_NONE, ready);
        SwVal field = sw_call_flat(p, cd->field_core[fi], &ptr, 1, type, NULL, 0, line);
        SwVal target = {.type = type, .n = 1, .lv_mem = 1, .lv_base = ptr, .lv_byte_off = offset};
        sw_store_binding(p, target, field, line);
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, ready);
    }
    SwVal value = sw_read_class_storage(p, cd, fi, ptr, line);
    value.lv_weak = cd->fields[fi].is_weak || cd->fields[fi].unsafe_unowned;
    value.class_observer = cd->did_set[fi];
    return value;
}

void sw_proto_case(SwiftParser *p, uint16_t tag_wire, int tag,
                          SwFunc *impl, int ret_type, uint16_t ptr,
                          int boxed_words, const uint16_t *argflat, unsigned narg,
                          unsigned *result_slots, int nret, uint32_t end, int line) {
    uint32_t match = cf_new_label(line);
    uint32_t next = cf_new_label(line);
    uint16_t cmp = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ,
                           tag_wire, sw_const(tag), WIRE_NONE, 0);
    sw_node(OP_BRNZ, 0, 0, cmp, WIRE_NONE, WIRE_NONE, (int32_t)match);
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)next);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)match);
    uint16_t flat[MAX_CALL_ARGS];
    unsigned nf = 0;
    if (boxed_words < 0 || sw_indirect_value(boxed_words)) {
        /* Existential storage already contains the required snapshot. */
        flat[nf++] = ptr;
    } else {
        uint8_t aux = sw_mem_aux_i64();
        for (int j = 0; j < boxed_words; j++) {
            if (nf == MAX_CALL_ARGS) sw_die(line, "too many flattened arguments");
            flat[nf++] = sw_node(OP_MEM_LD, FLAG_PURE, aux, ptr, WIRE_NONE,
                                 WIRE_NONE, j * 8);
        }
    }
    for (unsigned k = 0; k < narg; k++) {
        if (nf == MAX_CALL_ARGS) sw_die(line, "too many flattened arguments");
        flat[nf++] = argflat[k];
    }
    SwVal res = sw_call_flat(p, impl->core, flat, nf, ret_type, NULL, 0, line);
    for (int j = 0; j < nret; j++) sw_write_slot(result_slots[j], res.w[j]);
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)end);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)next);
}



void sw_proto_case_mut_value(SwiftParser *p, uint16_t tag_wire, int tag,
                                    SwFunc *impl, int ret_type, uint16_t ptr,
                                    int self_n, const uint16_t *argflat, unsigned narg,
                                    unsigned *result_slots, int nret,
                                    unsigned updated_ptr_slot, uint32_t end, int line) {
    (void)ret_type;
    uint32_t match = cf_new_label(line);
    uint32_t next = cf_new_label(line);
    uint16_t cmp = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ,
                           tag_wire, sw_const(tag), WIRE_NONE, 0);
    sw_node(OP_BRNZ, 0, 0, cmp, WIRE_NONE, WIRE_NONE, (int32_t)match);
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)next);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)match);
    uint16_t flat[MAX_CALL_ARGS];
    unsigned nf = 0;
    uint8_t aux = sw_mem_aux_i64();
    if (sw_indirect_value(self_n)) flat[nf++] = ptr;
    else for (int j = 0; j < self_n; j++) {
        if (nf == MAX_CALL_ARGS) sw_die(line, "too many flattened arguments");
        flat[nf++] = sw_node(OP_MEM_LD, FLAG_PURE, aux, ptr, WIRE_NONE,
                             WIRE_NONE, j * 8);
    }
    for (unsigned k = 0; k < narg; k++) {
        if (nf == MAX_CALL_ARGS) sw_die(line, "too many flattened arguments");
        flat[nf++] = argflat[k];
    }
    uint16_t buf = sw_call_raw(p, impl->core, flat, nf, line);
    uint16_t box = sw_alloc_words(p, self_n, "protocol value", line);
    for (int j = 0; j < self_n; j++) {
        uint16_t w = sw_node(OP_MEM_LD, FLAG_PURE, aux, buf, WIRE_NONE,
                             WIRE_NONE, j * 8);
        sw_node(OP_MEM_ST, 0, aux, box, WIRE_NONE, w, j * 8);
    }
    sw_write_slot(updated_ptr_slot, box);
    for (int j = 0; j < nret; j++) {
        uint16_t w = sw_node(OP_MEM_LD, FLAG_PURE, aux, buf, WIRE_NONE,
                             WIRE_NONE, (self_n + j) * 8);
        sw_write_slot(result_slots[j], w);
    }
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)end);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)next);
}



void sw_proto_case_default(SwiftParser *p, uint16_t tag_wire, int tag,
                                   SwFunc *impl, uint16_t ptr,
                                   const uint16_t *argflat, unsigned narg,
                                   unsigned *result_slots, int nret,
                                   uint32_t end, int line) {
    uint32_t match = cf_new_label(line);
    uint32_t next = cf_new_label(line);
    uint16_t cmp = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ,
                           tag_wire, sw_const(tag), WIRE_NONE, 0);
    sw_node(OP_BRNZ, 0, 0, cmp, WIRE_NONE, WIRE_NONE, (int32_t)match);
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)next);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)match);
    uint16_t flat[MAX_CALL_ARGS];
    unsigned nf = 0;
    flat[nf++] = tag_wire;
    flat[nf++] = ptr;
    for (unsigned k = 0; k < narg; k++) {
        if (nf == MAX_CALL_ARGS) sw_die(line, "too many flattened protocol arguments");
        flat[nf++] = argflat[k];
    }
    SwVal res = sw_call_flat(p, impl->core, flat, nf, impl->ret_type, NULL, 0, line);
    for (int j = 0; j < nret; j++) sw_write_slot(result_slots[j], res.w[j]);
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)end);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)next);
}



/* S13b: instantiate a generic default implementation for the call's argument
 * types, or return the concrete default core for a non-generic requirement. */
SwFunc *sw_proto_default_impl(SwiftParser *p, SwFunc *orig, SwVal *args,
                                     unsigned nargs, int line) {
    if (!orig->is_generic) return orig;
    return sw_generic_instantiate(p, &p->generics[orig->default_gen_index],
                                  args, nargs, line);
}



/* A synchronous callback may run repeatedly. Reload its final scalar
 * captures before propagating an error to the caller's catch block. */
static void sw_capture_writeback(SwCaptureUpdates *updates) {
    for (unsigned i = 0; i < updates->count; i++)
        sw_write_slot(updates->slots[i], sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), updates->base,
                                               WIRE_NONE, WIRE_NONE, updates->offsets[i]));
}

static SwFunc *sw_protocol_args(SwiftParser *p, SwProtocol *pr, SwFunc *first,
                                SwVal *args, unsigned *nargs, int line) {
    char labels[16][48];
    sw_contextual_args(p, args, nargs, line, labels, first, NULL, NULL, 0, NULL, NULL);
    int i = sw_labeled_method(pr->methods, pr->method_labels, pr->nmethods, first->name, (int)*nargs, labels);
    if (i >= 0) return &pr->methods[i];
    int candidate = sw_methods_find(pr->methods, pr->nmethods, first->name, (int)*nargs);
    if (candidate >= 0 && !pr->methods[candidate].is_generic)
        sw_die(line, "incorrect argument labels for protocol method '%s'", first->name);
    return first;
}

SwVal sw_proto_call(SwiftParser *p, SwProtocol *pr, SwFunc *req,
                           SwVal receiver, SwVal *args, unsigned nargs, int line) {
    SwCaptureUpdates updates = {0};
    if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "{") && cf_target_darwin() &&
        !(g_cf.cli_flags & CLI_VERILOG)) {
        int candidate = sw_methods_find(pr->methods, pr->nmethods, req->name, (int)nargs + 1);
        if (candidate >= 0 && !pr->methods[candidate].is_generic) {
            int type = pr->methods[candidate].ptypes[nargs];
            SwType callback = p->types[type];
            if (callback.kind == SW_T_CALLBACK && p->types[callback.inner].kind == SW_T_EFFECT_RESULT &&
                p->types[callback.inner].ref == SW_ASYNC &&
                p->types[p->types[callback.inner].inner].kind == SW_T_UNIT) {
                sw_parse_noop(p, type, line);
                args[nargs++] = sw_noop_value(p, type, line);
            } else if (callback.kind == SW_T_CALLBACK) {
                int escaping = pr->methods[candidate].escaping_mask & (1u << nargs);
                args[nargs++] = escaping ? sw_closure_value(p, type, line) :
                                           sw_argument_closure(p, type, line, &updates);
            }
        }
    }
    int mi = sw_methods_find(pr->methods, pr->nmethods, req->name, (int)nargs);
    if (mi >= 0 && req->nparams != (int)nargs) req = &pr->methods[mi];
    if ((pr->main_actor || req->main_actor) && !req->nonisolated && !p->in_top_level && !p->in_main_actor)
        sw_die(line, "access to @MainActor protocol '%s' requires main actor isolation", pr->name);
    SwFunc *orig_req = req;
    SwFunc spec;
    if (req->is_generic) {
        SwGeneric *rg = &p->generics[req->gen_index];
        int types[SW_MAX_GEN_PARAMS];
        sw_generic_infer_types(p, rg, args, nargs, line, types);
        spec = *req;
        spec.is_generic = 0;
        int flat = 0;
        for (int i = 0; i < rg->nparams; i++) {
            spec.ptypes[i] = sw_subst_type(p, rg->ptypes[i], types, rg->ntypes);
            flat += sw_value_arg_count(sw_type_nvals(p, spec.ptypes[i]));
        }
        spec.ret_type = sw_subst_type(p, rg->ret_type, types, rg->ntypes);
        if (flat + 2 > MAX_CALL_ARGS)
            sw_die(line, "too many flattened protocol arguments");
        req = &spec;
    }
    if ((int)nargs != req->nparams)
        sw_die(line, "protocol method '%s.%s' expects %d arguments, got %u",
               pr->name, req->name, req->nparams, nargs);
    if (receiver.n != 2 || !sw_is_protocol(p, receiver.type))
        sw_die(line, "malformed protocol value");
    if (req->is_mutating && (!receiver.lv_var || receiver.lv_off < 0 ||
                             receiver.lv_off + 2 > SW_MAX_WIRES))
        sw_die(line, "mutating protocol method '%s.%s' requires a variable or field receiver",
               pr->name, req->name);
    uint16_t argflat[MAX_CALL_ARGS];
    unsigned narg = 0;
    for (unsigned i = 0; i < nargs; i++) {
        SwVal a = sw_convert(p, args[i], req->ptypes[i], line);
        if (a.n != sw_type_nvals(p, req->ptypes[i]))
            sw_die(line, "protocol method argument %u has the wrong shape", i);
        if (narg + sw_value_arg_count(a.n) >= MAX_CALL_ARGS)
            sw_die(line, "too many flattened protocol arguments");
        narg += sw_value_args(p, &a, argflat + narg, line);
    }
    /* An extension-only method is statically selected even when a
     * conformer declares an identically named method of its own. */
    if (req->extension_only) {
        if (narg + 2 > MAX_CALL_ARGS) sw_die(line, "too many protocol extension arguments");
        memmove(argflat + 2, argflat, narg * sizeof(argflat[0]));
        argflat[0] = receiver.w[0];
        argflat[1] = receiver.w[1];
        SwVal result = sw_call_flat(p, req->core, argflat, narg + 2, req->ret_type, NULL, 0, line);
        sw_capture_writeback(&updates);
        result = sw_effect_result(p, result, p->try_mode, line);
        if (result.type >= 0) sw_detach_return(p, result.type, &result, line);
        return result;
    }
    int nret = sw_type_nvals(p, req->ret_type);
    if (nret > SW_MAX_WIRES) sw_die(line, "protocol return exceeds the wire limit");
    unsigned result_slots[SW_MAX_WIRES];
    for (int i = 0; i < nret; i++) {
        result_slots[i] = sw_new_slot(p->core);
        sw_write_slot(result_slots[i], sw_const(0));
    }
    unsigned updated_ptr_slot = 0;
    if (req->is_mutating) {
        updated_ptr_slot = sw_new_slot(p->core);
        sw_write_slot(updated_ptr_slot, receiver.w[1]);
    }
    uint32_t end = cf_new_label(line);
    int pr_idx = (int)(pr - p->protocols);
    SwFunc *def_impl = NULL;
    for (int ci = 0; ci < p->class_count; ci++) {
        SwClass *c = &p->classes[ci];
        bool conforms = false;
        for (int k = 0; k < c->nproto; k++)
            if (c->protos[k] == pr_idx) { conforms = true; break; }
        if (!conforms) continue;
        int mi = sw_protocol_witness(pr, orig_req, c->methods, c->method_labels, c->nmethods);
        if (mi < 0) {
            if (!req->has_default)
                sw_die(line, "class '%s' does not implement '%s.%s'",
                       c->name, pr->name, req->name);
            if (!def_impl)
                def_impl = sw_proto_default_impl(p, orig_req, args, nargs, line);
            sw_proto_case_default(p, receiver.w[0], SW_TAG_CLASS_BASE + ci,
                                  def_impl, receiver.w[1], argflat, narg,
                                  result_slots, nret, end, line);
            continue;
        }
        SwFunc *impl = &c->methods[mi];
        if (impl->is_generic)
            impl = sw_generic_instantiate(p, &p->generics[impl->gen_index],
                                          args, nargs, line);
        sw_proto_case(p, receiver.w[0], SW_TAG_CLASS_BASE + ci,
                      impl, req->ret_type, receiver.w[1], -1,
                      argflat, narg, result_slots, nret, end, line);
    }
    for (int si = 0; si < p->struct_count; si++) {
        SwStruct *sd = &p->structs[si];
        if (sd->is_tuple) continue;
        bool conforms = false;
        for (int k = 0; k < sd->nproto; k++)
            if (sd->protos[k] == pr_idx) { conforms = true; break; }
        if (!conforms) continue;
        int mi = sw_protocol_witness(pr, orig_req, sd->methods, sd->method_labels, sd->nmethods);
        if (mi < 0) {
            if (!req->has_default)
                sw_die(line, "struct '%s' does not implement '%s.%s'",
                       sd->name, pr->name, req->name);
            if (!def_impl)
                def_impl = sw_proto_default_impl(p, orig_req, args, nargs, line);
            sw_proto_case_default(p, receiver.w[0], SW_TAG_STRUCT_BASE + si,
                                  def_impl, receiver.w[1], argflat, narg,
                                  result_slots, nret, end, line);
            continue;
        }
        SwFunc *impl = &sd->methods[mi];
        if (impl->is_generic)
            impl = sw_generic_instantiate(p, &p->generics[impl->gen_index],
                                          args, nargs, line);
        int self_n = sw_type_nvals(p, sd->type_id);
        if (req->is_mutating) {
            if (!impl->is_mutating)
                sw_die(line, "struct '%s' method '%s' must be mutating",
                       sd->name, req->name);
            sw_proto_case_mut_value(p, receiver.w[0], SW_TAG_STRUCT_BASE + si,
                                    impl, req->ret_type, receiver.w[1], self_n,
                                    argflat, narg, result_slots, nret,
                                    updated_ptr_slot, end, line);
        } else {
            sw_proto_case(p, receiver.w[0], SW_TAG_STRUCT_BASE + si,
                          impl, req->ret_type, receiver.w[1], self_n,
                          argflat, narg, result_slots, nret, end, line);
        }
    }
    for (int ei = 0; ei < p->enum_count; ei++) {
        SwEnum *en = &p->enums[ei];
        bool conforms = false;
        for (int k = 0; k < en->nproto; k++)
            if (en->protos[k] == pr_idx) { conforms = true; break; }
        if (!conforms) continue;
        int mi = sw_protocol_witness(pr, orig_req, en->methods, en->method_labels, en->nmethods);
        if (mi < 0) {
            if (!req->has_default)
                sw_die(line, "enum '%s' does not implement '%s.%s'",
                       en->name, pr->name, req->name);
            if (!def_impl)
                def_impl = sw_proto_default_impl(p, orig_req, args, nargs, line);
            sw_proto_case_default(p, receiver.w[0], SW_TAG_ENUM_BASE + ei,
                                  def_impl, receiver.w[1], argflat, narg,
                                  result_slots, nret, end, line);
            continue;
        }
        SwFunc *impl = &en->methods[mi];
        if (impl->is_generic)
            impl = sw_generic_instantiate(p, &p->generics[impl->gen_index],
                                          args, nargs, line);
        int self_n = sw_type_nvals(p, en->type_id);
        if (req->is_mutating) {
            if (!impl->is_mutating)
                sw_die(line, "enum '%s' method '%s' must be mutating",
                       en->name, req->name);
            sw_proto_case_mut_value(p, receiver.w[0], SW_TAG_ENUM_BASE + ei,
                                    impl, req->ret_type, receiver.w[1], self_n,
                                    argflat, narg, result_slots, nret,
                                    updated_ptr_slot, end, line);
        } else {
            sw_proto_case(p, receiver.w[0], SW_TAG_ENUM_BASE + ei,
                          impl, req->ret_type, receiver.w[1], self_n,
                          argflat, narg, result_slots, nret, end, line);
        }
    }
    /* Closed-world dispatch can have zero witnesses in a module that
     * only declares the protocol. No valid receiver can fall through. */
    sw_node(OP_BREAKPOINT, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, 0);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)end);
    if (req->is_mutating) {
        uint16_t new_ptr = sw_read_slot(updated_ptr_slot);
        sw_write_slot(receiver.lv_var->slots[receiver.lv_off], receiver.w[0]);
        sw_write_slot(receiver.lv_var->slots[receiver.lv_off + 1], new_ptr);
    }
    SwVal out;
    memset(&out, 0, sizeof(out));
    out.type = req->ret_type;
    out.n = nret;
    for (int i = 0; i < nret; i++) out.w[i] = sw_read_slot(result_slots[i]);
    sw_capture_writeback(&updates);
    out = sw_effect_result(p, out, p->try_mode, line);
    if (out.type >= 0) sw_detach_return(p, out.type, &out, line);
    return out;
}



SwProtocol *sw_proto_default_for_type(SwiftParser *p, int type,
                                              const char *name, SwFunc **out) {
    if (type < 0) return NULL;
    int *protos = NULL;
    int nproto = 0;
    SwType *t = &p->types[type];
    if (t->kind == SW_T_CLASS) {
        protos = p->classes[t->ref].protos;
        nproto = p->classes[t->ref].nproto;
    } else if (t->kind == SW_T_STRUCT) {
        protos = p->structs[t->ref].protos;
        nproto = p->structs[t->ref].nproto;
    } else if (t->kind == SW_T_ENUM) {
        protos = p->enums[t->ref].protos;
        nproto = p->enums[t->ref].nproto;
    } else {
        return NULL;
    }
    for (int i = 0; i < nproto; i++) {
        SwProtocol *pr = &p->protocols[protos[i]];
        int mi = sw_protocol_method_index(pr, name);
        if (mi >= 0 && pr->methods[mi].has_default) {
            *out = &pr->methods[mi];
            return pr;
        }
    }
    return NULL;
}



SwVal sw_concrete_proto_call(SwiftParser *p, SwProtocol *pr, SwFunc *req,
                                    SwVal self, int line) {
    if (req->is_mutating)
        sw_die(line, "mutating default protocol methods are not in the S4d subset");
    SwVal args[64];
    unsigned nargs = 0;
    req = sw_protocol_args(p, pr, req, args, &nargs, line);
    SwVal receiver;
    memset(&receiver, 0, sizeof(receiver));
    receiver.type = pr->type_id;
    receiver.n = 2;
    receiver.w[0] = sw_const(sw_type_tag(p, self.type));
    if (sw_is_class(p, self.type)) {
        if (self.n != 1) sw_die(line, "malformed class value");
        receiver.w[1] = self.w[0];
    } else {
        int self_n = sw_type_nvals(p, self.type);
        if (self.n != self_n) sw_die(line, "malformed value for default method");
        uint16_t box = sw_alloc_words(p, self_n, pr->name, line);
        uint8_t aux = sw_mem_aux_i64();
        for (int j = 0; j < self_n; j++)
            sw_node(OP_MEM_ST, 0, aux, box, WIRE_NONE, self.w[j], j * 8);
        receiver.w[1] = box;
    }
    return sw_proto_call(p, pr, req, receiver, args, nargs, line);
}



SwVal sw_proto_get_property(SwiftParser *p, SwProtocol *pr, SwProtoProp *prop,
                                   SwVal receiver, int line) {
    if (pr->main_actor && !prop->nonisolated && !p->in_top_level && !p->in_main_actor)
        sw_die(line, "access to @MainActor protocol '%s' requires main actor isolation", pr->name);
    if (receiver.n != 2 || !sw_is_protocol(p, receiver.type))
        sw_die(line, "malformed protocol value");
    /* A getter introduced by an extension has no dynamic witness. */
    if (prop->extension_only)
        return sw_call_flat(p, prop->default_core, receiver.w, 2, prop->type, NULL, 0, line);
    int n = sw_type_nvals(p, prop->type);
    if (n > SW_MAX_WIRES) sw_die(line, "protocol property exceeds the wire limit");
    unsigned result_slots[SW_MAX_WIRES];
    for (int i = 0; i < n; i++) {
        result_slots[i] = sw_new_slot(p->core);
        sw_write_slot(result_slots[i], sw_const(0));
    }
    uint32_t end = cf_new_label(line);
    int pr_idx = (int)(pr - p->protocols);
    uint16_t tag_wire = receiver.w[0];
    uint16_t ptr = receiver.w[1];
    for (int ci = 0; ci < p->class_count; ci++) {
        SwClass *c = &p->classes[ci];
        bool conforms = false;
        for (int k = 0; k < c->nproto; k++)
            if (c->protos[k] == pr_idx) { conforms = true; break; }
        if (!conforms) continue;
        int fi = sw_class_field_index(c, prop->name);
        SwFunc *getter = sw_find_getter(c->methods, c->nmethods, prop->name);
        if (getter) {
            sw_check_class_isolation(p, c, line);
            sw_proto_case(p, tag_wire, SW_TAG_CLASS_BASE + ci, getter, prop->type,
                          ptr, -1, NULL, 0, result_slots, n, end, line);
            continue;
        }
        if (fi < 0 && (prop->default_nil || prop->default_core)) continue;
        if (fi < 0)
            sw_die(line, "class '%s' does not implement '%s.%s'",
                   c->name, pr->name, prop->name);
        uint32_t match = cf_new_label(line), next = cf_new_label(line);
        uint16_t cmp = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ,
                               tag_wire, sw_const(SW_TAG_CLASS_BASE + ci), WIRE_NONE, 0);
        sw_node(OP_BRNZ, 0, 0, cmp, WIRE_NONE, WIRE_NONE, (int32_t)match);
        sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)next);
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)match);
        /* Nonisolated witnesses were validated as immutable and Sendable. */
        SwVal fv = prop->nonisolated ? sw_read_class_storage(p, c, fi, ptr, line)
                                     : sw_class_load_field(p, c, fi, ptr, line);
        for (int j = 0; j < n; j++) sw_write_slot(result_slots[j], fv.w[j]);
        sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)end);
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)next);
    }
    for (int si = 0; si < p->struct_count; si++) {
        SwStruct *sd = &p->structs[si];
        if (sd->is_tuple) continue;
        bool conforms = false;
        for (int k = 0; k < sd->nproto; k++)
            if (sd->protos[k] == pr_idx) { conforms = true; break; }
        if (!conforms) continue;
        int fi = -1;
        for (int k = 0; k < sd->nfields; k++)
            if (!strcmp(sd->fields[k].name, prop->name)) { fi = k; break; }
        SwFunc *getter = sw_find_getter(sd->methods, sd->nmethods, prop->name);
        if (getter) {
            sw_proto_case(p, tag_wire, SW_TAG_STRUCT_BASE + si, getter, prop->type,
                          ptr, sd->total_nvals, NULL, 0, result_slots, n, end, line);
            continue;
        }
        if (fi < 0 && (prop->default_nil || prop->default_core)) continue;
        if (fi < 0)
            sw_die(line, "struct '%s' does not implement '%s.%s'",
                   sd->name, pr->name, prop->name);
        uint32_t match = cf_new_label(line), next = cf_new_label(line);
        uint16_t cmp = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ,
                               tag_wire, sw_const(SW_TAG_STRUCT_BASE + si), WIRE_NONE, 0);
        sw_node(OP_BRNZ, 0, 0, cmp, WIRE_NONE, WIRE_NONE, (int32_t)match);
        sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)next);
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)match);
        uint8_t aux = sw_mem_aux_i64();
        for (int j = 0; j < n; j++) {
            uint16_t w = sw_node(OP_MEM_LD, FLAG_PURE, aux, ptr, WIRE_NONE,
                                 WIRE_NONE, (sd->field_off[fi] + j) * 8);
            sw_write_slot(result_slots[j], w);
        }
        sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)end);
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)next);
    }
    for (int ei = 0; ei < p->enum_count; ei++) {
        SwEnum *en = &p->enums[ei];
        if (!sw_type_conforms(p, en->type_id, pr_idx)) continue;
        SwFunc *getter = sw_find_getter(en->methods, en->nmethods, prop->name);
        if (!getter) continue;
        sw_proto_case(p, tag_wire, SW_TAG_ENUM_BASE + ei, getter, prop->type, ptr,
                      sw_type_nvals(p, en->type_id), NULL, 0, result_slots, n, end, line);
    }
    /* Witnesses jump to end. Only a missing witness evaluates the default. */
    if (prop->default_core) {
        SwVal value = sw_call_flat(p, prop->default_core, receiver.w, 2, prop->type, NULL, 0, line);
        for (int j = 0; j < n; j++) sw_write_slot(result_slots[j], value.w[j]);
    } else if (!prop->default_nil)
        sw_node(OP_BREAKPOINT, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, 0);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)end);
    SwVal out;
    memset(&out, 0, sizeof(out));
    out.type = prop->type;
    out.n = n;
    for (int i = 0; i < n; i++) out.w[i] = sw_read_slot(result_slots[i]);
    return out;
}



uint16_t sw_proto_set_property(SwiftParser *p, SwProtocol *pr, SwProtoProp *prop,
                                      SwVal receiver, SwVal value, int line) {
    if (pr->main_actor && !p->in_top_level && !p->in_main_actor)
        sw_die(line, "access to @MainActor protocol '%s' requires main actor isolation", pr->name);
    if (receiver.n != 2 || !sw_is_protocol(p, receiver.type))
        sw_die(line, "malformed protocol value");
    int n = sw_type_nvals(p, prop->type);
    if (value.n != n) sw_die(line, "protocol property value has the wrong shape");
    value = sw_copy_aggregate_field(p, value, prop->type, line);
    unsigned ptr_slot = sw_new_slot(p->core);
    sw_write_slot(ptr_slot, receiver.w[1]);
    uint32_t end = cf_new_label(line);
    int pr_idx = (int)(pr - p->protocols);
    uint16_t tag_wire = receiver.w[0];
    uint16_t ptr = receiver.w[1];
    uint8_t aux = sw_mem_aux_i64();
    for (int ci = 0; ci < p->class_count; ci++) {
        SwClass *c = &p->classes[ci];
        bool conforms = false;
        for (int k = 0; k < c->nproto; k++)
            if (c->protos[k] == pr_idx) { conforms = true; break; }
        if (!conforms) continue;
        int fi = sw_class_field_index(c, prop->name);
        if (fi < 0)
            sw_die(line, "class '%s' does not implement '%s.%s'",
                   c->name, pr->name, prop->name);
        uint32_t match = cf_new_label(line), next = cf_new_label(line);
        uint16_t cmp = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ,
                               tag_wire, sw_const(SW_TAG_CLASS_BASE + ci), WIRE_NONE, 0);
        sw_node(OP_BRNZ, 0, 0, cmp, WIRE_NONE, WIRE_NONE, (int32_t)match);
        sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)next);
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)match);
        for (int j = 0; j < n; j++)
            sw_node(OP_MEM_ST, 0, aux, ptr, WIRE_NONE, value.w[j],
                    (c->field_off[fi] + j) * 8);
        sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)end);
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)next);
    }
    for (int si = 0; si < p->struct_count; si++) {
        SwStruct *sd = &p->structs[si];
        if (sd->is_tuple) continue;
        bool conforms = false;
        for (int k = 0; k < sd->nproto; k++)
            if (sd->protos[k] == pr_idx) { conforms = true; break; }
        if (!conforms) continue;
        int fi = -1;
        for (int k = 0; k < sd->nfields; k++)
            if (!strcmp(sd->fields[k].name, prop->name)) { fi = k; break; }
        if (fi < 0)
            sw_die(line, "struct '%s' does not implement '%s.%s'",
                   sd->name, pr->name, prop->name);
        int self_n = sw_type_nvals(p, sd->type_id);
        uint32_t match = cf_new_label(line), next = cf_new_label(line);
        uint16_t cmp = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ,
                               tag_wire, sw_const(SW_TAG_STRUCT_BASE + si), WIRE_NONE, 0);
        sw_node(OP_BRNZ, 0, 0, cmp, WIRE_NONE, WIRE_NONE, (int32_t)match);
        sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)next);
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)match);
        uint16_t words[SW_MAX_WIRES];
        for (int j = 0; j < self_n; j++)
            words[j] = sw_node(OP_MEM_LD, FLAG_PURE, aux, ptr, WIRE_NONE,
                               WIRE_NONE, j * 8);
        for (int j = 0; j < n; j++)
            words[sd->field_off[fi] + j] = value.w[j];
        uint16_t box = sw_alloc_words(p, self_n, sd->name, line);
        for (int j = 0; j < self_n; j++)
            sw_node(OP_MEM_ST, 0, aux, box, WIRE_NONE, words[j], j * 8);
        sw_write_slot(ptr_slot, box);
        sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)end);
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)next);
    }
    sw_node(OP_BREAKPOINT, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, 0);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)end);
    return sw_read_slot(ptr_slot);
}



uint16_t sw_scalar(SwiftParser *p, SwVal v, const char *where, int line) {
    if (v.n != 1 || sw_is_struct(p, v.type) || (v.type >= 0 && p->types[v.type].kind == SW_T_LOCK))
        sw_die(line, "%s requires a scalar value", where);
    if (sw_is_array(p, v.type))
        sw_die(line, "%s cannot use an array value", where);
    if (sw_is_optional(p, v.type))
        sw_die(line, "%s cannot use an optional value; unwrap it with ! or ??", where);
    return v.w[0];
}



uint16_t sw_int_wire(SwiftParser *p, SwVal v, const char *where, int line) {
    if (v.type >= 0 && p->types[v.type].kind == SW_T_STRING_INDEX)
        sw_die(line, "%s requires an Int, found String.Index", where);
    if (v.n != 1 || sw_is_struct(p, v.type) || (v.type >= 0 && p->types[v.type].kind == SW_T_LOCK))
        sw_die(line, "%s requires a scalar value", where);
    if (sw_is_array(p, v.type))
        sw_die(line, "%s cannot use an array value", where);
    if (sw_is_optional(p, v.type))
        sw_die(line, "%s cannot use an optional value; unwrap it with ! or ??", where);
    if (sw_is_bool(p, v.type) || v.type == SW_TYPE_DOUBLE)
        sw_die(line, "%s requires an Int value", where);
    return v.w[0];
}



/* Only immutable payloads can be shared with a queued actor handler. */
static int sw_actor_payload(SwiftParser *p, int type, unsigned char *seen) {
    if (type < 0) return 0;
    /* A recursive model can contain an immutable array of itself. */
    if (seen[type]) return 1;
    seen[type] = 1;
    switch (p->types[type].kind) {
    case SW_T_INT: case SW_T_BOOL: case SW_T_UINT8: case SW_T_C_CHAR: case SW_T_INT64: case SW_T_INT32: case SW_T_UINT16: case SW_T_UINT32: case SW_T_UINT64: return 1;
    case SW_T_FLOAT: case SW_T_DOUBLE: case SW_T_DATA: case SW_T_STRING:
    case SW_T_URL: case SW_T_DATE: case SW_T_UUID: return !(g_cf.cli_flags & CLI_VERILOG);
    case SW_T_RANGE: case SW_T_STRING_INDEX:
    case SW_T_ACTOR: case SW_T_INSTANT: case SW_T_DURATION:
        return !(g_cf.cli_flags & CLI_VERILOG);
    case SW_T_CLASS: {
        SwProtocol *sendable = sw_protocol_find(p, "Sendable");
        return !(g_cf.cli_flags & CLI_VERILOG) && sendable &&
               sw_type_conforms(p, type, (int)(sendable - p->protocols));
    }
    case SW_T_PROTOCOL: {
        SwProtocol *sendable = sw_protocol_find(p, "Sendable");
        return !(g_cf.cli_flags & CLI_VERILOG) && sendable &&
               p->protocols[p->types[type].ref].inherits[sendable - p->protocols];
    }
    case SW_T_DICT:
        /* Dictionary updates replace the table. Both keys and values
         * must be safe to share with a queued actor message. */
        return !(g_cf.cli_flags & CLI_VERILOG) &&
               sw_actor_payload(p, p->types[type].ref, seen) &&
               /* Dictionary insertion snapshots mutable Int arrays. */
               (sw_is_array(p, p->types[type].inner) ||
                sw_actor_payload(p, p->types[type].inner, seen));
    case SW_T_TASK: case SW_T_STREAM: case SW_T_STREAM_WRITER:
        if (!cf_target_darwin()) return 0;
        /* fall through */
    case SW_T_SET: case SW_T_VALUE_ARRAY:
        if (g_cf.cli_flags & CLI_VERILOG) return 0;
        /* fall through */
    case SW_T_OPTIONAL: return sw_actor_payload(p, p->types[type].inner, seen);
    case SW_T_ENUM: {
        SwEnum *en = &p->enums[p->types[type].ref];
        for (int i = 0; i < en->ncases; i++)
            for (int j = 0; j < en->cases[i].nfields; j++)
                if (!sw_actor_payload(p, en->cases[i].field_types[j], seen)) return 0;
        return 1;
    }
    case SW_T_STRUCT: {
        SwStruct *sd = &p->structs[p->types[type].ref];
        for (int i = 0; i < sd->nfields; i++)
            if (!sw_actor_payload(p, sd->fields[i].type, seen)) return 0;
        return 1;
    }
    default: return 0;
    }
}

int sw_actor_value_type(SwiftParser *p, int type) {
    unsigned char seen[SW_MAX_TYPES] = {0};
    return sw_actor_payload(p, type, seen);
}

int sw_actor_method_args(SwiftParser *p, SwActor *ac, int mi, SwVal *args,
                         unsigned *nargs, int line) {
    SwFunc *m = &ac->methods[mi];
    if (m->is_getter) {
        if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "("))
            sw_die(line, "computed property '%s' is not callable", m->name);
        if (!sw_actor_value_type(p, m->ret_type) || sw_type_nvals(p, m->ret_type) > SW_MAX_WIRES ||
            ((g_cf.cli_flags & CLI_VERILOG) && m->ret_type != SW_TYPE_INT))
            sw_die(line, "unsupported actor getter result for '%s'", m->name);
        *nargs = 0;
        return mi;
    }
    char labels[16][48];
    /* Specializations are appended to the dispatch table. They are not
     * independent declarations and must not enter overload resolution. */
    int count = ac->nmethods;
    while (count && ac->template_id[count - 1]) count--;
    sw_contextual_args(p, args, nargs, line, labels, m, ac->methods, ac->method_labels, count, NULL, NULL);
    m = sw_select_method(p, ac->methods, ac->method_labels, count, NULL,
                         m, args, *nargs, labels, line);
    mi = (int)(m - ac->methods);
    if (m->default_mask || m->is_generic) {
        int positions[16];
        if (!sw_match_labels(m, ac->method_labels[mi], labels, *nargs, positions)) {
            unsigned next = 0;
            for (int i = 0; i < m->nparams; i++) {
                if (next < *nargs && !strcmp(ac->method_labels[mi][i], labels[next])) next++;
                else if (!(m->default_mask & (1u << i)))
                    sw_die(line, "expected argument '%s' for '%s'", ac->method_labels[mi][i], m->name);
            }
            sw_die(line, "unexpected argument for '%s'", m->name);
        }
        unsigned n = *nargs;
        for (int i = m->nparams - 1; i >= 0; i--) {
            if (n && positions[n - 1] == i) args[i] = args[--n];
            else if (m->is_generic) args[i] = (SwVal){.type = SW_TYPE_NIL};
            else args[i] = sw_default_argument(p, m, i, line);
        }
        *nargs = m->nparams;
    }
    if (!m->is_generic) return mi;
    SwGeneric *g = &p->generics[m->gen_index];
    /* Reuse a dispatcher ID only when every inferred type matches. */
    int types[SW_MAX_GEN_PARAMS];
    sw_generic_infer_types(p, g, args, *nargs, line, types);
    for (int i = 0; i < ac->nmethods; i++)
        if (ac->template_id[i] == mi + 1 &&
            !memcmp(ac->bindings[i], types, sizeof(types))) return i;
    if (ac->nmethods == SW_MAX_ACTOR_METHODS)
        sw_die(line, "too many specialized methods in actor '%s'", ac->name);
    int id = ac->nmethods++;
    ac->template_id[id] = mi + 1;
    memcpy(ac->bindings[id], types, sizeof(types));
    SwFunc *f = &ac->methods[id];
    *f = *m;
    f->is_generic = 0;
    f->has_result = g->has_result;
    f->inout_mask = g->inout_mask;
    f->body_pos = g->body_pos;
    f->body_line = g->body_line;
    f->body_tok = g->body_tok;
    f->ret_type = sw_subst_type(p, g->ret_type, types, g->ntypes);
    sw_actor_check_result(p, ac, f, line);
    for (int i = 0; i < f->nparams; i++) {
        int type = sw_subst_type(p, g->ptypes[i], types, g->ntypes);
        if (!sw_actor_value_type(p, type)) sw_die(line, "unsupported generic actor argument type");
        f->ptypes[i] = type;
    }
    return id;
}

unsigned sw_actor_prepare_args(SwiftParser *p, SwActor *ac, SwFunc *f,
                                  SwVal *args, unsigned nargs, int line,
                                  uint16_t *flat) {
    if (f) nargs = sw_fill_defaults(p, f, args, nargs, line);
    int expected = f ? f->nparams : 0;
    if ((int)nargs != expected)
        sw_die(line, "actor '%s' method expects %d arguments, got %u",
               ac->name, expected, nargs);
    unsigned words = 0, nborrow = 0;
    SwBorrow borrowed[16];
    for (unsigned i = 0; i < nargs; i++) {
        if ((int)i + 1 == f->isolated_param) continue;
        int type = f->ptypes[i];
        if (sw_is_optional(p, type) && p->types[p->types[type].inner].kind != SW_T_CALLBACK &&
            !(f == &ac->init && sw_is_protocol(p, p->types[type].inner)) &&
            !sw_actor_value_type(p, type)) sw_die(line, "unsupported optional actor argument payload");
        if (p->types[f->ptypes[i]].kind == SW_T_VALUE_ARRAY && !sw_actor_value_type(p, f->ptypes[i]))
            sw_die(line, "unsupported actor array argument payload");
        if ((sw_is_struct(p, f->ptypes[i]) || sw_is_enum(p, f->ptypes[i])) &&
            !sw_actor_value_type(p, f->ptypes[i]))
            sw_die(line, "unsupported actor %s argument payload", sw_is_enum(p, f->ptypes[i]) ? "enum" : "struct");
        SwVal a = sw_call_argument(p, f, i, args[i], borrowed, &nborrow, line);
        /* A queued call can outlive a mutable String's current contents. */
        a = sw_copy_aggregate_field(p, a, f->ptypes[i], line);
        if (a.n != sw_type_nvals(p, f->ptypes[i]) || words + a.n > SW_MAX_WIRES)
            sw_die(line, "invalid actor argument width");
        for (int j = 0; j < a.n; j++) flat[words++] = a.w[j];
    }
    return words;
}



uint16_t sw_actor_roundtrip(SwiftParser *p, uint32_t mbox_off,
                                   int method_id, const uint16_t *flat,
                                   unsigned nargs, int line) {
    uint16_t token = sw_const(SW_MAX_PENDING + 1);
    sw_actor_send_request(p, mbox_off, method_id, token, flat, nargs, line);
    return sw_actor_await_token(p, token, line);
}



void sw_actor_send_method(SwiftParser *p, SwActor *ac, int method_id,
                                 uint16_t handle, const uint16_t *flat,
                                 unsigned nargs, uint16_t token, int line) {
    uint32_t end = cf_new_label(line);
    for (int k = 0; k < ac->ninstances; k++) {
        uint32_t match = cf_new_label(line);
        uint32_t next = cf_new_label(line);
        uint16_t hk = sw_const(k);
        cf_ir_set_node_bits(hk, 64, false);
        uint16_t cmp = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ,
                               handle, hk, WIRE_NONE, 0);
        sw_node(OP_BRNZ, 0, 0, cmp, WIRE_NONE, WIRE_NONE, (int32_t)match);
        sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)next);
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)match);
        sw_actor_send_request(p, ac->inst[k].mbox_off, method_id, token,
                              flat, nargs, line);
        sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)end);
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)next);
    }
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)end);
}



static void sw_actor_publish_shared(SwiftParser *p, SwActor *ac, int id, int line) {
    for (int i = 0; i < ac->nfields; i++) {
        if (!ac->nonisolated[i] || !ac->has_default[i]) continue;
        SwType type = p->types[ac->fields[i].type];
        SwVal args[16];
        uint16_t ref;
        if (type.kind == SW_T_ACTOR) {
            /* Dispatch is serial. Complete the child request on the caller
             * before the parent can run, never from inside its handler. */
            int child = ac->inst[id].child_id[i];
            (void)sw_actor_initialize(p, &p->actors[type.ref], child, args, 0, ac->child_line[i]);
            ref = sw_const(child);
        } else {
            ref = sw_make_class(p, &p->classes[type.ref], args, 0, line).w[0];
        }
        sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), sw_glob_addr(ac->shared_off[i]),
                WIRE_NONE, ref, id * 8);
    }
}

static SwVal sw_actor_shared_value(SwiftParser *p, SwActor *ac, int fi, uint16_t id, int line) {
    if (p->type_scope == ac->type_id && (p->pending_shared_fields & (UINT64_C(1) << fi)))
        sw_die(line, "nonisolated field read before initialization");
    uint16_t addr = sw_array_elem_addr(p, sw_glob_addr(ac->shared_off[fi]), id, line);
    uint16_t obj = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), addr, WIRE_NONE, WIRE_NONE, 0);
    return (SwVal){.type = ac->fields[fi].type, .n = 1, .w = {obj}};
}

SwVal sw_actor_isolated_field(SwiftParser *p, SwVar *self, int fi, int line) {
    if (!p->in_actor_method || self != &p->vars[0] || !sw_is_actor(p, self->type))
        sw_die(line, "isolated actor fields require self");
    SwActor *ac = &p->actors[p->types[self->type].ref];
    if (fi < 0 || fi >= ac->nfields || ac->nonisolated[fi])
        sw_die(line, "expected an isolated actor field");
    SwVar *state = &ac->inst[p->actor_self_id].state[fi];
    SwVal field = sw_read_var(p, state);
    if (!state->is_var) field.lv_var = NULL;
    return field;
}

static uint16_t sw_actor_initialize(SwiftParser *p, SwActor *ac, int id,
                                    SwVal *args, unsigned nargs, int line) {
    uint16_t flat[SW_MAX_WIRES];
    SwFunc *f = &ac->init;
    if (ac->has_init) {
        for (unsigned index = 0; index < (unsigned)f->nparams; index++) {
            if (index < nargs && args[index].type != SW_TYPE_INVALID) continue;
            if (!(f->default_mask & (1u << index))) sw_die(line, "missing actor initializer argument");
            SwSave site = ac->init_defaults[index];
            if (site.line && sw_is_actor(p, f->ptypes[index])) {
                int type = f->ptypes[index];
                if (ac->inst[id].supplied_mask & (1u << index))
                    sw_die(line, "actor default argument discovery mismatch");
                int child = ac->inst[id].default_id[index];
                SwVal empty[16];
                (void)sw_actor_initialize(p, &p->actors[p->types[type].ref], child, empty, 0, site.line);
                args[index] = (SwVal){.type = type, .n = 1, .w = {sw_const(child)}};
            } else if (site.line) {
                SwLexer saved = p->lex;
                int scope = p->type_scope;
                p->type_scope = ac->type_id;
                p->lex.pos = site.pos;
                p->lex.line = site.line;
                p->lex.t = site.t;
                args[index] = sw_primary(p);
                p->lex = saved;
                p->type_scope = scope;
            } else args[index] = sw_default_argument(p, f, index, line);
            if (index >= nargs) nargs++;
        }
    }
    unsigned words = sw_actor_prepare_args(p, ac, ac->has_init ? &ac->init : NULL,
                                            args, nargs, line, flat);
    sw_actor_publish_shared(p, ac, id, line);
    return sw_actor_roundtrip(p, ac->inst[id].mbox_off, 0, flat, words, line);
}

SwVal sw_actor_instance(SwiftParser *p, SwActor *ac, int i, int line) {
    if (!p->in_top_level) sw_die(line, "static actor access requires top-level code");
    SwActorInstance *inst = &ac->inst[i];
    uint32_t done = cf_new_label(line);
    sw_node(OP_BRNZ, 0, 0, sw_read_slot(inst->ready_slot), WIRE_NONE, WIRE_NONE, done);
    SwVal args[16];
    (void)sw_actor_initialize(p, ac, i, args, 0, line);
    sw_write_slot(inst->ready_slot, sw_const(1));
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
    return (SwVal){.type = ac->type_id, .n = 1, .w = {sw_const(i)}};
}

static SwVal sw_actor_static(SwiftParser *p, SwActor *ac, int line) {
    sw_expect_sym(p, ".");
    for (int i = 0; i < ac->ninstances; i++) {
        SwActorInstance *inst = &ac->inst[i];
        if (!inst->static_name[0] || p->lex.t.kind != SW_ID ||
            strcmp(inst->static_name, p->lex.t.text)) continue;
        sw_next(&p->lex);
        return sw_actor_instance(p, ac, i, line);
    }
    sw_die(line, "unknown static actor instance '%s.%s'", ac->name, p->lex.t.text);
    return (SwVal){0};
}

/* Evaluate a direct self.init argument list once on the caller. The
 * designated initializer remains the sole message sent to the actor. */
static void sw_delegate_arguments(SwiftParser *p, SwActor *ac, SwVal *args,
                                  unsigned *count, char labels[16][48], int line) {
    for (SwInitializer *d = ac->delegating_inits; d; d = d->next) {
        if (d->nparams != (int)*count) continue;
        int i = 0;
        while (i < d->nparams && !strcmp(d->labels[i], labels[i])) i++;
        if (i != d->nparams) continue;
        SwLexer saved = p->lex;
        unsigned first = p->var_count;
        int scope = p->type_scope;
        p->type_scope = ac->type_id;
        for (i = 0; i < d->nparams; i++) {
            SwVal arg = sw_convert(p, args[i], d->types[i], line);
            sw_add_local(p, d->names[i], d->types[i], (SwVal){.type = SW_TYPE_INVALID}, line);
            SwVar *binding = &p->vars[p->var_count - 1];
            if (arg.n != binding->n) sw_die(line, "invalid actor initializer argument");
            for (int j = 0; j < arg.n; j++) sw_write_slot(binding->slots[j], arg.w[j]);
        }
        p->lex.pos = d->body.pos;
        p->lex.line = d->body.line;
        p->lex.t = d->body.t;
        sw_labeled_args(p, args, count, d->body.line, labels);
        p->lex = saved;
        p->var_count = first;
        p->type_scope = scope;
        return;
    }
}

SwVal sw_actor_construct(SwiftParser *p, SwActor *ac, int line) {
    if (!p->in_top_level)
        sw_die(line, "actor construction is only supported at top level in the S5b subset");
    if (ac->next_construct >= ac->ninstances)
        sw_die(line, "internal actor instance mismatch for '%s'", ac->name);
    int id = ac->next_construct++;
    SwVal args[64];
    unsigned nargs = 0;
    SwFunc *init = ac->has_init ? &ac->init : NULL;
    if (init && (init->default_mask || ac->delegating_inits)) {
        char labels[16][48];
        SwVal supplied[16];
        unsigned count, next = 0;
        sw_labeled_args(p, supplied, &count, line, labels);
        sw_delegate_arguments(p, ac, supplied, &count, labels, line);
        for (int i = 0; i < init->nparams; i++) {
            if (next < count && !strcmp(ac->init_labels[i], labels[next]))
                args[nargs++] = supplied[next++];
            else if (init->default_mask & (1u << i))
                args[nargs++] = (SwVal){.type = SW_TYPE_INVALID};
            else sw_die(line, "expected actor initializer argument '%s'", ac->init_labels[i]);
        }
        if (next != count) sw_die(line, "unexpected actor initializer argument '%s'", labels[next]);
    } else sw_parse_call_args(p, args, &nargs, line);
    uint16_t status = sw_actor_initialize(p, ac, id, args, nargs, line);
    if (init && p->types[init->ret_type].kind == SW_T_EFFECT_RESULT) {
        /* The caller owns the instance ID. Only the success tag crosses
         * the reply mailbox, so a failed init never exposes the handle. */
        int type = sw_type_intern(p, SW_T_EFFECT_RESULT, SW_THROWS, ac->type_id);
        SwVal result = {.type = type, .n = 2, .w = {status, sw_const(id)}};
        return sw_effect_result(p, result, p->try_mode, line);
    }
    SwVal out;
    memset(&out, 0, sizeof(out));
    out.type = ac->type_id;
    out.n = 1;
    out.w[0] = sw_const(id);
    return out;
}



static SwVal sw_actor_invoke(SwiftParser *p, SwActor *ac, int message, SwFunc *m,
                             SwVal receiver, SwVal *args, unsigned nargs, int line) {
    uint16_t flat[SW_MAX_WIRES];
    unsigned words = sw_actor_prepare_args(p, ac, m, args, nargs, line, flat);
    if (ac->scalar_storage) {
        if (words >= MAX_CALL_ARGS || words >= SW_MAX_WIRES || message < 1 || message > ac->nmethods)
            sw_die(line, "invalid scalar actor call");
        unsigned *id = &ac->scalar_core[message - 1];
        if (!*id) {
            if (g_cf.core_count == MAX_CORES) sw_die(line, "too many actor methods");
            *id = g_cf.core_count++;
        }
        memmove(flat + 1, flat, words * sizeof(*flat));
        flat[0] = receiver.w[0];
        return (SwVal){.type = m->ret_type, .n = 1, .w = {sw_call_raw(p, *id, flat, words + 1, line)}};
    }
    uint16_t handle = sw_actor_norm(receiver.w[0], 64, false);
    if (!ac->ninstances) sw_actor_reserve_receiver(p, ac, line);
    uint16_t token = sw_const(SW_MAX_PENDING + 1);
    sw_actor_send_method(p, ac, message, handle, flat, words, token, line);
    uint16_t ret = sw_actor_await_token(p, token, line);
    SwVal out;
    memset(&out, 0, sizeof(out));
    out.type = m->ret_type;
    out.n = sw_type_nvals(p, out.type);
    out.w[0] = ret;
    for (int i = 1; i < out.n; i++)
        out.w[i] = sw_actor_recv_int(p, sw_actor_reply_off(p), line);
    /* Drain every writeback before propagating a thrown result. */
    sw_actor_writeback(p, m, args, NULL, line);
    sw_owned_result(p, out, line);
    out = sw_effect_result(p, out, p->try_mode, line);
    if (out.type >= 0) sw_detach_return(p, out.type, &out, line);
    return out;
}

SwVal sw_isolated_call(SwiftParser *p, SwFunc *f, SwVal *args, unsigned n, int line) {
    if (!p->in_top_level || !p->awaiting)
        sw_die(line, "isolated function requires a top-level await");
    if (n != (unsigned)f->nparams) sw_die(line, "wrong argument count for isolated function");
    if (!f->isolated_message) sw_die(line, "unresolved isolated function");
    for (unsigned j = 0; j < n; j++) {
        if (args[j].is_borrow) sw_die(line, "isolated arguments cannot be inout");
        if (!sw_is_actor(p, f->ptypes[j]) && !sw_actor_value_type(p, f->ptypes[j]))
            sw_die(line, "unsupported isolated function argument type");
    }
    int i = f->isolated_param - 1;
    int type = f->ptypes[i];
    SwVal receiver = sw_convert(p, args[i], type, line);
    SwActor *ac = &p->actors[p->types[type].ref];
    return sw_actor_invoke(p, ac, f->isolated_message, f, receiver, args, n, line);
}

SwVal sw_actor_call_method(SwiftParser *p, SwActor *ac,
                                  int mi, SwVal receiver, int line) {
    if (!p->in_top_level && !p->awaiting)
        sw_die(line, "actor calls in functions require await");
    if (receiver.n != 1)
        sw_die(line, "malformed actor value");
    SwVal args[64];
    unsigned nargs = 0;
    mi = sw_actor_method_args(p, ac, mi, args, &nargs, line);
    SwFunc *m = &ac->methods[mi];
    return sw_actor_invoke(p, ac, mi + 1, m, receiver, args, nargs, line);
}



uint16_t sw_bool_wire(SwiftParser *p, SwVal v, const char *where, int line) {
    if (v.n != 1 || sw_is_struct(p, v.type))
        sw_die(line, "%s requires a Bool value", where);
    if (sw_is_array(p, v.type))
        sw_die(line, "%s cannot use an array value", where);
    if (sw_is_optional(p, v.type))
        sw_die(line, "%s cannot use an optional value; unwrap it with ! or ??", where);
    if (!sw_is_bool(p, v.type))
        sw_die(line, "%s requires a Bool value", where);
    return v.w[0];
}



uint16_t sw_cond(SwiftParser *p, SwVal v, int line) {
    if (v.n != 1 || sw_is_struct(p, v.type))
        sw_die(line, "condition must be a Bool value");
    if (sw_is_array(p, v.type))
        sw_die(line, "condition cannot be an array");
    if (sw_is_optional(p, v.type))
        sw_die(line, "condition cannot be an optional; use 'if let' or unwrap it");
    if (!sw_is_bool(p, v.type))
        sw_die(line, "condition must be a Bool value");
    return v.w[0];
}



static int sw_find_enum_case(SwEnum *en, const char *name) {
    for (int i = 0; i < en->ncases; i++)
        if (!strcmp(en->cases[i].name, name)) return i;
    return -1;
}

int sw_enum_case_index(SwiftParser *p, SwEnum *en, const char *name, int line) {
    (void)p;
    int index = sw_find_enum_case(en, name);
    if (index >= 0) return index;
    sw_die(line, "enum '%s' has no case '%s'", en->name, name);
    return -1;
}



SwVal sw_enum_raw_string(SwiftParser *p, SwVal value, int line) {
    SwEnum *en = &p->enums[p->types[value.type].ref];
    SwVal result = {.type = SW_TYPE_STRING, .n = 2};
    if (!en->ncases) sw_die(line, "raw enum has no cases");
    for (int i = 0; i < en->ncases; i++) {
        SwEnumCase *ec = &en->cases[i];
        SwVal text = sw_string_value(p, ec->raw, ec->raw_len, line);
        if (!i) result = text;
        else {
            uint16_t match = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ,
                                     value.w[0], sw_const(ec->value), WIRE_NONE, 0);
            for (int j = 0; j < 2; j++)
                result.w[j] = sw_node(OP_MUX, FLAG_PURE, 0, text.w[j], result.w[j], match, 0);
        }
    }
    return result;
}

/* Materialize only when source code names the synthesized CodingKeys.
 * Keep explicit raw keys and the decoder's existing field order intact. */
static SwEnum *sw_coding_keys(SwiftParser *p, const SwToken *name) {
    if (!sw_is_struct(p, p->type_scope)) return NULL;
    SwStruct *sd = &p->structs[p->types[p->type_scope].ref];
    if (sd->coding_keys) return &p->enums[p->types[sd->coding_keys].ref];
    if (!sd->codable && !sd->decodable) return NULL;
    if (p->enum_count == SW_MAX_ENUMS || sd->nfields > SW_MAX_ENUM_CASES)
        sw_die(name->line, "too many synthesized coding keys");
    int idx = p->enum_count++;
    SwEnum *keys = &p->enums[idx];
    memset(keys, 0, sizeof(*keys));
    sw_static_name(keys->name, sizeof(keys->name), sd->name, name);
    keys->type_id = sw_type_intern(p, SW_T_ENUM, idx, 0);
    keys->coding_key = keys->string_raw = keys->equatable = keys->hashable = 1;
    keys->ncases = sd->nfields;
    for (int j = 0; j < sd->nfields; j++) {
        SwEnumCase *field = &keys->cases[j];
        strcpy(field->name, sd->fields[j].name);
        strcpy(field->raw, field->name);
        field->raw_len = strlen(field->raw);
        field->value = sd->key_index[j] = j;
    }
    sd->coding_keys = keys->type_id;
    return keys;
}

/* Keep dense case tags for switch and CaseIterable. */
static SwVal sw_enum_raw_number(SwEnum *en, SwVal value) {
    uint16_t bits = sw_const(0);
    for (int i = 0; i < en->ncases; i++) {
        SwEnumCase *ec = &en->cases[i];
        uint16_t match = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, value.w[0], sw_const(ec->value), WIRE_NONE, 0);
        bits = sw_node(OP_MUX, FLAG_PURE, 0, sw_const(ec->raw_bits), bits, match, 0);
    }
    return (SwVal){.type = en->integer_raw ? en->raw_integer_type : SW_TYPE_DOUBLE, .n = 1, .w = {bits}};
}

static SwVal sw_raw_enum_init(SwiftParser *p, SwEnum *en, int line) {
    sw_expect_sym(p, "(");
    int integer = en->coding_key && !strcmp(p->lex.t.text, "intValue");
    if (p->lex.t.kind != SW_ID || (strcmp(p->lex.t.text, "rawValue") &&
        !(en->coding_key && !strcmp(p->lex.t.text, "stringValue")) && !integer))
        sw_die(line, "expected rawValue: for enum initializer");
    sw_next(&p->lex);
    sw_expect_sym(p, ":");
    SwVal key = sw_convert(p, sw_expr(p, 1), integer ? SW_TYPE_INT : en->integer_raw ? en->raw_integer_type : en->double_raw ? SW_TYPE_DOUBLE : SW_TYPE_STRING, line);
    sw_expect_sym(p, ")");
    int type = sw_type_intern(p, SW_T_OPTIONAL, 0, en->type_id);
    SwVal result = sw_optional_none(p, type, line);
    if (integer) return result;
    for (int i = 0; i < en->ncases; i++) {
        SwEnumCase *ec = &en->cases[i];
        uint16_t match;
        if (en->double_raw || en->integer_raw) {
            match = sw_node(en->integer_raw ? OP_CMP : OP_FCMP, FLAG_PURE | FLAG_BOOL, CC_EQ, key.w[0], sw_const(ec->raw_bits), WIRE_NONE, 0);
        } else {
            SwVal text = sw_string_value(p, ec->raw, ec->raw_len, line);
            match = sw_string_compare(p, key, text, "==", line).w[0];
        }
        result.w[0] = sw_node(OP_OR, FLAG_PURE | FLAG_BOOL, 0, result.w[0], match, WIRE_NONE, 0);
        result.w[1] = sw_node(OP_MUX, FLAG_PURE, 0, sw_const(ec->value), result.w[1], match, 0);
    }
    return result;
}

/* Project synthesized cases in declaration order without building an
 * intermediate tag array or dispatching a key path for each element. */
int sw_raw_case_map(SwiftParser *p, SwEnum *en) {
    if (en && (!en->case_iterable || !en->string_raw || sw_static_let(p, en->type_id, "allCases"))) return 0;
    SwLexer saved = p->lex;
    if (sw_accept_sym(p, ".") && p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "map")) {
        sw_next(&p->lex);
        if (sw_accept_sym(p, "(") && sw_accept_sym(p, "\\") && sw_accept_sym(p, ".") &&
            p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "rawValue")) {
            sw_next(&p->lex);
            sw_expect_sym(p, ")");
            return 1;
        }
    }
    p->lex = saved;
    return 0;
}

static SwVal sw_enum_all_cases(SwiftParser *p, SwEnum *en, int line) {
    int raw = sw_raw_case_map(p, en);
    int type = sw_array_type(p, raw ? SW_TYPE_STRING : en->type_id, line);
    uint16_t count = sw_const(en->ncases);
    /* Appending a value array copies it, so repeated reads can reuse storage. */
    char name[64];
    snprintf(name, sizeof(name), "__cf_swift_cases_%d", p->array_site_count++);
    unsigned stride = raw ? 16 : 8;
    uint32_t off = sw_global_alloc(p, name, (uint32_t)en->ncases * stride, 8, (CType){.base = TY_I64});
    uint16_t base = sw_glob_addr(off);
    for (int i = 0; i < en->ncases; i++) {
        SwEnumCase *ec = &en->cases[i];
        if (raw) {
            SwVal text = sw_string_value(p, ec->raw, ec->raw_len, line);
            for (int j = 0; j < 2; j++)
                sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), base, WIRE_NONE, text.w[j], i * stride + j * 8);
        } else sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), base, WIRE_NONE, sw_const(ec->value), i * stride);
    }
    return (SwVal){.type = type, .n = 2, .w = {base, count}};
}

/* Select an overloaded case by argument labels before evaluating payloads. */
static int sw_enum_constructor(SwiftParser *p, SwEnum *en, int ci, int line) {
    const char *name = en->cases[ci].name;
    int count = 0;
    for (int i = 0; i < en->ncases; i++) count += !strcmp(en->cases[i].name, name);
    if (count < 2) return ci;
    SwLexer look = p->lex;
    int call = look.t.kind == SW_SYM && !strcmp(look.t.text, "(");
    if (call) sw_next(&look);
    for (int i = 0; i < en->ncases; i++) {
        SwEnumCase *item = &en->cases[i];
        if (strcmp(item->name, name)) continue;
        if (!call && !item->nfields) return i;
        if (!call || !item->nfields) continue;
        char labels[SW_MAX_FIELDS][48];
        for (int j = 0; j < item->nfields; j++)
            strcpy(labels[j], item->field_names[j][0] ? item->field_names[j] : "_");
        if (sw_call_matches(look, item->nfields, labels, NULL, NULL)) return i;
    }
    sw_die(line, "no matching overload of enum case '%s'", name);
    return -1;
}

SwVal sw_enum_value(SwiftParser *p, SwEnum *en, int ci, int line) {
    if (en->pending_layout) sw_layout_enum(p, en);
    ci = sw_enum_constructor(p, en, ci, line);
    SwEnumCase *ec = &en->cases[ci];
    SwVal v;
    memset(&v, 0, sizeof(v));
    v.type = en->type_id;
    if (!en->has_payload) {
        v.n = 1;
        v.w[0] = sw_const(ec->value);
        return v;
    }
    v.n = 1 + en->payload_nvals;
    v.w[0] = sw_const(ec->value);
    for (int i = 0; i < en->payload_nvals; i++) v.w[1 + i] = sw_const(0);
    if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "(")) {
        if (ec->nfields == 0)
            sw_die(line, "enum case '%s' has no payload", ec->name);
        sw_next(&p->lex);
        int ai = 0;
        if (!(p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, ")"))) {
            for (;;) {
                if (ai >= ec->nfields)
                    sw_die(line, "too many payload values for '%s'", ec->name);
                SwSave save = {p->lex.pos, p->lex.line, p->lex.t};
                if (p->lex.t.kind == SW_ID) {
                    sw_next(&p->lex);
                    if (!sw_accept_sym(p, ":")) {
                        p->lex.pos = save.pos;
                        p->lex.line = save.line;
                        p->lex.t = save.t;
                    }
                }
                SwVal arg = sw_typed_expr(p, ec->field_types[ai]);
                arg = sw_convert(p, arg, ec->field_types[ai], line);
                int fn = sw_type_nvals(p, ec->field_types[ai]);
                if (arg.n != fn)
                    sw_die(line, "enum payload has the wrong shape");
                arg = sw_copy_aggregate_field(p, arg, ec->field_types[ai], line);
                for (int j = 0; j < fn; j++)
                    v.w[1 + ec->field_off[ai] + j] = arg.w[j];
                ai++;
                if (!sw_accept_sym(p, ",")) break;
            }
        }
        sw_expect_sym(p, ")");
        if (ai != ec->nfields)
            sw_die(line, "case '%s' expects %d payload value(s), got %d",
                   ec->name, ec->nfields, ai);
    } else if (ec->nfields > 0) {
        sw_die(line, "case '%s' requires %d payload value(s)",
               ec->name, ec->nfields);
    }
    return v;
}



uint16_t sw_range_bound(SwiftParser *p, SwVal range, int index,
                              const char *what, int line) {
    if (range.n != 2 || p->types[range.type].ref != SW_TYPE_INT)
        sw_die(line, "integer range required for %s", what);
    SwVal bound;
    memset(&bound, 0, sizeof(bound));
    bound.type = SW_TYPE_INT;
    bound.n = 1;
    bound.w[0] = range.w[index];
    return sw_int_wire(p, bound, what, line);
}



void sw_array_slice_copy(SwiftParser *p, uint16_t dest, uint16_t src,
                                   uint16_t start, uint16_t count, int line) {
    unsigned idx_slot = sw_new_slot(p->core);
    sw_write_slot(idx_slot, sw_const(0));
    uint32_t loop = cf_new_label(line);
    uint32_t done = cf_new_label(line);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)loop);
    uint16_t idx = sw_read_slot(idx_slot);
    uint16_t more = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT,
                            idx, count, WIRE_NONE, 0);
    sw_node(OP_BRZ, 0, 0, more, WIRE_NONE, WIRE_NONE, (int32_t)done);
    uint16_t src_idx = sw_node(OP_ADD, FLAG_PURE, 0, start, idx,
                               WIRE_NONE, 0);
    uint16_t src_addr = sw_array_elem_addr(p, src, src_idx, line);
    uint16_t word = sw_node(OP_MEM_LD, FLAG_PURE, sw_mem_aux_i64(), src_addr,
                            WIRE_NONE, WIRE_NONE, 0);
    uint16_t dst_addr = sw_array_elem_addr(p, dest, idx, line);
    sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), dst_addr, WIRE_NONE, word, 0);
    uint16_t next = sw_node(OP_ADD, FLAG_PURE, 0, idx, sw_const(1),
                            WIRE_NONE, 0);
    sw_write_slot(idx_slot, next);
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)loop);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)done);
}



SwVal sw_array_slice(SwiftParser *p, SwVal array, SwVal range, int line) {
    if (!sw_is_array(p, array.type) || !sw_is_range(p, range.type))
        sw_die(line, "malformed array slice");
    if (array.n != 2 || range.n != 2)
        sw_die(line, "malformed array slice value");
    int inclusive = p->types[range.type].inner != 0;
    uint16_t start = sw_range_bound(p, range, 0, "slice start", line);
    uint16_t end = sw_range_bound(p, range, 1, "slice end", line);
    uint16_t count = sw_node(OP_SUB, FLAG_PURE, 0, end, start, WIRE_NONE, 0);
    if (inclusive)
        count = sw_node(OP_ADD, FLAG_PURE, 0, count, sw_const(1),
                        WIRE_NONE, 0);
    long long lo, hi, n;
    int have_bounds = sw_const_eval(start, &lo, 0) && sw_const_eval(end, &hi, 0);
    int capacity = p->types[array.type].inner;
    if (have_bounds && capacity > 0) {
        if (inclusive) {
            if (lo < 0 || hi < lo - 1 || hi >= capacity)
                sw_die(line, "constant array slice is out of bounds");
        } else {
            if (lo < 0 || hi < lo || hi > capacity)
                sw_die(line, "constant array slice is out of bounds");
        }
    }
    if (sw_const_eval(count, &n, 0) && (n < 0 || n > SW_MAX_ARRAY))
        sw_die(line, "array slice result exceeds the %d-element limit",
               SW_MAX_ARRAY);
    uint32_t off = sw_array_alloc_site(p, SW_MAX_ARRAY, "array slice", line);
    uint16_t dest = sw_glob_addr(off);
    sw_array_slice_copy(p, dest, array.w[0], start, count, line);
    int type = sw_type_intern(p, SW_T_ARRAY, SW_TYPE_INT, 0);
    SwVal out;
    memset(&out, 0, sizeof(out));
    out.type = type;
    out.n = 2;
    out.w[0] = dest;
    out.w[1] = count;
    return out;
}



static SwVal sw_array_literal(SwiftParser *p, int context) {
    int line = p->lex.t.line;
    sw_next(&p->lex);                       /* [ */
    if (sw_accept_sym(p, ":")) {
        sw_expect_sym(p, "]");
        SwVal empty = {.type = SW_TYPE_EMPTY_DICT, .n = 2};
        empty.w[0] = empty.w[1] = sw_const(0);
        return empty;
    }
    if (sw_accept_sym(p, "]")) {
        SwVal empty = {.type = SW_TYPE_EMPTY_ARRAY, .n = 2};
        empty.w[0] = empty.w[1] = sw_const(0);
        return empty;
    }
    SwVal items[SW_MAX_ARRAY];
    int n = 0;
    for (;;) {
        if (n == SW_MAX_ARRAY)
            sw_die(line, "array literal exceeds the %d-element limit",
                   SW_MAX_ARRAY);
        /* A leading qualified enum case supplies context for subsequent
         * shorthand cases even when the array has no declared type. */
        int inferred = n && context < 0 && sw_is_enum(p, items[0].type) &&
                       p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, ".");
        SwVal item = context >= 0 && p->types[context].kind == SW_T_DICT ? sw_typed_expr(p, p->types[context].ref) :
                     inferred ? sw_typed_expr(p, items[0].type) :
                     context >= 0 && p->types[context].kind == SW_T_ANY ? sw_typed_expr(p, context) :
                     context >= 0 && (p->types[context].kind == SW_T_VALUE_ARRAY || p->types[context].kind == SW_T_SET) &&
                     (p->types[p->types[context].inner].kind == SW_T_VALUE_ARRAY ||
                      p->types[p->types[context].inner].kind == SW_T_PASTEBOARD_TYPE ||
                      sw_is_struct(p, p->types[context].inner) || sw_is_enum(p, p->types[context].inner))
            ? sw_typed_expr(p, p->types[context].inner) : sw_expr(p, 1);
        if (!n && sw_accept_sym(p, ":")) {
            if (context >= 0 && p->types[context].kind == SW_T_ANY)
                context = sw_dict_type(p, SW_TYPE_STRING, context, line);
            int expected = context >= 0 && p->types[context].kind == SW_T_DICT ? p->types[context].inner : -1;
            SwVal value = expected >= 0 ? sw_typed_expr(p, expected) : sw_expr(p, 1);
            int type = context >= 0 && p->types[context].kind == SW_T_DICT ?
                       context : sw_dict_type(p, item.type, value.type, line);
            SwVar temp = {.type = type, .n = 2, .is_var = 1};
            for (int j = 0; j < 2; j++) {
                temp.slots[j] = sw_new_slot(p->core);
                sw_write_slot(temp.slots[j], sw_const(0));
            }
            for (;;) {
                sw_dict_access(p, sw_read_var(p, &temp), item, &value, line);
                if (!sw_accept_sym(p, ",") || (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "]"))) break;
                item = sw_typed_expr(p, p->types[type].ref);
                sw_expect_sym(p, ":");
                value = sw_typed_expr(p, p->types[type].inner);
            }
            sw_expect_sym(p, "]");
            SwVal dict = sw_read_var(p, &temp);
            dict.lv_var = NULL;
            return dict;
        }
        if (context >= 0 && p->types[context].kind == SW_T_ANY)
            item = sw_convert(p, item, context, line);
        if (context >= 0 && (p->types[context].kind == SW_T_VALUE_ARRAY ||
                             p->types[context].kind == SW_T_SET))
            item = sw_convert(p, item, p->types[context].inner, line);
        if (n && item.type != items[0].type) {
            int first = items[0].type;
            if (sw_is_optional(p, first) &&
                (item.type == SW_TYPE_NIL || item.type == p->types[first].inner)) {
                item = sw_convert(p, item, first, line);
            } else if (item.type == SW_TYPE_NIL ||
                       (sw_is_optional(p, item.type) && p->types[item.type].inner == first)) {
                int opt = item.type == SW_TYPE_NIL ? sw_type_intern(p, SW_T_OPTIONAL, 0, first) : item.type;
                for (int j = 0; j < n; j++) items[j] = sw_convert(p, items[j], opt, line);
                item = sw_convert(p, item, opt, line);
            }
        }
        if (item.type < 0) sw_die(line, "array element needs a concrete type");
        if (n && item.type != items[0].type) sw_die(line, "array elements have different types");
        items[n++] = sw_copy_aggregate_field(p, item, item.type, line);
        if (!sw_accept_sym(p, ",") || (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "]"))) break;
    }
    sw_expect_sym(p, "]");
    if (items[0].type != SW_TYPE_INT || (context >= 0 && p->types[context].kind == SW_T_SET)) {
        int type = sw_array_type(p, items[0].type, line);
        return sw_pack_array_items(p, type, items[0].type, items, n, line);
    }
    if (p->in_actor_method)
        sw_die(line, "arrays in actor methods are not in the S6a subset");
    if ((g_cf.cli_flags & CLI_VERILOG) && sw_actor_total_instances(p) > 0)
        sw_die(line, "arrays and actors cannot share an RTL program");
    int type = sw_type_intern(p, SW_T_ARRAY, SW_TYPE_INT, n);
    uint32_t off = sw_array_alloc_site(p, n, "array literal", line);
    uint16_t base = sw_glob_addr(off);
    uint8_t aux = sw_mem_aux_i64();
    for (int i = 0; i < n; i++) {
        uint16_t word = sw_int_wire(p, items[i], "array literal element", line);
        sw_node(OP_MEM_ST, 0, aux, base, WIRE_NONE, word, i * 8);
    }
    SwVal out;
    memset(&out, 0, sizeof(out));
    out.array_literal = 1;
    out.byte_literals = 1;
    for (int i = 0; i < n; i++) {
        long long value;
        if (!items[i].integer_literal || !sw_const_eval(items[i].w[0], &value, 0) || value < 0 || value > 255) {
            out.byte_literals = 0;
            break;
        }
    }
    out.type = type;
    out.n = 2;
    out.w[0] = base;
    out.w[1] = sw_const(n);
    return out;
}



/* Swift's &Int argument needs addressable storage across the C call.
 * Copy the whole word both ways so a short fill preserves the other bytes. */
static SwVal sw_random_bytes(SwiftParser *p, int line) {
    sw_next(&p->lex);
    sw_expect_sym(p, "(");
    if (p->lex.t.kind != SW_ID || strcmp(p->lex.t.text, "kSecRandomDefault"))
        sw_die(line, "expected kSecRandomDefault");
    sw_next(&p->lex);
    sw_expect_sym(p, ",");
    if (p->lex.t.kind != SW_INT || p->lex.t.value > 8)
        sw_die(line, "SecRandomCopyBytes requires a literal count from 0 to 8 for &Int");
    int count = (int)p->lex.t.value;
    sw_next(&p->lex);
    sw_expect_sym(p, ",");
    sw_expect_sym(p, "&");
    if (p->lex.t.kind != SW_ID) sw_die(line, "expected an Int variable");
    SwVar *v = sw_var(p, p->lex.t.text, line);
    if (!v->is_var || v->type != SW_TYPE_INT)
        sw_die(line, "SecRandomCopyBytes requires a mutable Int variable");
    sw_next(&p->lex);
    sw_expect_sym(p, ")");

    uint32_t off = p->core->local_mem_bytes;
    p->core->local_mem_bytes += 8;
    uint16_t addr = sw_node(OP_STACK_ADDR, FLAG_PURE, 0, WIRE_NONE,
                            WIRE_NONE, WIRE_NONE, off);
    sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), addr, WIRE_NONE,
            sw_read_slot(v->slots[0]), 0);
    CType ptr = {.base = TY_VOID, .ptr_depth = 1};
    CType types[] = {ptr, {.base = TY_U64}, ptr};
    uint16_t args[] = {sw_const(0), sw_const(count), addr};
    SwVal status = {.type = SW_TYPE_INT, .n = 1};
    status.w[0] = sw_extern_call(p, "SecRandomCopyBytes", (CType){.base = TY_I32},
                                 args, 3, types, line);
    sw_write_slot(v->slots[0], sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(),
                                       addr, WIRE_NONE, WIRE_NONE, 0));
    return status;
}

uint16_t sw_stack_buffer(SwiftParser *p, unsigned bytes) {
    uint32_t off = p->core->local_mem_bytes;
    p->core->local_mem_bytes += (bytes + 7u) & ~7u;
    return sw_node(OP_STACK_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, off);
}

/* Swift calls, locals and aggregates carry untyped 64-bit words. Change
 * register classes via a private stack slot without numeric conversion. */
uint16_t sw_double_bits(SwiftParser *p, uint16_t wire, int to_float) {
    uint16_t addr = sw_stack_buffer(p, 8);
    sw_node(OP_MEM_ST, to_float ? 0 : FLAG_FLOAT, to_float ? MEM_I64 : MEM_F64,
            addr, WIRE_NONE, wire, 0);
    return sw_node(OP_MEM_LD, to_float ? FLAG_FLOAT : 0, to_float ? MEM_F64 : MEM_I64,
                   addr, WIRE_NONE, WIRE_NONE, 0);
}

/* Use the existing Double transport for an exactly widened binary32.
 * Round each Float operation at its original precision before widening. */
static uint16_t sw_single(uint16_t fp) {
    return sw_node(OP_F64_TO_F32, FLAG_PURE | FLAG_FLOAT | FLAG_F32, 0, fp, WIRE_NONE, WIRE_NONE, 0);
}

static SwVal sw_fp_result(SwiftParser *p, int type, uint16_t fp) {
    if (type == SW_TYPE_FLOAT)
        fp = sw_node(OP_F32_TO_F64, FLAG_PURE | FLAG_FLOAT, 0, fp, WIRE_NONE, WIRE_NONE, 0);
    return (SwVal){.type = type, .n = 1, .w = {sw_double_bits(p, fp, 0)}};
}

/* Float values are exactly widened during transport. Rounding them to an
 * integral value in double precision preserves their representability. */
static SwVal sw_round_fp(SwiftParser *p, SwVal value, const char *function, int away, int line) {
    uint16_t bits = value.w[0];
    if (away) bits = sw_node(OP_AND, FLAG_PURE, 0, bits, sw_const(INT64_MAX), WIRE_NONE, 0);
    uint16_t x = sw_double_bits(p, bits, 1);
    CType fp = {.base = TY_F64};
    uint16_t y = sw_extern_call(p, function, fp, &x, 1, &fp, line);
    uint16_t result = sw_double_bits(p, y, 0);
    if (away) {
        uint16_t sign = sw_node(OP_AND, FLAG_PURE, 0, value.w[0], sw_const(INT64_MIN), WIRE_NONE, 0);
        result = sw_node(OP_OR, FLAG_PURE, 0, sign, result, WIRE_NONE, 0);
    }
    return (SwVal){.type = value.type, .n = 1, .w = {result}};
}

static SwVal sw_round_rule(SwiftParser *p, SwVal value, const char *rule, int line) {
    if (!strcmp(rule, "up")) return sw_round_fp(p, value, "ceil", 0, line);
    if (!strcmp(rule, "down")) return sw_round_fp(p, value, "floor", 0, line);
    if (!strcmp(rule, "towardZero")) return sw_round_fp(p, value, "trunc", 0, line);
    if (!strcmp(rule, "toNearestOrEven")) return sw_round_fp(p, value, "nearbyint", 0, line);
    if (!strcmp(rule, "awayFromZero")) return sw_round_fp(p, value, "ceil", 1, line);
    if (strcmp(rule, "toNearestOrAwayFromZero")) sw_die(line, "unknown floating-point rounding rule");
    return sw_round_fp(p, value, "round", 0, line);
}

static SwVal sw_rounded(SwiftParser *p, SwVal value, int line) {
    sw_expect_sym(p, "(");
    if (sw_accept_sym(p, ")")) return sw_round_fp(p, value, "round", 0, line);
    if (sw_accept_sym(p, ".")) {
        SwToken rule = p->lex.t;
        sw_next(&p->lex);
        sw_expect_sym(p, ")");
        return sw_round_rule(p, value, rule.text, line);
    }
    int type = sw_named_type(p, "FloatingPointRoundingRule");
    SwVal rule = sw_convert(p, sw_expr(p, 1), type, line);
    sw_expect_sym(p, ")");
    if (!sw_is_enum(p, type)) sw_die(line, "expected FloatingPointRoundingRule");
    SwEnum *en = &p->enums[p->types[type].ref];
    unsigned slot = sw_new_slot(p->core);
    uint32_t done = cf_new_label(line);
    for (int i = 0; i < en->ncases; i++) {
        uint32_t next = cf_new_label(line);
        if (i + 1 < en->ncases) {
            uint16_t match = sw_compare(CC_EQ, rule.w[0], sw_const(en->cases[i].value));
            sw_node(OP_BRZ, 0, 0, match, WIRE_NONE, WIRE_NONE, next);
        }
        sw_write_slot(slot, sw_round_rule(p, value, en->cases[i].name, line).w[0]);
        if (i + 1 < en->ncases) {
            sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
            sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, next);
        }
    }
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
    return (SwVal){.type = value.type, .n = 1, .w = {sw_read_slot(slot)}};
}

SwVal sw_float_convert(SwiftParser *p, SwVal value, int type, int line) {
    if (value.type == SW_TYPE_FLOAT || value.type == SW_TYPE_DOUBLE) {
        if (type == SW_TYPE_DOUBLE || value.type == SW_TYPE_FLOAT)
            return (SwVal){.type = type, .n = 1, .w = {value.w[0]}};
        return sw_fp_result(p, type, sw_single(sw_double_bits(p, value.w[0], 1)));
    }
    int uns = value.type >= 0 && p->types[value.type].kind == SW_T_UINT64;
    if (value.type != SW_TYPE_INT && !sw_fixed_integer(p, value.type)) sw_die(line, "%s requires a numeric value",
                                                  type == SW_TYPE_FLOAT ? "Float" : "Double");
    int flags = FLAG_PURE | FLAG_FLOAT | (type == SW_TYPE_FLOAT ? FLAG_F32 : 0);
    uint16_t fp = sw_node(uns ? OP_UTOF : OP_ITOF, flags, 0, value.w[0], WIRE_NONE, WIRE_NONE, 0);
    return sw_fp_result(p, type, fp);
}

static SwVal sw_parse_uuid(SwiftParser *p, SwVal text, int line) {
    if (!sw_is_string(p, text.type)) sw_die(line, "UUID requires a String");
    CType ptr = {.base = TY_VOID, .ptr_depth = 1};
    CType types[] = {ptr, ptr};
    uint16_t length = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, text.w[1], sw_const(36), WIRE_NONE, 0);
    text.w[1] = sw_node(OP_MUX, FLAG_PURE, 0, sw_const(36), sw_const(0), length, 0);
    uint16_t args[] = {sw_packed_bytes(p, text, 0, line), sw_stack_buffer(p, 16)};
    uint16_t end = sw_node(OP_ADD, FLAG_PURE, 0, args[0], text.w[1], WIRE_NONE, 0);
    sw_node(OP_MEM_ST, 0, MEM_AUX(MEM_U8, 0), end, WIRE_NONE, sw_const(0), 0);
    for (int i = 0; i < 2; i++)
        sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), args[1], WIRE_NONE, sw_const(0), i * 8);
    uint16_t rc = sw_extern_call(p, "uuid_parse", (CType){.base = TY_I32}, args, 2, types, line);
    uint16_t valid = sw_node(OP_LNOT, FLAG_PURE | FLAG_BOOL, 0, rc, WIRE_NONE, WIRE_NONE, 0);
    int uuid = sw_type_intern(p, SW_T_UUID, 0, 0);
    SwVal result = {.type = sw_type_intern(p, SW_T_OPTIONAL, 0, uuid), .n = 3};
    result.w[0] = sw_node(OP_AND, FLAG_PURE | FLAG_BOOL, 0, valid, length, WIRE_NONE, 0);
    for (int i = 0; i < 2; i++)
        result.w[1+i] = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), args[1], WIRE_NONE, WIRE_NONE, i * 8);
    return result;
}

SwVal sw_make_uuid(SwiftParser *p, int line) {
    CType ptr = {.base = TY_VOID, .ptr_depth = 1};
    uint16_t addr = sw_stack_buffer(p, 16);
    sw_extern_call(p, "uuid_generate_random", (CType){.base = TY_VOID}, &addr, 1, &ptr, line);
    SwVal uuid = {.type = sw_type_intern(p, SW_T_UUID, 0, 0), .n = 2};
    for (int i = 0; i < 2; i++)
        uuid.w[i] = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), addr, WIRE_NONE, WIRE_NONE, i * 8);
    return uuid;
}

SwVal sw_uuid_string(SwiftParser *p, SwVal uuid, int line) {
    return sw_format_uuid(p, uuid, 0, 0, line);
}

static SwVal sw_format_uuid(SwiftParser *p, SwVal uuid, int lower, int persistent, int line) {
    CType ptr = {.base = TY_VOID, .ptr_depth = 1};
    CType types[] = {ptr, ptr};
    uint16_t args[] = {sw_stack_buffer(p, 16), sw_stack_buffer(p, 37)};
    for (int i = 0; i < 2; i++)
        sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), args[0], WIRE_NONE, uuid.w[i], i * 8);
    sw_extern_call(p, lower ? "uuid_unparse_lower" : "uuid_unparse_upper", (CType){.base = TY_VOID}, args, 2, types, line);
    SwVal result = {.type = SW_TYPE_STRING, .n = 2};
    result.w[0] = persistent ? sw_field_arena_alloc_words(p, sw_const(36), line)
                             : sw_glob_addr(sw_string_alloc_site(p, 36, "UUID string", line));
    result.w[1] = sw_const(36);
    for (int i = 0; i < 36; i++) {
        uint16_t ch = sw_node(OP_MEM_LD, 0, MEM_AUX(MEM_U8, 0), args[1], WIRE_NONE, WIRE_NONE, i);
        sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), result.w[0], WIRE_NONE, ch, i * 8);
    }
    return result;
}

/* A lock lives at a stable, zero-initialized address in the object arena.
 * Copies of the Swift reference continue to use the same Darwin lock. */
static uint16_t sw_lock_operation(SwiftParser *p, SwVal lock, const char *name, int line) {
    int attempt = !strcmp(name, "try");
    if (p->types[lock.type].ref) {
        uint16_t value = sw_objc_send(p, NULL, attempt ? "tryLock" : name, lock.w[0], NULL, 0);
        return attempt ? sw_actor_norm(value, 1, true) : value;
    }
    CType ptr = {.base = TY_VOID, .ptr_depth = 1};
    const char *symbol = attempt ? "os_unfair_lock_trylock" :
        !strcmp(name, "lock") ? "os_unfair_lock_lock" : "os_unfair_lock_unlock";
    return sw_extern_call(p, symbol, (CType){.base = attempt ? TY_U8 : TY_VOID}, lock.w, 1, &ptr, line);
}

static SwVal sw_lock_method(SwiftParser *p, SwVal lock, const char *name, int line) {
    if (!strcmp(name, "withLock")) {
        int wrapped = sw_accept_sym(p, "(");
        if (wrapped && strcmp(p->lex.t.text, "{")) {
            SwVal body = sw_expr(p, 1);
            sw_expect_sym(p, ")");
            if (body.type < 0 || p->types[body.type].kind != SW_T_CALLBACK || p->types[body.type].ref)
                sw_die(line, "withLock requires a zero-argument closure");
            sw_lock_operation(p, lock, "lock", line);
            SwVal result = sw_call_callback_raw(p, body.w[0], (SwVal){0}, p->types[body.type].inner, line, 1);
            /* Propagating the callback's failure can jump to an outer catch. */
            sw_lock_operation(p, lock, "unlock", line);
            result = sw_effect_result(p, result, p->try_mode, line);
            if (result.type >= 0) sw_detach_return(p, result.type, &result, line);
            return result;
        }
        sw_expect_sym(p, "{");
        sw_lock_operation(p, lock, "lock", line);
        unsigned saved = p->var_count;
        /* Catch inside the critical section so even an enclosing do/catch
         * cannot bypass unlock. Apply the caller's try mode after the join. */
        SwCatch failure = {.label = cf_new_label(line), .first = saved,
                           .status = sw_new_slot(p->core), .cleanup = p->cleanup};
        SwCatch *handler = p->handler;
        int *task_failure = p->task_failure, mode = p->try_mode;
        p->handler = &failure;
        p->task_failure = &failure.label;
        p->try_mode = 0;
        int floor = p->break_floor;
        p->break_floor = p->break_depth;
        SwTransformScope *outer = p->in_locked_body, *transform = p->transform;
        SwTransformScope scope = {.core = p->core, .cleanup = p->cleanup, .first = saved,
                                  .type = SW_TYPE_INVALID, .hint = SW_TYPE_INVALID, .done = cf_new_label(line)};
        if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "(")) {
            SwLexer look = p->lex;
            sw_next(&look);
            if (look.t.kind == SW_SYM && !strcmp(look.t.text, ")")) {
                sw_next(&look);
                if (!strcmp(look.t.text, "->") || !strcmp(look.t.text, "in")) {
                    p->lex = look;
                    if (sw_accept_sym(p, "->")) scope.type = sw_parse_type(p);
                    sw_expect_word(p, "in");
                }
            }
        }
        p->in_locked_body = p->transform = &scope;
        SwVal result = sw_void_value();
        int statements = 0;
        while (!sw_accept_sym(p, "}")) {
            SwToken t = p->lex.t;
            if (t.kind == SW_EOF) sw_die(line, "unterminated withLock closure");
            if (statements || (t.kind == SW_ID &&
                (!strcmp(t.text, "throw") || !strcmp(t.text, "return") || !strcmp(t.text, "let") || !strcmp(t.text, "var") ||
                 !strcmp(t.text, "if") || !strcmp(t.text, "for") || !strcmp(t.text, "guard") ||
                 !strcmp(t.text, "while") || !strcmp(t.text, "switch") ||
                 sw_assignment_ahead(&p->lex, 1)))) {
                sw_stmt(p);
            } else {
                result = scope.type >= 0 ? sw_typed_expr(p, scope.type) : sw_expr(p, 1);
                (void)sw_accept_sym(p, ";");
                if (sw_accept_sym(p, "}")) break;
                result = sw_void_value();
            }
            statements++;
        }
        if (wrapped) sw_expect_sym(p, ")");
        p->in_locked_body = outer;
        p->transform = transform;
        if (scope.returns && scope.type >= 0) {
            /* Only an explicit value return can reach the unlock join. */
            sw_node(OP_BREAKPOINT, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, 0);
            sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, scope.done);
            result = (SwVal){.type = scope.type, .n = sw_type_nvals(p, scope.type)};
            for (int j = 0; j < result.n; j++) result.w[j] = sw_read_slot(scope.slots[j]);
            sw_owned_result(p, result, line);
        } else {
            if (scope.type >= 0) result = sw_convert(p, result, scope.type, line);
            if (result.type >= 0 && sw_managed_type(p, result.type)) {
                sw_retain_value(p, result, line);
                sw_owned_result(p, result, line);
            }
            sw_release_locals(p, saved, line);
            if (scope.returns) sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, scope.done);
        }
        p->var_count = saved;
        p->break_floor = floor;
        p->handler = handler;
        p->task_failure = task_failure;
        p->try_mode = mode;
        if (failure.reached) {
            if (!mode) sw_die(line, "throwing withLock closure requires try");
            int type = result.type == SW_TYPE_VOID ? sw_type_intern(p, SW_T_UNIT, 0, 0) : result.type;
            if (result.n >= SW_MAX_WIRES) sw_die(line, "withLock result too wide");
            unsigned slots[SW_MAX_WIRES];
            for (int j = 0; j < result.n; j++) {
                slots[j] = sw_new_slot(p->core);
                sw_write_slot(slots[j], result.w[j]);
            }
            sw_write_slot(failure.status, sw_const(1));
            uint32_t unlock = cf_new_label(line);
            sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, unlock);
            sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, failure.label);
            for (int j = 0; j < result.n; j++) sw_write_slot(slots[j], sw_const(0));
            sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, unlock);
            for (unsigned j = 0; j < saved; j++)
                if (p->vars[j].deferred != failure.deferred[j]) p->vars[j].deferred = SW_LOCAL_MAYBE;
            SwVal effect = {.type = sw_type_intern(p, SW_T_EFFECT_RESULT, SW_THROWS, type),
                            .n = result.n + 1, .w = {sw_read_slot(failure.status)}};
            for (int j = 0; j < result.n; j++) effect.w[j+1] = sw_read_slot(slots[j]);
            sw_lock_operation(p, lock, "unlock", line);
            return sw_effect_result(p, effect, mode, line);
        }
        sw_lock_operation(p, lock, "unlock", line);
        result.lv_var = NULL;
        result.lv_mem = 0;
        return result;
    }
    sw_expect_sym(p, "(");
    sw_expect_sym(p, ")");
    if (!strcmp(name, "try")) {
        SwVal ok = {.type = SW_TYPE_BOOL, .n = 1};
        ok.w[0] = sw_lock_operation(p, lock, name, line);
        return ok;
    }
    if (strcmp(name, "lock") && strcmp(name, "unlock"))
        sw_die(line, "unsupported NSLock method '%s'", name);
    sw_lock_operation(p, lock, name, line);
    return sw_void_value();
}

static uint16_t sw_compare(uint8_t cc, uint16_t a, uint16_t b) {
    return sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, cc, a, b, WIRE_NONE, 0);
}

/* Parse a signed integer directly from Swift's counted character storage.
 * Accumulate negative values so Int.min never needs a positive magnitude. */
static SwVal sw_parse_integer_width(SwiftParser *p, SwVal text, int radix, int json, int uns, int line) {
    unsigned index = sw_new_slot(p->core), value = sw_new_slot(p->core);
    unsigned valid = sw_new_slot(p->core), negative = sw_new_slot(p->core);
    uint32_t loop = cf_new_label(line), done = cf_new_label(line);
    uint32_t success = cf_new_label(line);
    sw_write_slot(valid, sw_const(0));
    sw_write_slot(value, sw_const(0));
    sw_node(OP_BRZ, 0, 0, text.w[1], WIRE_NONE, WIRE_NONE, done);
    uint16_t first = sw_node(OP_MEM_LD, FLAG_PURE, sw_mem_aux_i64(), text.w[0],
                             WIRE_NONE, WIRE_NONE, 0);
    uint16_t minus = sw_compare(CC_EQ, first, sw_const('-'));
    uint16_t plus = sw_compare(CC_EQ, first, sw_const('+'));
    uint16_t sign = sw_node(OP_OR, FLAG_PURE | FLAG_BOOL, 0, minus, plus, WIRE_NONE, 0);
    if (uns) sw_node(OP_BRNZ, 0, 0, minus, WIRE_NONE, WIRE_NONE, done);
    if (json) sw_node(OP_BRNZ, 0, 0, plus, WIRE_NONE, WIRE_NONE, done);
    sw_write_slot(negative, minus);
    sw_write_slot(index, sign);
    sw_node(OP_BRNZ, 0, 0, sw_compare(CC_EQ, sign, text.w[1]), WIRE_NONE, WIRE_NONE, done);

    if (json) {
        uint16_t addr = sw_array_elem_addr(p, text.w[0], sign, line);
        uint16_t lead = sw_node(OP_MEM_LD, FLAG_PURE, sw_mem_aux_i64(), addr, WIRE_NONE, WIRE_NONE, 0);
        uint16_t end = sw_node(OP_ADD, FLAG_PURE, 0, sign, sw_const(1), WIRE_NONE, 0);
        uint16_t invalid = sw_node(OP_AND, FLAG_PURE | FLAG_BOOL, 0,
            sw_compare(CC_EQ, lead, sw_const('0')), sw_compare(CC_GT, text.w[1], end), WIRE_NONE, 0);
        sw_node(OP_BRNZ, 0, 0, invalid, WIRE_NONE, WIRE_NONE, done);
    }
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, loop);
    uint16_t i = sw_read_slot(index);
    uint16_t addr = sw_array_elem_addr(p, text.w[0], i, line);
    uint16_t ch = sw_node(OP_MEM_LD, FLAG_PURE, sw_mem_aux_i64(), addr, WIRE_NONE, WIRE_NONE, 0);
    uint16_t digit = sw_node(OP_SUB, FLAG_PURE, 0, ch, sw_const('0'), WIRE_NONE, 0);
    if (radix > 10) {
        uint16_t lower = sw_node(OP_OR, FLAG_PURE, 0, ch, sw_const(32), WIRE_NONE, 0);
        uint16_t letter = sw_node(OP_SUB, FLAG_PURE, 0, lower, sw_const('a'), WIRE_NONE, 0);
        uint16_t alpha = sw_compare(CC_LO, letter, sw_const(26));
        letter = sw_node(OP_ADD, FLAG_PURE, 0, letter, sw_const(10), WIRE_NONE, 0);
        digit = sw_node(OP_MUX, FLAG_PURE, 0, letter, digit, alpha, 0);
        uint16_t numeric = sw_compare(CC_LO, digit, sw_const(10));
        uint16_t valid_char = sw_node(OP_OR, FLAG_PURE, 0, numeric, alpha, WIRE_NONE, 0);
        sw_node(OP_BRZ, 0, 0, valid_char, WIRE_NONE, WIRE_NONE, done);
    }
    sw_node(OP_BRZ, 0, 0, sw_compare(CC_LO, digit, sw_const(radix)), WIRE_NONE, WIRE_NONE, done);
    uint16_t acc = sw_read_slot(value);
    uint16_t neg = sw_read_slot(negative);
    uint16_t limit = uns ? sw_const(UINT64_MAX / radix) : sw_node(OP_MUX, FLAG_PURE, 0, sw_const(INT64_MIN / radix),
                            sw_const(-INT64_MAX / radix), neg, 0);
    uint16_t magnitude = uns ? sw_node(OP_SUB, FLAG_PURE, 0, sw_const(0), acc, WIRE_NONE, 0) : acc;
    sw_node(OP_BRNZ, 0, 0, sw_compare(uns ? CC_HI : CC_LT, magnitude, limit), WIRE_NONE, WIRE_NONE, done);
    uint16_t last = uns ? sw_const(UINT64_MAX % radix) : sw_node(OP_MUX, FLAG_PURE, 0, sw_const(-(INT64_MIN % radix)),
                           sw_const(INT64_MAX % radix), neg, 0);
    uint16_t overflow = sw_node(OP_AND, FLAG_PURE | FLAG_BOOL, 0,
        sw_compare(CC_EQ, magnitude, limit), sw_compare(CC_GT, digit, last), WIRE_NONE, 0);
    sw_node(OP_BRNZ, 0, 0, overflow, WIRE_NONE, WIRE_NONE, done);
    uint16_t scaled = sw_node(OP_MUL, FLAG_PURE, 0, acc, sw_const(radix), WIRE_NONE, 0);
    sw_write_slot(value, sw_node(OP_SUB, FLAG_PURE, 0, scaled, digit, WIRE_NONE, 0));
    uint16_t next = sw_node(OP_ADD, FLAG_PURE, 0, i, sw_const(1), WIRE_NONE, 0);
    sw_write_slot(index, next);
    sw_node(OP_BRNZ, 0, 0, sw_compare(CC_LT, next, text.w[1]), WIRE_NONE, WIRE_NONE, loop);
    sw_node(OP_BRNZ, 0, 0, sw_read_slot(negative), WIRE_NONE, WIRE_NONE, success);
    sw_write_slot(value, sw_node(OP_SUB, FLAG_PURE, 0, sw_const(0), sw_read_slot(value), WIRE_NONE, 0));
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, success);
    sw_write_slot(valid, sw_const(1));
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
    SwVal result = {.type = sw_type_intern(p, SW_T_OPTIONAL, 0, SW_TYPE_INT), .n = 2};
    result.w[0] = sw_read_slot(valid);
    result.w[1] = sw_read_slot(value);
    return result;
}

static SwVal sw_parse_integer(SwiftParser *p, SwVal text, int radix, int json, int line) {
    return sw_parse_integer_width(p, text, radix, json, 0, line);
}

static int sw_integer_radix(SwiftParser *p, SwVal text, int line) {
    int radix = 10;
    if (sw_accept_sym(p, ",")) {
        sw_expect_word(p, "radix");
        sw_expect_sym(p, ":");
        if (p->lex.t.kind != SW_INT || p->lex.t.value < 2 || p->lex.t.value > 36)
            sw_die(line, "expected literal radix between 2 and 36");
        radix = (int)p->lex.t.value;
        sw_next(&p->lex);
        if (!sw_is_string(p, text.type) && (text.type < 0 || p->types[text.type].kind != SW_T_SUBSTRING))
            sw_die(line, "integer parsing expects String or Substring");
    }
    return radix;
}

static SwVal sw_int_initializer(SwiftParser *p, SwVal text, int exact, int radix, int line) {
    int optional = exact ? sw_type_intern(p, SW_T_OPTIONAL, 0, SW_TYPE_INT) : -1;
    if (exact && text.type >= 0 && (text.type == SW_TYPE_INT || p->types[text.type].kind == SW_T_INT64 ||
        p->types[text.type].kind == SW_T_C_CHAR || p->types[text.type].kind == SW_T_INT32 || p->types[text.type].kind == SW_T_UINT16 || p->types[text.type].kind == SW_T_UINT32 ||
        p->types[text.type].kind == SW_T_UINT8 || p->types[text.type].kind == SW_T_UINT64)) {
        uint16_t fits = p->types[text.type].kind == SW_T_UINT64 ?
            sw_compare(CC_LO, text.w[0], sw_const(INT64_MIN)) : sw_const(1);
        return (SwVal){.type = optional, .n = 2, .w = {fits, text.w[0]}};
    }
    if (text.type == SW_TYPE_INT) return text;
    if (text.type >= 0 && (p->types[text.type].kind == SW_T_INT64 || p->types[text.type].kind == SW_T_C_CHAR || p->types[text.type].kind == SW_T_INT32 || p->types[text.type].kind == SW_T_UINT16 || p->types[text.type].kind == SW_T_UINT32 || p->types[text.type].kind == SW_T_UINT8))
        return (SwVal){.type = SW_TYPE_INT, .n = 1, .w = {text.w[0]}};
    if (text.type == SW_TYPE_DOUBLE || text.type == SW_TYPE_FLOAT) {
        /* Binary64 magnitude is monotone. Accept -2^63 but reject +2^63,
         * infinities and all NaN payloads before the native conversion. */
        uint16_t bits = text.w[0];
        uint16_t magnitude = sw_node(OP_AND, FLAG_PURE, 0, bits, sw_const(INT64_MAX), WIRE_NONE, 0);
        uint16_t below = sw_compare(CC_LO, magnitude, sw_const(INT64_C(0x43e0000000000000)));
        uint16_t minimum = sw_compare(CC_EQ, bits, sw_const((int64_t)UINT64_C(0xc3e0000000000000)));
        uint16_t valid = sw_node(OP_OR, FLAG_PURE | FLAG_BOOL, 0, below, minimum, WIRE_NONE, 0);
        if (exact) {
            uint16_t safe = sw_node(OP_MUX, FLAG_PURE, 0, bits, sw_const(0), valid, 0);
            uint16_t fp = sw_double_bits(p, safe, 1);
            uint16_t integer = sw_node(OP_FTOI, FLAG_PURE, 0, fp, WIRE_NONE, WIRE_NONE, 0);
            uint16_t back = sw_node(OP_ITOF, FLAG_PURE | FLAG_FLOAT, 0, integer, WIRE_NONE, WIRE_NONE, 0);
            uint16_t same = sw_node(OP_FCMP, FLAG_PURE | FLAG_BOOL, CC_EQ, fp, back, WIRE_NONE, 0);
            valid = sw_node(OP_AND, FLAG_PURE | FLAG_BOOL, 0, valid, same, WIRE_NONE, 0);
            return (SwVal){.type = optional, .n = 2, .w = {valid, integer}};
        }
        uint32_t ok = cf_new_label(line);
        sw_node(OP_BRNZ, 0, 0, valid, WIRE_NONE, WIRE_NONE, ok);
        sw_node(OP_BREAKPOINT, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, 0);
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, ok);
        uint16_t fp = sw_double_bits(p, bits, 1);
        uint16_t result = sw_node(OP_FTOI, FLAG_PURE, 0, fp, WIRE_NONE, WIRE_NONE, 0);
        return (SwVal){.type = SW_TYPE_INT, .n = 1, .w = {result}};
    }
    if (exact) sw_die(line, "Int(exactly:) expects a numeric value");
    if (!sw_is_string(p, text.type) && (text.type < 0 || p->types[text.type].kind != SW_T_SUBSTRING))
        sw_die(line, "Int expects a String or Int");
    return sw_parse_integer(p, text, radix, 0, line);
}

static SwVal sw_decimal_int(SwiftParser *p, int line) {
    sw_expect_sym(p, "(");
    SwLexer look = p->lex;
    int exact = look.t.kind == SW_ID && !strcmp(look.t.text, "exactly");
    if (exact) {
        sw_next(&look);
        exact = look.t.kind == SW_SYM && !strcmp(look.t.text, ":");
    }
    if (exact) {
        sw_next(&p->lex);
        sw_expect_sym(p, ":");
    }
    SwVal text = sw_expr(p, 1);
    int radix = exact ? 10 : sw_integer_radix(p, text, line);
    sw_expect_sym(p, ")");
    return sw_int_initializer(p, text, exact, radix, line);
}

#include "swift_decode.inc"

static SwVal sw_json_decode(SwiftParser *p, SwVal receiver, int line) {
    sw_expect_sym(p, "(");
    SwVar *local = p->lex.t.kind == SW_ID ? sw_find_var(p, p->lex.t.text) : NULL;
    int type;
    if (local && local->type >= 0 && p->types[local->type].kind == SW_T_METATYPE) {
        type = p->types[local->type].inner;
        sw_next(&p->lex);
    } else {
        type = sw_parse_type(p);
        sw_expect_sym(p, ".");
        if (p->lex.t.kind != SW_ID || strcmp(p->lex.t.text, "self")) sw_die(line, "expected .self");
        sw_next(&p->lex);
    }
    SwInitializer *init = NULL;
    if (sw_is_struct(p, type)) {
        SwStruct *sd = &p->structs[p->types[type].ref];
        init = sw_decoder_initializer(p, sd->initializers);
        if (!sd->decodable) sw_die(line, "expected a Decodable struct");
    }
    SwVal data = receiver;
    if (p->types[receiver.type].kind == SW_T_JSON_DECODER) {
        sw_expect_sym(p, ",");
        if (p->lex.t.kind != SW_ID || strcmp(p->lex.t.text, "from")) sw_die(line, "expected from:");
        sw_next(&p->lex);
        sw_expect_sym(p, ":");
        data = sw_expr(p, 1);
        if (data.type < 0 || p->types[data.type].kind != SW_T_DATA) sw_die(line, "expected Data");
    }
    sw_expect_sym(p, ")");
    if (cf_target_darwin() && !(g_cf.cli_flags & CLI_VERILOG)) {
        if (p->types[receiver.type].kind == SW_T_SINGLE_DECODING)
            return json_checked_read(p, receiver.w[0], type, line);
        if (type != SW_TYPE_INT && type != SW_TYPE_BOOL) {
            int saved = p->json_date_reader, config = p->json_config;
            if (p->json_user_info) p->json_config = receiver.w[0] + 1;
            if (p->json_custom_dates)
                p->json_date_reader = 1 + sw_node(OP_MEM_LD, 0, MEM_I64, receiver.w[0], WIRE_NONE, WIRE_NONE, 0);
            SwVal result = json_checked_read(p, json_parse_data(p, data, line), type, line);
            p->json_date_reader = saved;
            p->json_config = config;
            return result;
        }
    }
    if (init) {
        if (!init->throwing) sw_die(line, "custom JSON decoding requires a throwing initializer");
        int result = sw_type_intern(p, SW_T_EFFECT_RESULT, SW_THROWS, type);
        SwVal value = sw_call_flat(p, init->core, data.w, 2, result, NULL, 0, line);
        return sw_effect_result(p, value, p->try_mode, line);
    }
    if (type != SW_TYPE_INT && type != SW_TYPE_BOOL)
        return json_checked_read(p, json_parse_data(p, data, line), type, line);
    data.type = sw_type_intern(p, SW_T_DATA, 0, 0);
    SwVal text = sw_trim_view(p, data, 1, 1, 1, line);
    SwVal result = {.n = 2};
    if (type == SW_TYPE_INT) result = sw_parse_integer(p, text, 10, 1, line);
    else {
        SwVal yes = sw_string_compare(p, text, sw_string_value(p, "true", 4, line), "==", line);
        SwVal no = sw_string_compare(p, text, sw_string_value(p, "false", 5, line), "==", line);
        result.w[0] = sw_node(OP_OR, FLAG_PURE | FLAG_BOOL, 0, yes.w[0], no.w[0], WIRE_NONE, 0);
        result.w[1] = yes.w[0];
    }
    result.type = sw_type_intern(p, SW_T_EFFECT_RESULT, SW_THROWS, type);
    return sw_effect_result(p, result, p->try_mode, line);
}

SwVal sw_error_text(SwiftParser *p, SwVal v, int localized, int line) {
    uint16_t record = sw_error_status(p, v, line);
    SwVal text = sw_string_value(p, "The operation could not be completed.", 37, line);
    unsigned slots[2] = {sw_new_slot(p->core), sw_new_slot(p->core)};
    for (int j = 0; j < 2; j++) sw_write_slot(slots[j], text.w[j]);
    uint32_t done = cf_new_label(line);
    uint16_t tagged = sw_compare(CC_HI, record, sw_const(SW_CANCELLED));
    sw_node(OP_BRZ, 0, 0, tagged, WIRE_NONE, WIRE_NONE, done);
    for (int j = 0; j < 2; j++)
        sw_write_slot(slots[j], sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), record, WIRE_NONE, WIRE_NONE, j * 8));
    /* Stored CustomStringConvertible descriptions live in the typed payload.
     * Preserve localizedDescription independently of interpolation. */
    if (!localized) for (int i = 0; i < p->struct_count; i++) {
        SwStruct *sd = &p->structs[i];
        if (!sd->description_field || sw_managed_type(p, sd->type_id)) continue;
        uint32_t next = cf_new_label(line);
        sw_error_match(p, record, sd->type_id, next);
        int offset = 3 + sd->field_off[sd->description_field - 1];
        for (int j = 0; j < 2; j++)
            sw_write_slot(slots[j], sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), record, WIRE_NONE, WIRE_NONE, (offset + j) * 8));
        sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, next);
    }
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
    return (SwVal){.type = SW_TYPE_STRING, .n = 2, .w = {sw_read_slot(slots[0]), sw_read_slot(slots[1])}};
}

SwVal sw_dispatch_uptime(SwiftParser *p, int line) {
    uint16_t clock_id = sw_const(8); /* Darwin CLOCK_UPTIME_RAW */
    CType type = {.base = TY_I32};
    uint16_t ns = sw_extern_call(p, "clock_gettime_nsec_np", (CType){.base = TY_U64},
                                 &clock_id, 1, &type, line);
    return (SwVal){.type = sw_type_intern(p, SW_T_UINT64, 0, 0), .n = 1, .w = {ns}};
}

/* Darwin CLOCK_MONOTONIC includes time asleep, unlike CLOCK_UPTIME_RAW. */
SwVal sw_clock_now(SwiftParser *p, int line) {
    if (g_cf.cli_flags & CLI_VERILOG) sw_die(line, "ContinuousClock requires native macOS");
    uint16_t clock_id = sw_const(6); /* Darwin clockid_t CLOCK_MONOTONIC */
    CType type = {.base = TY_I32};
    SwVal instant = {.type = sw_type_intern(p, SW_T_INSTANT, 0, 0), .n = 1};
    instant.w[0] = sw_extern_call(p, "clock_gettime_nsec_np", (CType){.base = TY_U64},
                                  &clock_id, 1, &type, line);
    return instant;
}

int sw_duration_unit(SwiftParser *p, int line) {
    sw_expect_sym(p, ".");
    SwToken unit = p->lex.t;
    int factor = !strcmp(unit.text, "seconds") ? 1000000000 :
                 !strcmp(unit.text, "milliseconds") ? 1000000 :
                 !strcmp(unit.text, "microseconds") ? 1000 :
                 !strcmp(unit.text, "nanoseconds") ? 1 : 0;
    if (unit.kind != SW_ID || !factor) sw_die(line, "expected a duration unit");
    sw_next(&p->lex);
    return factor;
}

static SwVal sw_duration(SwiftParser *p, int line) {
    int factor = sw_duration_unit(p, line);
    sw_expect_sym(p, "(");
    SwVal value = sw_expr(p, 1);
    sw_expect_sym(p, ")");
    SwVal scale = {.type = SW_TYPE_INT, .n = 1, .w = {sw_const(factor)}};
    SwVal out = {.type = sw_type_intern(p, SW_T_DURATION, 0, 0), .n = 1};
    if (value.type == SW_TYPE_DOUBLE) {
        scale = sw_float_convert(p, scale, SW_TYPE_DOUBLE, line);
        SwVal nanos = sw_binary(p, value, "*", scale, line);
        out.w[0] = sw_int_initializer(p, nanos, 0, 10, line).w[0];
    } else {
        value = sw_convert(p, value, SW_TYPE_INT, line);
        out.w[0] = sw_node(OP_MUL, FLAG_PURE, 0, value.w[0], scale.w[0], WIRE_NONE, 0);
    }
    return out;
}

SwVal sw_static_value(SwiftParser *p, SwStaticLet *item, int line) {
    if (item->main_actor && !p->in_top_level && !p->in_main_actor)
        sw_die(line, "access to '%s' requires main actor isolation", item->name);
    if (item->task_local) return sw_task_value(p, item, 0, line);
    if (item->mutable_storage && !item->init_core) {
        SwVal value = {.type = item->type, .n = sw_type_nvals(p, item->type), .lv_mem = !item->private_set || p->static_owner == item->owner,
                       .lv_base = sw_glob_addr(item->offset)};
        for (int i = 0; i < value.n; i++)
            value.w[i] = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), value.lv_base, WIRE_NONE, WIRE_NONE, i * 8);
        return value;
    }
    if (item->stored_closure) {
        uint16_t address = sw_node(OP_CORE_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, item->init_core);
        return (SwVal){.type = item->type, .n = 1, .w = {address}};
    }
    if (item->init_core) return sw_static_init_value(p, item, line);
    if (item->literal.kind == SW_STATIC_STRINGS)
        return sw_string_array_constant(p, item->type, &item->literal, line);
    if (item->type == SW_TYPE_STRING)
        return sw_literal_value(p, &item->literal, line);
    return (SwVal){.type = item->type, .n = 1, .w = {sw_const(item->literal.value)}};
}

SwVal sw_option_value(SwiftParser *p, int type, uint16_t bits, int line) {
    SwStruct *sd = &p->structs[p->types[type].ref];
    if (!sd->raw_init && sd->option_set && sd->nfields == 1 && !sd->initializers)
        return (SwVal){.type = type, .n = 1, .w = {bits}};
    if (!sd->raw_init) sw_die(line, "missing OptionSet raw initializer");
    return sw_call_flat(p, sd->raw_init->core, &bits, 1, type, NULL, 0, line);
}

/* Resolve leading dots against the expected option type, not every enum
 * in the module. Each member is evaluated once, in source order. */
static SwVal sw_option_element(SwiftParser *p, int type, int line) {
    if (!sw_accept_sym(p, ".")) return sw_convert(p, sw_expr(p, 1), type, line);
    SwStaticLet *item = sw_static_let(p, type, p->lex.t.text);
    if (p->lex.t.kind != SW_ID || !item || item->type != type)
        sw_die(line, "unknown option '.%s'", p->lex.t.text);
    sw_next(&p->lex);
    return sw_static_value(p, item, line);
}

static SwVal sw_expr_expected(SwiftParser *p, int minprec, int expected);

/* A postfix transform can change the element type. Its receiver must
 * be inferred independently of the final result's contextual array type. */
static SwVal sw_expr_tail(SwiftParser *p, SwVal left, int minprec, int expected, int nest_line);

static SwVal sw_contextual_literal(SwiftParser *p, int type, int prec) {
    int line = p->lex.t.line;
    sw_nest_enter(p, line);
    SwVal literal = sw_array_literal(p, type);
    SwVal value = sw_expr_tail(p, literal, prec, type, line);
    sw_nest_leave(p);
    return value;
}

static SwLexer sw_after_delimiters(SwLexer look, const char *open, const char *close) {
    int depth = 1;
    while (depth) {
        sw_next(&look);
        if (look.t.kind == SW_EOF) return look;
        if (look.t.kind != SW_SYM) continue;
        if (!strcmp(look.t.text, open)) depth++;
        if (!strcmp(look.t.text, close)) depth--;
    }
    sw_next(&look);
    return look;
}

/* Keep the initializer's lexical scope, but evaluate the factory only
 * on the first executed read. Each activation owns its own ready bit. */
void sw_lazy_local(SwiftParser *p, int line) {
    sw_next(&p->lex);
    sw_expect_word(p, "var");
    SwToken name = p->lex.t;
    if (name.kind != SW_ID) sw_die(line, "expected lazy variable name");
    sw_next(&p->lex);
    int type = sw_accept_sym(p, ":") ? sw_parse_type(p) : SW_TYPE_INVALID;
    sw_expect_sym(p, "=");
    if (p->lazy_count == SW_MAX_FUNCS || p->var_count == SW_MAX_VARS) sw_die(line, "too many lazy locals");
    int site = p->lazy_count++;
    p->lazy[site].body = (SwSave){p->lex.pos, p->lex.line, p->lex.t};
    p->lazy[site].core = p->core;
    p->lazy[site].scope = p->var_count;
    do {
        if (p->lex.t.kind != SW_ID) sw_die(line, "expected lazy initializer function");
        sw_next(&p->lex);
    } while (sw_accept_sym(p, "."));
    if (strcmp(p->lex.t.text, "(")) sw_die(line, "lazy local requires a factory call");
    p->lex = sw_after_delimiters(p->lex, "(", ")");
    if (p->lex.t.line == line && p->lex.t.kind != SW_EOF &&
        strcmp(p->lex.t.text, ";") && strcmp(p->lex.t.text, "}"))
        sw_die(line, "unsupported lazy initializer expression");
    (void)sw_accept_sym(p, ";");
    SwVar *v = &p->vars[p->var_count++];
    memset(v, 0, sizeof(*v));
    strcpy(v->name, name.text);
    v->type = type;
    v->is_var = 1;
    v->lazy_site = site + 1;
    v->lazy_ready = sw_new_slot(p->core);
    sw_write_slot(v->lazy_ready, sw_const(0));
}

/* Byte arrays use one word per element. Reserve a separate bounded pool
 * only for programs that construct or refill these larger buffers. */
static uint16_t sw_byte_storage(SwiftParser *p, uint16_t count, int line) {
    enum { capacity = 128 * 1024 };
    int actor = !!p->in_actor_method;
    if (!p->byte_arena[actor]) {
        const char *name = actor ? "__cf_swift_actor_bytes" : "__cf_swift_bytes";
        p->byte_arena[actor] = 1 + sw_global_alloc(p, name, 8 + capacity * 8, 8, (CType){.base = TY_I64});
    }
    sw_index_check(sw_compare(CC_LS, count, sw_const(capacity)), line);
    uint16_t bytes = sw_node(OP_MUL, FLAG_PURE, 0, count, sw_const(8), WIRE_NONE, 0);
    uint16_t args[] = {sw_glob_addr(p->byte_arena[actor] - 1), bytes, sw_const(capacity * 8)};
    return sw_cap_call_checked(p, CF_RT_CAP_POOL8_ALLOC, args, 3, line);
}

static SwVal sw_stream_error(SwiftParser *p, SwVal stream, int line) {
    int type = sw_protocol_requirement(p, "Error", line)->type_id;
    uint16_t error = sw_objc_send(p, NULL, "streamError", stream.w[0], NULL, 0);
    uint16_t present = sw_compare(CC_NE, error, sw_const(0));
    unsigned slot = sw_new_slot(p->core);
    sw_write_slot(slot, sw_const(0));
    uint32_t done = cf_new_label(line);
    sw_node(OP_BRZ, 0, 0, present, WIRE_NONE, WIRE_NONE, done);
    SwVal text = sw_foundation_text(p, sw_objc_send(p, NULL, "localizedDescription", error, NULL, 0), line);
    SwVal domain = sw_foundation_text(p, sw_objc_send(p, NULL, "domain", error, NULL, 0), line);
    SwVal value = {.type = sw_type_intern(p, SW_T_NS_ERROR, 0, 0), .n = 5,
                   .w = {sw_objc_send(p, NULL, "code", error, NULL, 0), text.w[0], text.w[1], domain.w[0], domain.w[1]}};
    sw_write_slot(slot, sw_error_status(p, value, line));
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
    return (SwVal){.type = sw_type_intern(p, SW_T_OPTIONAL, 0, type), .n = 3,
                   .w = {present, sw_const(0), sw_read_slot(slot)}};
}

static SwVal sw_input_read(SwiftParser *p, SwVal stream, int line) {
    sw_expect_sym(p, "(");
    sw_expect_sym(p, "&");
    if (p->lex.t.kind != SW_ID) sw_die(line, "expected mutable UInt8 buffer");
    SwVar *var = sw_var(p, p->lex.t.text, line);
    sw_next(&p->lex);
    SwVal buffer = sw_read_var(p, var);
    if (!sw_mutable_receiver(p, buffer) || buffer.type < 0 || p->types[buffer.type].kind != SW_T_VALUE_ARRAY ||
        p->types[p->types[buffer.type].inner].kind != SW_T_UINT8)
        sw_die(line, "InputStream.read requires a mutable UInt8 array");
    sw_expect_sym(p, ",");
    sw_foundation_label(p, "maxLength");
    uint16_t limit = sw_int_wire(p, sw_expr(p, 1), "maxLength", line);
    sw_expect_sym(p, ")");
    sw_index_check(sw_compare(CC_LS, limit, buffer.w[1]), line);
    uint16_t size = sw_node(OP_MUX, FLAG_PURE, 0, limit, sw_const(1), limit, 0);
    uint16_t bytes = sw_call_import(p, cf_objc_extern("malloc", '*', "Q"), &size, 1);
    sw_require_objc(bytes, line);
    uint16_t args[] = {bytes, limit};
    uint16_t count = sw_objc_send(p, NULL, "read:maxLength:", stream.w[0], args, 2);
    uint32_t done = cf_new_label(line);
    sw_node(OP_BRZ, 0, 0, sw_compare(CC_GT, count, sw_const(0)), WIRE_NONE, WIRE_NONE, done);
    sw_index_check(sw_compare(CC_LS, count, limit), line);
    /* Preserve snapshots and the unread tail on a short read. */
    uint16_t copy = sw_byte_storage(p, buffer.w[1], line);
    sw_unpack_bytes(p, copy, bytes, count, line);
    uint16_t tail = sw_node(OP_SUB, FLAG_PURE, 0, buffer.w[1], count, WIRE_NONE, 0);
    sw_array_copy_dynamic(p, sw_array_elem_addr(p, copy, count, line),
                          sw_array_elem_addr(p, buffer.w[0], count, line), tail, line);
    sw_lv_store_wires(p, buffer, (SwVal){.type = buffer.type, .n = 2, .w = {copy, buffer.w[1]}}, line);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
    sw_call_import(p, cf_objc_extern("free", 'v', "*"), &bytes, 1);
    return (SwVal){.type = SW_TYPE_INT, .n = 1, .w = {count}};
}

static SwVal sw_repeated_array(SwiftParser *p, int type, int line) {
    if (p->types[type].kind != SW_T_VALUE_ARRAY || !sw_fixed_integer(p, p->types[type].inner))
        sw_die(line, "repeated array constructor requires fixed-width integer elements");
    sw_foundation_label(p, "repeating");
    SwVal element = sw_convert(p, sw_expr(p, 1), p->types[type].inner, line);
    sw_expect_sym(p, ",");
    sw_foundation_label(p, "count");
    uint16_t count = sw_int_wire(p, sw_expr(p, 1), "array count", line);
    sw_expect_sym(p, ")");
    uint16_t base = sw_byte_storage(p, count, line);
    uint16_t fill[] = {base, count, element.w[0]};
    sw_cap_call(p, CF_RT_CAP_BLOCK_FILL8, fill, 3, line);
    return (SwVal){.type = type, .n = 2, .w = {base, count}};
}

static int sw_collection_constructor(SwLexer look) {
    look = sw_after_delimiters(look, "[", "]");
    if (look.t.kind != SW_SYM || strcmp(look.t.text, "(")) return 0;
    sw_next(&look);
    return (look.t.kind == SW_SYM && !strcmp(look.t.text, ")")) ||
           (look.t.kind == SW_ID && !strcmp(look.t.text, "repeating"));
}

/* In [.a, .b].contains(x), x supplies the missing element type.
 * Inspect names only so the argument still evaluates after the literal. */
static int sw_membership_context(SwiftParser *p) {
    SwLexer look = p->lex;
    sw_next(&look);
    if (look.t.kind != SW_SYM || strcmp(look.t.text, ".")) return -1;
    look = sw_after_delimiters(p->lex, "[", "]");
    if (look.t.kind != SW_SYM || strcmp(look.t.text, ".")) return -1;
    sw_next(&look);
    if (look.t.kind != SW_ID || strcmp(look.t.text, "contains")) return -1;
    sw_next(&look);
    if (look.t.kind != SW_SYM || strcmp(look.t.text, "(")) return -1;
    sw_next(&look);
    if (look.t.kind != SW_ID) return -1;
    SwVar *var = sw_find_var(p, look.t.text);
    int type = var ? var->type : -1;
    if (!var) {
        SwVar *self = sw_find_var(p, "self");
        if (!self || !sw_is_struct(p, self->type)) return -1;
        SwStruct *sd = &p->structs[p->types[self->type].ref];
        int fi = sw_struct_field_index(sd, look.t.text);
        if (fi < 0) return -1;
        type = sd->fields[fi].type;
    }
    sw_next(&look);
    if (look.t.kind != SW_SYM || strcmp(look.t.text, ")")) return -1;
    return sw_is_enum(p, type) || sw_is_struct(p, type) ? sw_array_type(p, type, look.t.line) : -1;
}

static int sw_transformed_literal(SwLexer look) {
    look = sw_after_delimiters(look, "[", "]");
    if (look.t.kind != SW_SYM || strcmp(look.t.text, ".")) return 0;
    sw_next(&look);
    return look.t.kind == SW_ID && (!strcmp(look.t.text, "compactMap") ||
           !strcmp(look.t.text, "map") || !strcmp(look.t.text, "flatMap"));
}

/* A parenthesized expression only introduces tuple elements when a
 * comma appears outside nested calls, closures and collection literals. */
static int sw_tuple_literal(SwLexer look) {
    int depth = 1;
    while (depth) {
        sw_next(&look);
        if (look.t.kind == SW_EOF) return 0;
        if (look.t.kind != SW_SYM) continue;
        const char *sym = look.t.text;
        if (depth == 1 && !strcmp(sym, ",")) return 1;
        if (!strcmp(sym, "(") || !strcmp(sym, "[") || !strcmp(sym, "{")) depth++;
        if (!strcmp(sym, ")") || !strcmp(sym, "]") || !strcmp(sym, "}")) depth--;
    }
    return 0;
}

SwVal sw_cocoa_error_code(SwiftParser *p, int line) {
    static const struct { const char *name; int value; } codes[] = {
        {"fileNoSuchFile", 4}, {"fileReadNoPermission", 257}, {"fileReadNoSuchFile", 260},
        {"fileWriteUnknown", 512}, {"fileWriteNoPermission", 513},
        {"fileWriteInvalidFileName", 514}, {"fileWriteFileExists", 516}
    };
    sw_expect_sym(p, ".");
    for (unsigned i = 0; i < sizeof(codes) / sizeof(codes[0]); i++) {
        if (p->lex.t.kind != SW_ID || strcmp(p->lex.t.text, codes[i].name)) continue;
        sw_next(&p->lex);
        return (SwVal){.type = sw_type_intern(p, SW_T_COCOA_CODE, 0, 0), .n = 1, .w = {sw_const(codes[i].value)}};
    }
    sw_die(line, "unknown CocoaError code '%s'", p->lex.t.text);
}

int sw_float_property(const SwVal *v, const char *field, SwVal *out) {
    if ((v->type == SW_TYPE_DOUBLE || v->type == SW_TYPE_FLOAT) &&
        (!strcmp(field, "isFinite") || !strcmp(field, "isInfinite") || !strcmp(field, "isNaN"))) {
        /* Float is transported as an exactly widened Double. Clearing the
         * sign orders finite magnitudes below infinity and NaNs above it. */
        uint16_t magnitude = sw_node(OP_AND, FLAG_PURE, 0, v->w[0], sw_const(INT64_MAX), WIRE_NONE, 0);
        int cc = !strcmp(field, "isFinite") ? CC_LT : !strcmp(field, "isNaN") ? CC_GT : CC_EQ;
        uint16_t bit = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, cc, magnitude,
                               sw_const(INT64_C(0x7ff0000000000000)), WIRE_NONE, 0);
        *out = (SwVal){.type = SW_TYPE_BOOL, .n = 1, .w = {bit}};
        return 1;
    }
    return 0;
}

static SwVal sw_float_constant(SwiftParser *p, int type, int line) {
    sw_expect_sym(p, ".");
    int64_t bits = INT64_C(0x7ff0000000000000);
    if (!strcmp(p->lex.t.text, "nan")) bits |= INT64_C(0x0008000000000000);
    else if (strcmp(p->lex.t.text, "infinity"))
        sw_die(line, "unknown floating point constant '%s'", p->lex.t.text);
    sw_next(&p->lex);
    return (SwVal){.type = type, .n = 1, .w = {sw_const(bits)}};
}

static SwVal sw_string_key(SwiftParser *p, int line, SwTKind kind) {
    typedef struct { const char *name, *raw; } Key;
    static const Key pasteboard[] = {
        {"fileURL", "public.file-url"}, {"URL", "public.url"}, {"string", "public.utf8-plain-text"},
        {"png", "public.png"}, {"tiff", "public.tiff"}, {"pdf", "com.adobe.pdf"}
    };
    static const Key attributes[] = {
        {"font", "NSFont"}, {"foregroundColor", "NSColor"}, {"backgroundColor", "NSBackgroundColor"},
        {"underlineStyle", "NSUnderline"}, {"underlineColor", "NSUnderlineColor"},
        {"strikethroughStyle", "NSStrikethrough"}, {"strikethroughColor", "NSStrikethroughColor"},
        {"link", "NSLink"}, {"kern", "NSKern"}, {"paragraphStyle", "NSParagraphStyle"},
        {"writingDirection", "NSWritingDirection"}, {"ligature", "NSLigature"}
    };
    SwVal value;
    if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, ".")) {
        SwLexer look = p->lex;
        sw_next(&look);
        if (look.t.kind == SW_ID && !strcmp(look.t.text, "init")) {
            p->lex = look;
            sw_next(&p->lex);
        } else if (look.t.kind == SW_ID) {
            SwStaticLet *item = sw_static_let(p, sw_type_intern(p, kind, 0, 0), look.t.text);
            if (item) {
                p->lex = look;
                sw_next(&p->lex);
                return sw_static_value(p, item, line);
            }
        }
    }
    if (sw_accept_sym(p, "(")) {
        if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "rawValue")) sw_foundation_label(p, "rawValue");
        value = sw_convert(p, sw_expr(p, 1), SW_TYPE_STRING, line);
        sw_expect_sym(p, ")");
    } else {
        sw_expect_sym(p, ".");
        const char *raw = NULL;
        int paste = kind == SW_T_PASTEBOARD_TYPE;
        const Key *keys = paste ? pasteboard : attributes;
        size_t count = (paste ? sizeof(pasteboard) : sizeof(attributes)) / sizeof(Key);
        for (size_t i = 0; i < count; i++)
            if (!strcmp(p->lex.t.text, keys[i].name)) raw = keys[i].raw;
        if (!raw || !p->imports_appkit || p->lex.t.kind != SW_ID)
            sw_die(line, "unknown %s '%s'", paste ? "NSPasteboard.PasteboardType" : "NSAttributedString.Key", p->lex.t.text);
        sw_next(&p->lex);
        value = sw_string_value(p, raw, (int)strlen(raw), line);
    }
    value.type = sw_type_intern(p, kind, 0, 0);
    return value;
}

static SwVal sw_geometry_zero(SwiftParser *p, int type) {
    sw_expect_sym(p, ".");
    sw_expect_word(p, "zero");
    SwVal value = {.type = type, .n = sw_type_nvals(p, type)};
    for (int i = 0; i < value.n; i++) value.w[i] = sw_const(0);
    return value;
}

SwVal sw_typed_expr(SwiftParser *p, int type) {
    if (type >= 0 && p->types[type].kind == SW_T_DATE && p->lex.t.kind == SW_SYM &&
        !strcmp(p->lex.t.text, ".")) return sw_date_init(p, p->lex.t.line);
    if (type >= 0 && p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, ".")) {
        int base = sw_is_optional(p, type) ? p->types[type].inner : type;
        if (sw_geometry_type(p, base)) {
            SwLexer member = p->lex;
            sw_next(&member);
            if (member.t.kind == SW_ID && !strcmp(member.t.text, "zero")) return sw_geometry_zero(p, base);
        }
        if (p->types[base].kind == SW_T_NS_PASTEBOARD) {
            sw_next(&p->lex);
            return sw_pasteboard(p, p->lex.t.line);
        }
        if (p->types[base].kind == SW_T_NS_CURSOR) return sw_cursor_factory(p, p->lex.t.line);
        if (p->types[base].kind == SW_T_NS_COLOR) return sw_color_constant(p, p->lex.t.line);
        if (p->types[base].kind == SW_T_ATTRIBUTE_KEY || p->types[base].kind == SW_T_PASTEBOARD_TYPE)
            return sw_string_key(p, p->lex.t.line, p->types[base].kind);
        if (p->types[base].kind == SW_T_COCOA_CODE) return sw_cocoa_error_code(p, p->lex.t.line);
        if (p->types[base].kind == SW_T_URL_ERROR_CODE) return sw_url_error_code(p, p->lex.t.line);
    }
    if (type >= 0 && p->types[type].kind == SW_T_DURATION && p->lex.t.kind == SW_SYM &&
        !strcmp(p->lex.t.text, ".")) return sw_duration(p, p->lex.t.line);
    if ((type == SW_TYPE_DOUBLE || type == SW_TYPE_FLOAT) &&
        p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, ".")) {
        int line = p->lex.t.line;
        SwVal value = sw_float_constant(p, type, line);
        return sw_expr_tail(p, value, 1, type, line);
    }
    if ((type == SW_TYPE_INT || sw_fixed_integer(p, type)) && p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, ".")) {
        SwLexer look = p->lex;
        sw_next(&look);
        if (!strcmp(look.t.text, "min") || !strcmp(look.t.text, "max")) {
            int64_t limit = sw_integer_bound(p, type, !strcmp(look.t.text, "max"));
            p->lex = look;
            sw_next(&p->lex);
            SwVal bound = {.type = type, .n = 1, .w = {sw_const(limit)}};
            return sw_expr_tail(p, bound, 1, type, look.t.line);
        }
    }
    int target = type;
    while (sw_is_optional(p, target)) target = p->types[target].inner;
    if (sw_is_struct(p, target) && p->structs[p->types[target].ref].is_tuple &&
        p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "(") && sw_tuple_literal(p->lex)) {
        int line = p->lex.t.line;
        sw_nest_enter(p, line);
        sw_next(&p->lex);
        SwStruct *tuple = &p->structs[p->types[target].ref];
        SwVal value = {.type = target, .n = tuple->total_nvals};
        char labels[SW_MAX_STRUCT_FIELDS][48];
        for (int i = 0; i < tuple->nfields; i++) {
            if (i) sw_expect_sym(p, ",");
            sw_tuple_label(p, labels, i);
            const char *name = tuple->fields[i].name;
            if (sw_is_id_start(labels[i][0]) && sw_is_id_start(name[0]) && strcmp(labels[i], name))
                sw_die(line, "tuple element type or label mismatch");
            int field = tuple->fields[i].type;
            SwVal part = sw_convert(p, sw_typed_expr(p, field), field, line);
            part = sw_copy_aggregate_field(p, part, field, line);
            if (part.n != sw_type_nvals(p, field)) sw_die(line, "tuple element has the wrong shape");
            for (int j = 0; j < part.n; j++) value.w[tuple->field_off[i] + j] = part.w[j];
        }
        sw_expect_sym(p, ")");
        value = sw_expr_tail(p, value, 1, type, line);
        sw_nest_leave(p);
        return value;
    }
    if (target >= 0 && p->types[target].kind == SW_T_CALLBACK &&
        p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "{"))
        return sw_closure_value(p, target, p->lex.t.line);
    if (target >= 0 && p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, ".")) {
        SwLexer look = p->lex;
        sw_next(&look);
        SwEnum *en = sw_is_enum(p, target) ? &p->enums[p->types[target].ref] : NULL;
        if (en) {
            if (target != type && (!strcmp(look.t.text, "none") || !strcmp(look.t.text, "some")))
                return sw_expr_expected(p, 1, type);
            if (look.t.kind != SW_ID) sw_die(look.t.line, "expected enum case");
            int ci = sw_find_enum_case(en, look.t.text);
            if (ci >= 0) {
                p->lex = look;
                sw_next(&p->lex);
                return sw_enum_value(p, en, ci, look.t.line);
            }
        }
        SwTKind kind = p->types[target].kind;
        if (look.t.kind == SW_ID &&
            ((kind == SW_T_FILE_MANAGER && !strcmp(look.t.text, "default")) ||
             (kind == SW_T_URL_SESSION && !strcmp(look.t.text, "shared")) ||
             (kind == SW_T_USER_DEFAULTS && !strcmp(look.t.text, "standard")))) {
            p->lex = look;
            sw_next(&p->lex);
            return (SwVal){.type = target, .n = 1, .w = {sw_system_singleton(p, kind, look.t.line)}};
        }
        if (sw_is_struct(p, target) && look.t.kind == SW_ID && !strcmp(look.t.text, "init")) {
            p->lex = look;
            sw_next(&p->lex);
            sw_nest_enter(p, look.t.line);
            SwVal value = sw_construct_struct(p, &p->structs[p->types[target].ref], look.t.line);
            sw_nest_leave(p);
            return value;
        }
        if (look.t.kind == SW_ID) {
            SwStaticLet *item = sw_static_let(p, target, look.t.text);
            if (item) {
                p->lex = look;
                sw_next(&p->lex);
                return sw_static_value(p, item, look.t.line);
            }
            char owner[48], qualified[SW_FUNCTION_NAME_SIZE];
            sw_type_display(p, target, owner, sizeof(owner));
            sw_static_name(qualified, sizeof(qualified), owner, &look.t);
            SwFunc *method = sw_func(p, qualified);
            if (method) {
                p->lex = look;
                sw_next(&p->lex);
                return sw_named_call(p, method, look.t.line);
            }
        }
        if (en) sw_die(look.t.line, "enum '%s' has no case '%s'", en->name, look.t.text);
    }
    if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "[") && sw_collection_constructor(p->lex))
        return sw_expr_expected(p, 1, type);
    if (type >= 0 && p->types[type].kind == SW_T_VALUE_ARRAY && p->lex.t.kind == SW_SYM &&
        !strcmp(p->lex.t.text, "[") && sw_transformed_literal(p->lex))
        return sw_expr_expected(p, 1, type);
    if (target >= 0 && (p->types[target].kind == SW_T_DICT || p->types[target].kind == SW_T_VALUE_ARRAY) &&
        (sw_is_enum(p, p->types[target].inner) || sw_is_protocol(p, p->types[target].inner) ||
         (p->types[target].kind == SW_T_DICT && p->types[p->types[target].ref].kind == SW_T_ATTRIBUTE_KEY)) &&
        p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "["))
        return sw_contextual_literal(p, target, 1);
    if (type >= 0 && p->types[type].kind == SW_T_VALUE_ARRAY &&
        (sw_is_optional(p, p->types[type].inner) || sw_fixed_integer(p, p->types[type].inner) ||
         p->types[p->types[type].inner].kind == SW_T_PASTEBOARD_TYPE ||
         p->types[type].inner == SW_TYPE_FLOAT || sw_is_struct(p, p->types[type].inner) ||
         p->types[p->types[type].inner].kind == SW_T_VALUE_ARRAY) &&
        p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "[")) return sw_contextual_literal(p, type, 1);
    if (target >= 0 && p->types[target].kind == SW_T_SET && p->lex.t.kind == SW_SYM &&
        !strcmp(p->lex.t.text, "[")) return sw_contextual_literal(p, target, 1);
    if (type >= 0 && p->types[type].kind == SW_T_ANY && p->lex.t.kind == SW_SYM &&
        !strcmp(p->lex.t.text, "[") && !sw_transformed_literal(p->lex))
        return sw_contextual_literal(p, type, 1);
    if (type >= 0 && sw_any_payload(p, type) && p->lex.t.kind == SW_SYM &&
        !strcmp(p->lex.t.text, "[") && (p->types[type].kind == SW_T_VALUE_ARRAY ||
                                        p->types[type].kind == SW_T_DICT))
        return sw_contextual_literal(p, type, 1);
    if (!sw_is_option_set(p, type)) return sw_expr_expected(p, 1, type);
    int line = p->lex.t.line;
    if (!sw_accept_sym(p, "[")) {
        if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, ".")) return sw_option_element(p, type, line);
        return sw_convert(p, sw_expr_expected(p, 1, type), type, line);
    }
    uint16_t bits = sw_const(0);
    while (!sw_accept_sym(p, "]")) {
        SwVal item = sw_option_element(p, type, line);
        bits = sw_node(OP_OR, FLAG_PURE, 0, bits, item.w[0], WIRE_NONE, 0);
        if (!sw_accept_sym(p, ",")) {
            sw_expect_sym(p, "]");
            break;
        }
    }
    return sw_option_value(p, type, bits, line);
}

static SwVal sw_generic_static_call(SwiftParser *p, SwStruct *sd, int i, int line) {
    SwFunc *m = &sd->methods[i];
    if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "(")) {
        SwLexer arguments = p->lex;
        sw_next(&arguments);
        int match = -1;
        for (int j = i; j < sd->nmethods; j++) {
            SwFunc *other = &sd->methods[j];
            if (other->is_generic || strcmp(other->name, m->name)) continue;
            if (!sw_call_matches(arguments, other->nparams, sd->method_labels[j], NULL, NULL)) continue;
            if (match >= 0) sw_die(line, "ambiguous static call '%s'", m->name + 1);
            match = j;
        }
        if (match < 0)
            for (int j = i; j < sd->nmethods; j++)
                if (sd->methods[j].is_generic && !strcmp(m->name, sd->methods[j].name)) {
                    match = j;
                    break;
                }
        if (match >= 0) {
            i = match;
            m = &sd->methods[i];
        }
    }
    if (m->is_generic) return sw_generic_call(p, &p->generics[m->gen_index], line);
    if (m->is_getter) return sw_call(p, m, NULL, 0, line);
    SwVal args[16];
    char labels[16][48];
    unsigned n = 0;
    sw_labeled_args(p, args, &n, line, labels);
    int positions[16];
    if (!sw_match_labels(m, sd->method_labels[i], labels, n, positions))
        sw_die(line, "incorrect arguments for static method '%s'", m->name + 1);
    n = sw_labeled_defaults(p, m, sd->method_labels[i], labels, args, n, line);
    return sw_call(p, m, args, n, line);
}

static SwVal sw_generic_static_member(SwiftParser *p, int owner, int line) {
    SwStruct *sd = &p->structs[p->types[owner].ref];
    sw_expect_sym(p, ".");
    char name[48];
    if (p->lex.t.kind != SW_ID || snprintf(name, sizeof(name), "$%s", p->lex.t.text) >= (int)sizeof(name))
        sw_die(line, "expected a static member name");
    int i = sw_struct_method_index(sd, name);
    if (i < 0) sw_die(line, "unknown static member '%s'", name + 1);
    sw_next(&p->lex);
    return sw_generic_static_call(p, sd, i, line);
}

static SwVal sw_absolute_value(SwiftParser *p, int line) {
    sw_expect_sym(p, "(");
    SwVal input = sw_expr(p, 1);
    sw_expect_sym(p, ")");
    SwVal result = {.type = input.type, .n = 1};
    uint16_t x = input.w[0];
    if (input.type == SW_TYPE_DOUBLE || input.type == SW_TYPE_FLOAT) {
        /* Both are carried as binary64 bits, including signed zero and NaN. */
        result.w[0] = sw_node(OP_AND, FLAG_PURE, 0, x, sw_const(INT64_MAX), WIRE_NONE, 0);
    } else {
        int narrow = input.type >= 0 && p->types[input.type].kind == SW_T_INT32;
        if (!narrow && input.type != SW_TYPE_INT && (input.type < 0 || p->types[input.type].kind != SW_T_INT64))
            sw_die(line, "abs requires a signed number");
        sw_index_check(sw_compare(CC_NE, x, sw_const(narrow ? INT32_MIN : INT64_MIN)), line);
        uint16_t neg = sw_node(OP_SUB, FLAG_PURE, 0, sw_const(0), x, WIRE_NONE, 0);
        result.w[0] = sw_node(OP_MUX, FLAG_PURE, 0, neg, x, sw_compare(CC_LT, x, sw_const(0)), 0);
    }
    return result;
}

static SwVal sw_extremum(SwiftParser *p, const char *name, int line) {
    SwVal args[64];
    unsigned count = 0;
    sw_parse_call_args(p, args, &count, line);
    if (count < 2) sw_die(line, "%s requires at least two arguments", name);
    int type = args[0].type;
    for (unsigned i = 0; i < count; i++) {
        if (args[i].type < 0) sw_die(line, "%s requires comparable arguments", name);
        if (!args[i].integer_literal) type = args[i].type;
    }
    switch (p->types[type].kind) {
    case SW_T_INT: case SW_T_DOUBLE: case SW_T_UINT8: case SW_T_C_CHAR: case SW_T_INT64: case SW_T_INT32: case SW_T_UINT16: case SW_T_UINT32: case SW_T_UINT64:
    case SW_T_INSTANT: case SW_T_DURATION:
    case SW_T_STRING: case SW_T_CHARACTER: case SW_T_DATE: case SW_T_STRUCT:
        break;
    default: sw_die(line, "%s requires comparable arguments", name);
    }
    for (unsigned i = 0; i < count; i++) {
        if (args[i].type != type && !args[i].integer_literal)
            sw_die(line, "%s arguments must have the same type", name);
        args[i] = sw_convert(p, args[i], type, line);
    }
    /* Evaluate the operands once. Swift chooses the first minimum and
     * the last maximum when two elements compare equal. */
    int maximum = !strcmp(name, "max");
    SwVal result = {.type = type, .n = args[0].n};
    for (int j = 0; j < result.n; j++) result.w[j] = args[0].w[j];
    for (unsigned i = 1; i < count; i++) {
        uint16_t less = sw_binary(p, args[i], "<", result, line).w[0];
        for (int j = 0; j < result.n; j++) {
            uint16_t a = result.w[j], b = args[i].w[j];
            result.w[j] = sw_node(OP_MUX, FLAG_PURE, 0, maximum ? a : b, maximum ? b : a, less, 0);
        }
    }
    return result;
}

/* Unicode.Scalar holds exactly one validated UTF-8 sequence. Strip
 * the lead prefix, then append six payload bits per continuation byte. */
static SwVal sw_scalar_init(SwiftParser *p, int line) {
    sw_expect_sym(p, "(");
    SwVal input = sw_expr(p, 1);
    sw_expect_sym(p, ")");
    if (input.type != SW_TYPE_INT && (input.type < 0 || p->types[input.type].kind != SW_T_UINT32))
        sw_die(line, "Unicode.Scalar expects Int or UInt32");
    uint16_t code = input.w[0];
    uint16_t outside = sw_node(OP_SUB, FLAG_PURE, 0, code, sw_const(0xd800), WIRE_NONE, 0);
    uint16_t valid = sw_node(OP_AND, FLAG_PURE | FLAG_BOOL, 0,
        sw_compare(CC_LO, code, sw_const(0x110000)), sw_compare(CC_HS, outside, sw_const(0x800)), WIRE_NONE, 0);
    /* Fill continuation bytes from the end, then select the lead byte position. */
    uint16_t base = sw_field_arena_alloc_words(p, sw_const(4), line);
    uint16_t start = sw_const(3), lead = code;
    static const int thresholds[] = {0x80, 0x800, 0x10000};
    static const int prefixes[] = {0xc0, 0xe0, 0xf0};
    for (int i = 0; i < 3; i++) {
        uint16_t bits = sw_node(OP_AND, FLAG_PURE, 0, code, sw_const(63), WIRE_NONE, 0);
        uint16_t byte = sw_node(OP_OR, FLAG_PURE, 0, bits, sw_const(128), WIRE_NONE, 0);
        sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), base, WIRE_NONE, byte, (3 - i) * 8);
        code = sw_node(OP_LSR, FLAG_PURE, 0, code, sw_const(6), WIRE_NONE, 0);
        uint16_t more = sw_compare(CC_HS, input.w[0], sw_const(thresholds[i]));
        uint16_t first = sw_node(OP_OR, FLAG_PURE, 0, code, sw_const(prefixes[i]), WIRE_NONE, 0);
        lead = sw_node(OP_MUX, FLAG_PURE, 0, first, lead, more, 0);
        start = sw_node(OP_MUX, FLAG_PURE, 0, sw_const(2 - i), start, more, 0);
    }
    uint16_t addr = sw_array_elem_addr(p, base, start, line);
    sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), addr, WIRE_NONE, lead, 0);
    uint16_t len = sw_node(OP_SUB, FLAG_PURE, 0, sw_const(4), start, WIRE_NONE, 0);
    int scalar = sw_type_intern(p, SW_T_SCALAR, 0, 0);
    return (SwVal){.type = sw_type_intern(p, SW_T_OPTIONAL, 0, scalar), .n = 3, .w = {valid, addr, len}};
}

static uint16_t sw_scalar_code(SwiftParser *p, SwVal scalar, int line) {
    uint16_t lead = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), scalar.w[0], WIRE_NONE, WIRE_NONE, 0);
    uint16_t multi = sw_compare(CC_GT, scalar.w[1], sw_const(1));
    uint16_t shift = sw_node(OP_MUL, FLAG_PURE, 0, multi, scalar.w[1], WIRE_NONE, 0);
    uint16_t mask = sw_node(OP_LSR, FLAG_PURE, 0, sw_const(127), shift, WIRE_NONE, 0);
    unsigned result = sw_new_slot(p->core);
    sw_write_slot(result, sw_node(OP_AND, FLAG_PURE, 0, lead, mask, WIRE_NONE, 0));
    uint32_t done = cf_new_label(line);
    for (int i = 1; i < 4; i++) {
        uint16_t finished = sw_compare(CC_EQ, scalar.w[1], sw_const(i));
        sw_node(OP_BRNZ, 0, 0, finished, WIRE_NONE, WIRE_NONE, done);
        uint16_t byte = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), scalar.w[0], WIRE_NONE, WIRE_NONE, 8 * i);
        uint16_t bits = sw_node(OP_AND, FLAG_PURE, 0, byte, sw_const(63), WIRE_NONE, 0);
        uint16_t high = sw_node(OP_SHL, FLAG_PURE, 0, sw_read_slot(result), sw_const(6), WIRE_NONE, 0);
        sw_write_slot(result, sw_node(OP_OR, FLAG_PURE, 0, high, bits, WIRE_NONE, 0));
    }
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
    return sw_read_slot(result);
}

static uint16_t sw_whitespace(uint16_t code, int spaces, int lines, int foundation) {
    /* Foundation on Darwin includes U+200B in whitespaces. */
    static const struct { int lo, hi, newline; } ranges[] = {
        {9, 9, 0}, {10, 13, 1}, {32, 32, 0}, {0x85, 0x85, 1}, {0xa0, 0xa0, 0},
        {0x1680, 0x1680, 0}, {0x2000, 0x200b, 0}, {0x2028, 0x2029, 1},
        {0x202f, 0x202f, 0}, {0x205f, 0x205f, 0}, {0x3000, 0x3000, 0}
    };
    uint16_t hit = sw_const(0);
    for (unsigned i = 0; i < sizeof(ranges) / sizeof(*ranges); i++) {
        if (ranges[i].newline ? !lines : !spaces) continue;
        int lo = ranges[i].lo, hi = ranges[i].hi;
        if (!foundation && hi == 0x200b) hi--;
        uint16_t delta = sw_node(OP_SUB, FLAG_PURE, 0, code, sw_const(lo), WIRE_NONE, 0);
        uint16_t inside = sw_compare(CC_LS, delta, sw_const(hi - lo));
        hit = sw_node(OP_OR, FLAG_PURE | FLAG_BOOL, 0, hit, inside, WIRE_NONE, 0);
    }
    return hit;
}

static SwVal sw_character_set_contains(SwiftParser *p, int line) {
    sw_expect_sym(p, ".");
    int both = !strcmp(p->lex.t.text, "whitespacesAndNewlines");
    int spaces = both || !strcmp(p->lex.t.text, "whitespaces");
    int lines = both || !strcmp(p->lex.t.text, "newlines");
    const char *selector = NULL;
    if (cf_target_darwin() && !(g_cf.cli_flags & CLI_VERILOG)) {
        if (!strcmp(p->lex.t.text, "alphanumerics")) selector = "alphanumericCharacterSet";
        if (!strcmp(p->lex.t.text, "controlCharacters")) selector = "controlCharacterSet";
    }
    if (!spaces && !lines && !selector) sw_die(line, "unsupported CharacterSet");
    sw_next(&p->lex);
    sw_expect_sym(p, ".");
    if (p->lex.t.kind != SW_ID || strcmp(p->lex.t.text, "contains"))
        sw_die(line, "expected CharacterSet.contains");
    sw_next(&p->lex);
    sw_expect_sym(p, "(");
    SwVal scalar = sw_convert(p, sw_expr(p, 1), sw_type_intern(p, SW_T_SCALAR, 0, 0), line);
    sw_expect_sym(p, ")");
    uint16_t code = sw_scalar_code(p, scalar, line);
    uint16_t hit;
    if (selector) {
        uint16_t cls = sw_objc_lookup(p, "objc_getClass", "NSCharacterSet");
        uint16_t set = sw_objc_send(p, "NSCharacterSet", selector, cls, NULL, 0);
        hit = sw_actor_norm(sw_objc_send(p, NULL, "longCharacterIsMember:", set, &code, 1), 1, true);
    } else hit = sw_whitespace(code, spaces, lines, 1);
    return (SwVal){.type = SW_TYPE_BOOL, .n = 1, .w = {hit}};
}

static int sw_callable_field(SwiftParser *p, int type);

/* Hashable requires equal inputs to produce equal hashes in this process.
 * Mix the same UTF-8 bytes that the subset uses for String equality. */
static uint16_t sw_hash_word(uint16_t hash, uint16_t word) {
    uint16_t mixed = sw_node(OP_XOR, FLAG_PURE, 0, hash, word, WIRE_NONE, 0);
    return sw_node(OP_MUL, FLAG_PURE, 0, mixed, sw_const(1099511628211LL), WIRE_NONE, 0);
}

static SwVal sw_hasher_member(SwiftParser *p, SwVal v, const char *name, int line) {
    sw_expect_sym(p, "(");
    if (!strcmp(name, "finalize")) {
        sw_expect_sym(p, ")");
        return (SwVal){.type = SW_TYPE_INT, .n = 1, .w = {v.w[0]}};
    }
    if (strcmp(name, "combine")) sw_die(line, "unknown Hasher method '%s'", name);
    if (!sw_lv_direct_local(p, v) || !v.lv_var->is_var)
        sw_die(line, "Hasher.combine requires a mutable variable");
    SwVal input = sw_expr(p, 1);
    sw_expect_sym(p, ")");
    unsigned hash = v.lv_var->slots[0];
    if (input.type == SW_TYPE_STRING) {
        sw_write_slot(hash, sw_hash_word(v.w[0], input.w[1]));
        unsigned index = sw_new_slot(p->core);
        sw_write_slot(index, sw_const(0));
        uint32_t loop = cf_new_label(line), done = cf_new_label(line);
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, loop);
        uint16_t i = sw_read_slot(index);
        uint16_t more = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, i, input.w[1], WIRE_NONE, 0);
        sw_node(OP_BRZ, 0, 0, more, WIRE_NONE, WIRE_NONE, done);
        uint16_t addr = sw_array_elem_addr(p, input.w[0], i, line);
        uint16_t byte = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), addr, WIRE_NONE, WIRE_NONE, 0);
        sw_write_slot(hash, sw_hash_word(sw_read_slot(hash), byte));
        sw_write_slot(index, sw_node(OP_ADD, FLAG_PURE, 0, i, sw_const(1), WIRE_NONE, 0));
        sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, loop);
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
    } else if (input.type == SW_TYPE_INT || input.type == SW_TYPE_BOOL) {
        sw_write_slot(hash, sw_hash_word(v.w[0], input.w[0]));
    } else sw_die(line, "Hasher.combine supports String, Int and Bool");
    return sw_void_value();
}

static int sw_array_operation(const char *name, SwTransform *op) {
    if (!strcmp(name, "forEach")) *op = SW_FOR_EACH;
    else if (!strcmp(name, "reduce")) *op = SW_REDUCE;
    else if (!strcmp(name, "filter")) *op = SW_FILTER;
    else if (!strcmp(name, "allSatisfy")) *op = SW_ALL_SATISFY;
    else if (!strcmp(name, "firstIndex")) *op = SW_FIRST_INDEX;
    else if (!strcmp(name, "lastIndex")) *op = SW_LAST_INDEX;
    else if (!strcmp(name, "map")) *op = SW_MAP;
    else if (!strcmp(name, "flatMap")) *op = SW_FLAT_MAP;
    else if (!strcmp(name, "compactMap")) *op = SW_COMPACT_MAP;
    else return 0;
    return 1;
}

/* Direct, nonescaping local calls expand in the enclosing core. Bind
 * arguments before hiding later declarations so captures resolve lexically. */
static SwVal sw_local_call(SwiftParser *p, SwVar *local, const SwVal *item, int line) {
    if (local->expanding) sw_die(line, "recursive local functions are unsupported");
    SwLexer call = p->lex;
    p->lex.pos = local->local_function.pos;
    p->lex.line = local->local_function.line;
    p->lex.t = local->local_function.t;
    SwGenMethod fn = {0};
    sw_local_signature(p, &fn, line);
    SwLexer body = p->lex;
    p->lex = call;
    SwVal args[16];
    if (item) {
        if (fn.nparams != 1) sw_die(line, "expected a unary local transform");
        args[0] = sw_convert(p, *item, fn.ptypes[0], line);
    } else {
        sw_expect_sym(p, "(");
        int consumed = 0;
        for (int i = 0; i < fn.nparams; i++) {
            if (fn.default_mask & (1u << i)) {
                SwLexer look = p->lex;
                if (consumed && !strcmp(look.t.text, ",")) sw_next(&look);
                if ((look.t.kind == SW_SYM && !strcmp(look.t.text, ")")) ||
                    (strcmp(fn.labels[i], "_") && strcmp(fn.labels[i], look.t.text))) {
                    SwFunc defaults = {.enum_literal_mask = fn.enum_literal_mask};
                    defaults.ptypes[i] = fn.ptypes[i];
                    defaults.default_int[i] = fn.default_int[i];
                    args[i] = sw_default_argument(p, &defaults, i, line);
                    continue;
                }
            }
            if (consumed) sw_expect_sym(p, ",");
            consumed = 1;
            if (strcmp(fn.labels[i], "_")) {
                sw_expect_word(p, fn.labels[i]);
                sw_expect_sym(p, ":");
            }
            args[i] = sw_convert(p, sw_typed_expr(p, fn.ptypes[i]), fn.ptypes[i], line);
        }
        sw_expect_sym(p, ")");
    }
    call = p->lex;
    p->lex = body;
    local->expanding = 1;
    unsigned saved = p->var_count, first = (unsigned)(local - p->vars) + 1;
    char hidden[SW_MAX_VARS];
    for (unsigned j = first; j < saved; j++) {
        hidden[j] = p->vars[j].name[0];
        p->vars[j].name[0] = 0;
    }
    for (int i = 0; i < fn.nparams; i++)
        sw_add_local(p, fn.pnames[i], fn.ptypes[i], args[i], line);
    int effect = fn.ret_type >= 0 && p->types[fn.ret_type].kind == SW_T_EFFECT_RESULT;
    int payload = !fn.has_result ? SW_TYPE_VOID : effect ? p->types[fn.ret_type].inner : fn.ret_type;
    int mode = p->try_mode, awaiting = p->awaiting;
    SwCatch handler = {0}, *caller = p->handler;
    int *failure = p->task_failure;
    if (effect && (p->types[fn.ret_type].ref & SW_THROWS)) {
        handler.first = saved;
        handler.cleanup = p->cleanup;
        handler.label = cf_new_label(line);
        handler.status = sw_new_slot(p->core);
        p->handler = &handler;
        p->task_failure = &handler.label;
    }
    p->try_mode = p->awaiting = 0;
    SwTransformScope *outer = p->transform;
    SwTransformScope scope = {.core = p->core, .cleanup = p->cleanup, .first = saved,
                              .done = cf_new_label(line), .type = payload};
    p->transform = &scope;
    int ret = p->cur_ret_type, floor = p->break_floor;
    p->cur_ret_type = fn.ret_type;
    p->break_floor = p->break_depth;
    sw_function_block(p, fn.has_result);
    if (fn.has_result) {
        if (!scope.returns && !handler.reached) sw_die(line, "local function requires a result");
        sw_node(OP_BREAKPOINT, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, 0);
    } else sw_release_locals(p, saved, line);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, scope.done);
    p->handler = caller;
    p->task_failure = failure;
    p->try_mode = mode;
    p->awaiting = awaiting;
    p->cur_ret_type = ret;
    p->break_floor = floor;
    p->transform = outer;
    p->var_count = saved;
    for (unsigned j = first; j < saved; j++) p->vars[j].name[0] = hidden[j];
    local->expanding = 0;
    p->lex = call;
    if (!fn.has_result && !effect) return sw_void_value();
    int width = fn.has_result ? sw_type_nvals(p, payload) : 0;
    if (handler.reached) {
        /* Failed calls must not expose stale return slots to try? or ARC. */
        uint32_t join = cf_new_label(line);
        sw_write_slot(handler.status, sw_const(1));
        sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, join);
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, handler.label);
        for (int i = 0; i < width; i++) {
            if (!scope.returns) scope.slots[i] = sw_new_slot(p->core);
            sw_write_slot(scope.slots[i], sw_const(0));
        }
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, join);
    }
    SwVal result = {.type = fn.ret_type, .n = sw_type_nvals(p, fn.ret_type)};
    if (effect) result.w[0] = handler.reached ? sw_read_slot(handler.status) : sw_const(1);
    if (!fn.has_result) result.w[1] = sw_const(0);
    for (int i = 0; i < width; i++) result.w[i + effect] = sw_read_slot(scope.slots[i]);
    if (sw_managed_type(p, result.type)) sw_owned_result(p, result, line);
    return sw_effect_result(p, result, mode, line);
}


static SwVal sw_string_repeat(SwiftParser *p, SwVal text, SwVal count, int line) {
    if (text.type < 0 || (!sw_is_string(p, text.type) && p->types[text.type].kind != SW_T_CHARACTER))
        sw_die(line, "String(repeating:count:) requires a String or Character");
    uint16_t n = sw_int_wire(p, count, "repeat count", line);
    sw_index_check(sw_compare(CC_GE, n, sw_const(0)), line);
    n = sw_node(OP_MUX, FLAG_PURE, 0, n, sw_const(0), text.w[1], 0);
    sw_index_check(sw_compare(CC_LS, n, sw_const(SW_FIELD_ARENA_WORDS)), line);
    uint16_t size = sw_node(OP_MUL, FLAG_PURE, 0, n, text.w[1], WIRE_NONE, 0);
    uint32_t site = sw_string_alloc_site(p, p->string_limit, "repeated string", line);
    uint16_t base = sw_string_buffer(p, sw_glob_addr(site), size, line);
    unsigned offset = sw_new_slot(p->core);
    sw_write_slot(offset, sw_const(0));
    uint32_t loop = cf_new_label(line), done = cf_new_label(line);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, loop);
    uint16_t pos = sw_read_slot(offset);
    sw_node(OP_BRZ, 0, 0, sw_compare(CC_LO, pos, size), WIRE_NONE, WIRE_NONE, done);
    sw_array_copy_dynamic(p, sw_array_elem_addr(p, base, pos, line), text.w[0], text.w[1], line);
    sw_write_slot(offset, sw_node(OP_ADD, FLAG_PURE, 0, pos, text.w[1], WIRE_NONE, 0));
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, loop);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
    return (SwVal){.type = SW_TYPE_STRING, .n = 2, .w = {base, size}};
}

static SwVal sw_decode_utf8_view(SwiftParser *p, int line);

SwVal sw_collect_view(SwiftParser *p, SwVal view, int line) {
    SwType type = p->types[view.type];
    int reversed = type.kind == SW_T_REVERSED_ARRAY;
    int enumerated = reversed && p->types[type.ref].kind == SW_T_ENUMERATED;
    int elem = type.kind == SW_T_KEYS ? type.ref : type.inner;
    int width = sw_type_nvals(p, elem);
    int result = reversed ? type.ref : sw_array_type(p, elem, line);
    if (enumerated) {
        int types[] = {SW_TYPE_INT, type.inner};
        char labels[][48] = {"offset", "element"};
        result = sw_array_type(p, sw_tuple_type(p, types, labels, 2, line), line);
    }
    int stride = width + enumerated;
    uint16_t words = sw_node(OP_MUL, FLAG_PURE, 0, view.w[1], sw_const(stride), WIRE_NONE, 0);
    uint16_t base = sw_field_arena_alloc_words(p, sw_node(OP_MUX, FLAG_PURE, 0, words, sw_const(1), words, 0), line);
    unsigned offset = sw_new_slot(p->core);
    sw_write_slot(offset, sw_const(0));
    uint32_t loop = cf_new_label(line), done = cf_new_label(line);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, loop);
    uint16_t pos = sw_read_slot(offset);
    sw_node(OP_BRZ, 0, 0, sw_compare(CC_LO, pos, view.w[1]), WIRE_NONE, WIRE_NONE, done);
    uint16_t next = sw_node(OP_ADD, FLAG_PURE, 0, pos, sw_const(1), WIRE_NONE, 0);
    uint16_t from = reversed ? sw_node(OP_SUB, FLAG_PURE, 0, view.w[1], next, WIRE_NONE, 0) : pos;
    uint16_t dst = sw_node(OP_MUL, FLAG_PURE, 0, pos, sw_const(stride), WIRE_NONE, 0);
    uint16_t src = sw_sequence_address(p, view, from, width, line);
    if (enumerated) {
        sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), sw_array_elem_addr(p, base, dst, line), WIRE_NONE, from, 0);
        dst = sw_node(OP_ADD, FLAG_PURE, 0, dst, sw_const(1), WIRE_NONE, 0);
    }
    sw_array_copy_dynamic(p, sw_array_elem_addr(p, base, dst, line),
                          src, sw_const(width), line);
    sw_write_slot(offset, next);
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, loop);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
    return (SwVal){.type = result, .n = 2, .w = {base, view.w[1]}};
}

/* Keep a separate owner even if the body replaces the original binding.
 * The statement cleanup also covers propagation out of a throwing body. */
static SwVal sw_extended_lifetime(SwiftParser *p, int line) {
    sw_expect_sym(p, "(");
    SwVal input = sw_expr(p, 1);
    sw_expect_sym(p, ")");
    if (sw_managed_type(p, input.type)) {
        sw_retain_value(p, input, line);
        sw_owned_result(p, input, line);
    }
    sw_expect_sym(p, "{");
    if (sw_accept_sym(p, "}")) return sw_void_value();
    unsigned saved = p->var_count;
    SwLexer look = p->lex;
    sw_next(&look);
    if (p->lex.t.kind == SW_ID && !strcmp(look.t.text, "in")) {
        sw_add_local(p, p->lex.t.text, input.type, input, line);
        sw_next(&p->lex);
        sw_next(&p->lex);
    }
    SwVal result = sw_transform_body(p, SW_TYPE_INVALID, input.type, 0, line);
    sw_expect_sym(p, "}");
    sw_release_locals(p, saved, line);
    p->var_count = saved;
    return result;
}

/* A single checked numeric conversion. Keep the format literal so
 * snprintf can never read a missing argument or interpret a pointer. */
static SwVal sw_endian(SwiftParser *p, SwVal v, int swap) {
    static const int64_t masks[] = {INT64_C(0x00ff00ff00ff00ff), INT64_C(0x0000ffff0000ffff), UINT32_MAX};
    SwTKind kind = p->types[v.type].kind;
    int stages = kind == SW_T_UINT8 || kind == SW_T_C_CHAR ? 0 : kind == SW_T_UINT16 ? 1 : kind == SW_T_INT32 || kind == SW_T_UINT32 ? 2 : 3;
    uint16_t bits = v.w[0];
    for (int j = 0; swap && j < stages; j++) {
        uint16_t shift = sw_const(8 << j), mask = sw_const(masks[j]);
        uint16_t lo = sw_node(OP_AND, FLAG_PURE, 0, bits, mask, WIRE_NONE, 0);
        uint16_t hi = sw_node(OP_LSR, FLAG_PURE, 0, bits, shift, WIRE_NONE, 0);
        lo = sw_node(OP_SHL, FLAG_PURE, 0, lo, shift, WIRE_NONE, 0);
        hi = sw_node(OP_AND, FLAG_PURE, 0, hi, mask, WIRE_NONE, 0);
        bits = sw_node(OP_OR, FLAG_PURE, 0, lo, hi, WIRE_NONE, 0);
    }
    if (swap && kind == SW_T_INT32) bits = sw_actor_norm(bits, 32, false);
    return (SwVal){.type = v.type, .n = 1, .w = {bits}};
}

static uint16_t sw_numeric_format_literal(SwiftParser *p, char *layout, int line) {
    SwToken fmt = p->lex.t;
    if (fmt.kind != SW_STR || fmt.interp || fmt.value > SW_MAX_STRING ||
        (size_t)fmt.value != strlen(fmt.text)) sw_die(line, "expected a literal numeric format");
    unsigned count = 0;
    for (const char *s = fmt.text; *s; s++) {
        if (*s != '%') continue;
        s++;
        if (*s == '%') continue;
        if (count == MAX_CALL_ARGS - 3) sw_die(line, "too many numeric conversions");
        s += strspn(s, "-+ #0");
        s += strspn(s, "0123456789");
        if (*s == '.') {
            s++;
            s += strspn(s, "0123456789");
        }
        if (!*s || !strchr("diuoxXfFeEgG", *s)) sw_die(line, "unsupported numeric format");
        layout[count++] = strchr("fFeEgG", *s) ? 'f' : 'i';
    }
    if (!count) sw_die(line, "missing numeric conversion");
    sw_next(&p->lex);
    layout[count] = 0;
    uint32_t off = cf_store_literal(fmt.text, fmt.value + 1);
    return sw_node(OP_STR_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, off);
}

static SwVal sw_numeric_format(SwiftParser *p, int line) {
    sw_foundation_label(p, "format");
    char layout[MAX_CALL_ARGS];
    uint16_t format;
    if (p->lex.t.kind == SW_STR) format = sw_numeric_format_literal(p, layout, line);
    else {
        /* Validate both literals before selecting the variadic ABI. */
        uint16_t condition = sw_bool_wire(p, sw_expr(p, 2), "format condition", line);
        sw_expect_sym(p, "?");
        uint16_t yes = sw_numeric_format_literal(p, layout, line);
        sw_expect_sym(p, ":");
        char other[MAX_CALL_ARGS];
        uint16_t no = sw_numeric_format_literal(p, other, line);
        if (strcmp(layout, other)) sw_die(line, "format branches require the same numeric argument type");
        format = sw_node(OP_MUX, FLAG_PURE, 0, yes, no, condition, 0);
    }
    uint16_t args[MAX_CALL_ARGS];
    int count = (int)strlen(layout);
    for (int i = 0; i < count; i++) {
        sw_expect_sym(p, ",");
        SwVal value = sw_expr(p, 1);
        if (layout[i] == 'f') {
            if (value.type != SW_TYPE_DOUBLE && value.type != SW_TYPE_FLOAT)
                sw_die(line, "floating-point format requires a floating-point argument");
            args[i + 3] = sw_double_bits(p, value.w[0], 1);
        } else args[i + 3] = sw_int_wire(p, value, "integer format", line);
    }
    sw_expect_sym(p, ")");
    uint16_t buffer = sw_stack_buffer(p, p->string_limit + 1);
    CType ptr = {.base = TY_I8, .ptr_depth = 1};
    CType types[] = {ptr, {.base = TY_U64}, ptr};
    int id = sw_extern_id(p, "snprintf", (CType){.base = TY_I32}, 3, types);
    g_cf.externs[id].is_variadic = 1;
    args[0] = buffer;
    args[1] = sw_const(p->string_limit + 1);
    args[2] = format;
    int gp = 0, fp = 0;
    for (int i = 0; i < count + 3; i++) {
        int floating = i >= 3 && layout[i - 3] == 'f';
        uint16_t node = sw_node(OP_ARG, floating ? FLAG_FLOAT : 0, floating ? fp++ : gp++,
                                args[i], WIRE_NONE, WIRE_NONE, 8);
        g_cf.nodes[node].next = i < 3 ? UINT16_MAX : i - 3;
    }
    uint16_t len = sw_node(OP_EXTERN_CALL, 0, count + 3, WIRE_NONE, WIRE_NONE, WIRE_NONE, id);
    g_cf.nodes[len].next = count;
    p->core->has_calls = true;
    sw_index_check(sw_compare(CC_LS, len, sw_const(p->string_limit)), line);
    uint16_t dst = sw_field_arena_alloc_words(p, len, line);
    sw_unpack_bytes(p, dst, buffer, len, line);
    return (SwVal){.type = SW_TYPE_STRING, .n = 2, .w = {dst, len}};
}

SwVal sw_double_string(SwiftParser *p, SwVal number, int line) {
    uint16_t pool = sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPush", '@', ""), NULL, 0);
    uint16_t cls = sw_objc_lookup(p, "objc_getClass", "NSNumber");
    uint16_t fp = sw_double_bits(p, number.w[0], 1);
    uint16_t num = sw_objc_send(p, "NSNumber", "numberWithDouble:", cls, &fp, 1);
    uint16_t text = sw_objc_send(p, NULL, "stringValue", num, NULL, 0);
    SwVal value = sw_nsstring_copy(p, text, SW_TYPE_STRING, line);
    sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPop", 'v', "@"), &pool, 1);
    /* NSNumber omits Swift's decimal suffix on whole numbers. */
    uint16_t magnitude = sw_node(OP_AND, FLAG_PURE, 0, number.w[0], sw_const(INT64_MAX), WIRE_NONE, 0);
    uint16_t whole = sw_compare(CC_LO, magnitude, sw_const(0x7ff0000000000000LL));
    for (const char *c = ".eE"; *c; c++) {
        SwVal found = sw_string_contains(p, value, sw_string_value(p, c, 1, line), line);
        whole = sw_node(OP_AND, FLAG_PURE, 0, whole, sw_compare(CC_EQ, found.w[0], sw_const(0)), WIRE_NONE, 0);
    }
    SwVal suffix = sw_string_value(p, ".0", 2, line);
    suffix.w[1] = sw_node(OP_MUX, FLAG_PURE, 0, suffix.w[1], sw_const(0), whole, 0);
    return sw_string_concat(p, value, suffix, line);
}

/* The token carries the class pointer without participating in ARC.
 * Only explicit ownership transfers change the object's retain count. */
static SwVal sw_unmanaged_init(SwiftParser *p, int line) {
    int type = -1;
    if (sw_accept_sym(p, "<")) {
        type = sw_parse_type(p);
        if (!sw_is_class(p, type)) sw_die(line, "Unmanaged requires a class");
        sw_expect_sym(p, ">");
    }
    sw_expect_sym(p, ".");
    int opaque = !strcmp(p->lex.t.text, "fromOpaque");
    int retained = !strcmp(p->lex.t.text, "passRetained");
    if (!opaque && !retained && strcmp(p->lex.t.text, "passUnretained"))
        sw_die(line, "unknown Unmanaged constructor");
    sw_next(&p->lex);
    sw_expect_sym(p, "(");
    SwVal input = sw_expr(p, 1);
    sw_expect_sym(p, ")");
    if (opaque) {
        if (type < 0 || input.type < 0 || p->types[input.type].kind != SW_T_RAW_POINTER)
            sw_die(line, "fromOpaque requires an explicit class type and a raw pointer");
    } else {
        if (type < 0) type = input.type;
        if (!sw_is_class(p, type)) sw_die(line, "Unmanaged requires a class");
        input = sw_convert(p, input, type, line);
        if (retained) sw_retain_value(p, input, line);
    }
    return (SwVal){.type = sw_type_intern(p, SW_T_UNMANAGED, 0, type), .n = 1, .w = {input.w[0]}};
}

static SwVal sw_unmanaged_member(SwiftParser *p, SwVal token, const char *name, int line) {
    sw_expect_sym(p, "(");
    sw_expect_sym(p, ")");
    SwVal object = {.type = p->types[token.type].inner, .n = 1, .w = {token.w[0]}};
    if (!strcmp(name, "toOpaque"))
        return (SwVal){.type = sw_type_intern(p, SW_T_RAW_POINTER, 1, 0), .n = 1, .w = {token.w[0]}};
    if (!strcmp(name, "release")) {
        sw_release_value(p, object, line);
        return sw_void_value();
    }
    if (!strcmp(name, "retain")) {
        sw_retain_value(p, object, line);
        return token;
    }
    if (!strcmp(name, "takeRetainedValue")) sw_owned_result(p, object, line);
    else if (strcmp(name, "takeUnretainedValue")) sw_die(line, "unknown Unmanaged operation '%s'", name);
    return object;
}

static CType sw_imported_c_type(SwiftParser *p, int type) {
    switch (p->types[type].kind) {
    case SW_T_UNIT: return (CType){.base = TY_VOID};
    case SW_T_INT32: return (CType){.base = TY_I32};
    case SW_T_UINT16: return (CType){.base = TY_U16};
    case SW_T_UINT32: return (CType){.base = TY_U32};
    default: return (CType){.base = TY_VOID, .ptr_depth = 1};
    }
}

static SwVal sw_imported_c_call(SwiftParser *p, const SwCFunction *fn, int line) {
    uint16_t args[16];
    CType params[16];
    SwVar *updates[16] = {0};
    sw_expect_sym(p, "(");
    for (int i = 0; i < fn->count; i++) {
        if (i) sw_expect_sym(p, ",");
        int type = fn->params[i];
        SwType t = p->types[type];
        params[i] = sw_imported_c_type(p, type);
        if (t.kind == SW_T_C_POINTER && t.ref && p->types[t.inner].kind == SW_T_UINT32 &&
            sw_accept_sym(p, "&")) {
            SwVar *var = sw_find_var(p, p->lex.t.text);
            if (!var || !var->is_var || var->type != t.inner) sw_die(line, "expected mutable UInt32 storage");
            for (int j = 0; j < i; j++)
                if (updates[j] == var) sw_die(line, "overlapping C pointer arguments");
            sw_next(&p->lex);
            updates[i] = var;
            args[i] = sw_stack_buffer(p, 8);
            SwVal current = sw_read_var(p, var);
            sw_node(OP_MEM_ST, 0, MEM_AUX(MEM_U32, 0), args[i], WIRE_NONE, current.w[0], 0);
            continue;
        }
        SwVal value = sw_typed_expr(p, type);
        if (t.kind == SW_T_C_POINTER && !t.ref && p->types[t.inner].kind == SW_T_UINT8 && sw_is_string(p, value.type))
            args[i] = sw_c_string_argument(p, value, line);
        else if (params[i].ptr_depth && value.type == SW_TYPE_NIL) args[i] = sw_const(0);
        else if (params[i].ptr_depth && sw_is_optional(p, value.type) && p->types[value.type].inner == type)
            args[i] = sw_node(OP_MUX, FLAG_PURE, 0, value.w[1], sw_const(0), value.w[0], 0);
        else if (t.kind == SW_T_RAW_POINTER && value.type >= 0 &&
                 (p->types[value.type].kind == SW_T_C_POINTER || p->types[value.type].kind == SW_T_RAW_POINTER) &&
                 (!t.ref || p->types[value.type].ref)) args[i] = value.w[0];
        else {
            value = sw_convert(p, value, type, line);
            if (value.n != 1) sw_die(line, "unsupported C argument layout");
            args[i] = value.w[0];
        }
    }
    sw_expect_sym(p, ")");
    CType ret = sw_imported_c_type(p, fn->result);
    uint16_t result = sw_extern_call(p, fn->name, ret, args, fn->count, params, line);
    for (int i = 0; i < fn->count; i++) {
        if (!updates[i]) continue;
        uint16_t word = sw_node(OP_MEM_LD, 0, MEM_AUX(MEM_U32, 0), args[i], WIRE_NONE, WIRE_NONE, 0);
        sw_write_var(p, updates[i], (SwVal){.type = updates[i]->type, .n = 1, .w = {word}});
    }
    if (ret.ptr_depth)
        return (SwVal){.type = sw_type_intern(p, SW_T_OPTIONAL, 0, fn->result), .n = 2,
                       .w = {sw_compare(CC_NE, result, sw_const(0)), result}};
    if (ret.base == TY_VOID) return sw_void_value();
    if (ret.base == TY_I32) {
        result = sw_node(OP_SHL, FLAG_PURE, 0, result, sw_const(32), WIRE_NONE, 0);
        result = sw_node(OP_ASR_IMM, FLAG_PURE, 32, result, WIRE_NONE, WIRE_NONE, 0);
    } else result = sw_node(OP_AND, FLAG_PURE, 0, result, sw_const(ret.base == TY_U16 ? UINT16_MAX : UINT32_MAX), WIRE_NONE, 0);
    return (SwVal){.type = fn->result, .n = 1, .w = {result}};
}

SwVal sw_primary(SwiftParser *p) {
    SwToken tok = p->lex.t;
    int line = tok.line;
    if (sw_accept_sym(p, "\\")) {
        SwStruct *sd = p->lex.t.kind == SW_ID ? sw_struct_find(p, p->lex.t.text) : NULL;
        if (sd) sw_next(&p->lex);
        else if (p->expression_type >= 0 && p->types[p->expression_type].kind == SW_T_KEY_PATH &&
                 sw_is_struct(p, p->types[p->expression_type].ref) && !strcmp(p->lex.t.text, "."))
            sd = &p->structs[p->types[p->types[p->expression_type].ref].ref];
        if (!sd) sw_die(line, "key path requires a concrete struct root");
        sw_expect_sym(p, ".");
        int fi = p->lex.t.kind == SW_ID ? sw_struct_field_index(sd, p->lex.t.text) : -1;
        if (fi < 0) sw_die(line, "expected a stored property in key path");
        sw_next(&p->lex);
        int type = sw_type_intern(p, SW_T_KEY_PATH, sd->type_id, sd->fields[fi].type);
        return (SwVal){.type = type, .n = 1, .w = {sw_const(fi)}};
    }
    if (tok.kind == SW_REGEX) {
        sw_next(&p->lex);
        return sw_regex_literal(p, tok);
    }
    if (tok.kind == SW_STR) {
        SwVal value = sw_string_literal_expr(p, tok);
        value.string_literal = !tok.interp;
        if (!tok.interp && tok.value > 0 && tok.value <= 4) {
            unsigned char lead = tok.text[0];
            value.scalar_literal = tok.value == (lead < 128 ? 1 : lead < 224 ? 2 : lead < 240 ? 3 : 4);
        }
        return value;
    }
    if (sw_accept_sym(p, "$")) {
        if (p->lex.t.kind != SW_INT || p->lex.t.value >= 16)
            sw_die(line, "invalid shorthand closure argument");
        char parameter[16];
        snprintf(parameter, sizeof(parameter), "$%d", (int)p->lex.t.value);
        SwVar *arg = sw_var(p, parameter, line);
        sw_next(&p->lex);
        return sw_read_var(p, arg);
    }
    if (tok.kind == SW_ID && !strcmp(tok.text, "CancellationError") && !sw_find_var(p, tok.text)) {
        sw_next(&p->lex);
        sw_expect_sym(p, "(");
        sw_expect_sym(p, ")");
        return (SwVal){.type = sw_type_intern(p, SW_T_CAUGHT_ERROR, 0, 0), .n = 1, .w = {sw_const(SW_CANCELLED)}};
    }
    if (tok.kind == SW_ID && p->imports_foundation &&
        (!strcmp(tok.text, "NSMaxRange") || !strcmp(tok.text, "NSIntersectionRange") ||
         !strcmp(tok.text, "NSUnionRange")) && !sw_func(p, tok.text)) {
        sw_next(&p->lex);
        sw_expect_sym(p, "(");
        SwVal a = sw_nsrange_argument(p, line);
        uint16_t end = sw_node(OP_ADD, FLAG_PURE, 0, a.w[0], a.w[1], WIRE_NONE, 0);
        if (!strcmp(tok.text, "NSMaxRange")) {
            sw_expect_sym(p, ")");
            return (SwVal){.type = SW_TYPE_INT, .n = 1, .w = {end}};
        }
        sw_expect_sym(p, ",");
        SwVal b = sw_nsrange_argument(p, line);
        sw_expect_sym(p, ")");
        int intersection = !strcmp(tok.text, "NSIntersectionRange");
        uint16_t other = sw_node(OP_ADD, FLAG_PURE, 0, b.w[0], b.w[1], WIRE_NONE, 0);
        uint16_t start = sw_node(OP_MUX, FLAG_PURE, 0, a.w[0], b.w[0],
                                 sw_compare(intersection ? CC_GT : CC_LT, a.w[0], b.w[0]), 0);
        end = sw_node(OP_MUX, FLAG_PURE, 0, end, other, sw_compare(intersection ? CC_LT : CC_GT, end, other), 0);
        uint16_t size = sw_node(OP_SUB, FLAG_PURE, 0, end, start, WIRE_NONE, 0);
        if (intersection) {
            uint16_t valid = sw_compare(CC_GT, end, start);
            start = sw_node(OP_MUX, FLAG_PURE, 0, start, sw_const(0), valid, 0);
            size = sw_node(OP_MUX, FLAG_PURE, 0, size, sw_const(0), valid, 0);
        }
        return (SwVal){.type = a.type, .n = 2, .w = {start, size}};
    }
    if (p->imports_hitoolbox && tok.kind == SW_ID && !strncmp(tok.text, "kVK_", 4) &&
        !sw_find_var(p, tok.text) && !sw_func(p, tok.text)) {
        static const struct { const char *name; int code; } keys[] = {
            {"kVK_ANSI_Keypad0", 82}, {"kVK_ANSI_Keypad1", 83}, {"kVK_ANSI_Keypad2", 84},
            {"kVK_ANSI_Keypad3", 85}, {"kVK_ANSI_Keypad4", 86}, {"kVK_ANSI_Keypad5", 87},
            {"kVK_ANSI_Keypad6", 88}, {"kVK_ANSI_Keypad7", 89}, {"kVK_ANSI_Keypad8", 91},
            {"kVK_ANSI_Keypad9", 92}, {"kVK_ANSI_KeypadClear", 71}, {"kVK_ANSI_KeypadDecimal", 65},
            {"kVK_ANSI_KeypadDivide", 75}, {"kVK_ANSI_KeypadEnter", 76}, {"kVK_ANSI_KeypadEquals", 81},
            {"kVK_ANSI_KeypadMinus", 78}, {"kVK_ANSI_KeypadMultiply", 67}, {"kVK_ANSI_KeypadPlus", 69},
            {"kVK_Delete", 51}, {"kVK_DownArrow", 125}, {"kVK_Escape", 53},
            {"kVK_LeftArrow", 123}, {"kVK_Return", 36}, {"kVK_RightArrow", 124},
            {"kVK_Space", 49}, {"kVK_Tab", 48}, {"kVK_UpArrow", 126},
        };
        for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) {
            if (strcmp(keys[i].name, tok.text)) continue;
            sw_next(&p->lex);
            return (SwVal){.type = SW_TYPE_INT, .n = 1, .w = {sw_const(keys[i].code)}};
        }
    }
    SwVal posix;
    if (tok.kind == SW_ID && sw_posix_primary(p, tok.text, &posix, line)) return posix;
    if (p->stat_type && tok.kind == SW_ID && !strcmp(tok.text, "stat") && !sw_find_var(p, tok.text)) {
        sw_next(&p->lex);
        sw_expect_sym(p, "(");
        sw_expect_sym(p, ")");
        SwVal value = {.type = p->stat_type, .n = sw_type_nvals(p, p->stat_type)};
        for (int j = 0; j < value.n; j++) value.w[j] = sw_const(0);
        return value;
    }
    if (p->stat_type && tok.kind == SW_ID && !strcmp(tok.text, "lstat") && !sw_func(p, tok.text)) {
        sw_next(&p->lex);
        return sw_lstat(p, line);
    }
    if (tok.kind == SW_ID && !strcmp(tok.text, "stride") && !sw_find_var(p, tok.text) &&
        !sw_func(p, tok.text) && !sw_generic(p, tok.text)) {
        sw_next(&p->lex);
        sw_expect_sym(p, "(");
        sw_foundation_label(p, "from");
        uint16_t start = sw_int_wire(p, sw_expr(p, 1), "stride start", line);
        sw_expect_sym(p, ",");
        int inclusive = !strcmp(p->lex.t.text, "through");
        sw_foundation_label(p, inclusive ? "through" : "to");
        uint16_t end = sw_int_wire(p, sw_expr(p, 1), "stride end", line);
        sw_expect_sym(p, ",");
        sw_foundation_label(p, "by");
        uint16_t step = sw_int_wire(p, sw_expr(p, 1), "stride step", line);
        sw_expect_sym(p, ")");
        sw_index_check(sw_compare(CC_NE, step, sw_const(0)), line);
        return (SwVal){.type = sw_type_intern(p, SW_T_STRIDE, SW_TYPE_INT, inclusive),
                       .n = 3, .w = {start, end, step}};
    }
    if (tok.kind == SW_ID && p->imports_foundation && !strcmp(tok.text, "NSNotFound") &&
        !sw_find_var(p, tok.text)) {
        tok.kind = SW_INT;
        tok.value = INT64_MAX;
    }
    if (tok.kind == SW_DOUBLE) {
        sw_next(&p->lex);
        return (SwVal){.type = SW_TYPE_DOUBLE, .n = 1, .float_literal = 1, .w = {sw_const(tok.value)}};
    }
    if (tok.kind == SW_INT || tok.kind == SW_UINT) {
        sw_next(&p->lex);
        SwVal v;
        memset(&v, 0, sizeof(v));
        v.type = tok.kind == SW_UINT ? sw_type_intern(p, SW_T_UINT64, 0, 0) : SW_TYPE_INT;
        v.n = 1;
        v.integer_literal = 1;
        v.w[0] = sw_const(tok.value);
        return v;
    }
    if (tok.kind == SW_SYM && !strcmp(tok.text, "[")) {
        if (sw_collection_constructor(p->lex)) {
            int type = sw_parse_type(p);
            sw_expect_sym(p, "(");
            if (!sw_accept_sym(p, ")")) return sw_repeated_array(p, type, line);
            SwVal empty = {.type = p->types[type].kind == SW_T_DICT ? SW_TYPE_EMPTY_DICT : SW_TYPE_EMPTY_ARRAY,
                           .n = 2, .w = {sw_const(0), sw_const(0)}};
            return sw_convert(p, empty, type, line);
        }
        /* A trailing coercion supplies element types before the first
         * heterogeneous entry fixes the literal's storage layout. */
        SwLexer after = sw_after_delimiters(p->lex, "[", "]");
        if (after.t.kind == SW_ID && !strcmp(after.t.text, "as")) {
            sw_next(&after);
            if (after.t.kind == SW_SYM && !strcmp(after.t.text, "[")) {
                SwLexer start = p->lex;
                p->lex = after;
                int type = sw_parse_base_type(p);
                after = p->lex;
                p->lex = start;
                SwVal value = sw_convert(p, sw_array_literal(p, type), type, line);
                p->lex = after;
                return value;
            }
        }
        return sw_array_literal(p, sw_membership_context(p));
    }
    if (tok.kind == SW_SYM && strcmp(tok.text, "(") == 0) {
        sw_next(&p->lex);
        char labels[SW_MAX_STRUCT_FIELDS][48];
        sw_tuple_label(p, labels, 0);
        SwVal first = sw_expr(p, 1);
        if (sw_accept_sym(p, ",")) {
            /* Flatten in evaluation order so tuple width does not multiply
             * the stack cost of every recursive expression by sizeof(SwVal). */
            int tps[SW_MAX_STRUCT_FIELDS];
            int n = 0;
            SwVal out = {0}, part = first;
            for (;;) {
                if (part.type < 0) sw_die(line, "cannot infer a tuple element type from 'nil'");
                int width = sw_type_nvals(p, part.type);
                if (part.n != width) sw_die(line, "tuple element has the wrong shape");
                if (width > SW_MAX_WIRES - out.n) sw_die(line, "tuple exceeds the flattened wire limit");
                /* A tuple stores an independent array snapshot. Its type
                 * does not depend on the source variable's capacity. */
                tps[n++] = sw_is_array(p, part.type) ? sw_array_type(p, SW_TYPE_INT, line) : part.type;
                part = sw_copy_aggregate_field(p, part, part.type, line);
                for (int j = 0; j < width; j++) out.w[out.n++] = part.w[j];
                if (n > 1 && !sw_accept_sym(p, ",")) break;
                if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, ")")) break;
                if (n == SW_MAX_STRUCT_FIELDS) sw_die(line, "tuple has too many elements");
                sw_tuple_label(p, labels, n);
                part = sw_expr(p, 1);
            }
            sw_expect_sym(p, ")");
            out.type = sw_tuple_type(p, tps, labels, n, line);
            return out;
        }
        if (labels[0][0] != '0') sw_die(line, "a labeled tuple needs multiple elements");
        sw_expect_sym(p, ")");
        return first;
    }
    if (tok.kind == SW_SYM && strcmp(tok.text, ".") == 0) {
        sw_next(&p->lex);
        if (p->lex.t.kind != SW_ID)
            sw_die(tok.line, "expected an enum case or optional constructor after '.'");
        char name[48];
        cf_str_copy(name, sizeof(name), p->lex.t.text);
        int ln = p->lex.t.line;
        sw_next(&p->lex);
        if (!strcmp(name, "none")) {
            if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "("))
                sw_die(ln, "'.none' does not take an argument");
            SwVal v;
            memset(&v, 0, sizeof(v));
            v.type = SW_TYPE_DOT_NONE;
            v.n = 1;
            v.w[0] = sw_const(0);
            return v;
        }
        if (!strcmp(name, "some")) {
            sw_expect_sym(p, "(");
            SwVal inner = sw_expr(p, 1);
            sw_expect_sym(p, ")");
            if (inner.type == SW_TYPE_NIL || inner.type == SW_TYPE_DOT_NONE) {
                SwVal v;
                memset(&v, 0, sizeof(v));
                v.type = SW_TYPE_SOME;
                v.n = 1;
                v.w[0] = sw_const(0);
                v.some_depth = 1;
                v.some_base = inner.type;
                return v;
            }
            if (inner.type == SW_TYPE_SOME) {
                SwVal v = inner;
                v.some_depth++;
                return v;
            }
            if (inner.type < 0)
                sw_die(ln, "invalid value in '.some(...)'");
            int inner_n = sw_type_nvals(p, inner.type);
            if (inner.n != inner_n)
                sw_die(ln, "'.some(...)' payload has the wrong shape");
            int opt = sw_type_intern(p, SW_T_OPTIONAL, 0, inner.type);
            SwVal v;
            memset(&v, 0, sizeof(v));
            v.type = opt;
            v.n = 1 + inner_n;
            v.w[0] = sw_const(1);
            for (int i = 0; i < inner_n; i++) v.w[1 + i] = inner.w[i];
            return v;
        }
        int found = -1, found_ci = -1;
        for (int i = 0; i < p->enum_count; i++)
            for (int j = 0; j < p->enums[i].ncases; j++)
                if (!strcmp(p->enums[i].cases[j].name, name)) {
                    if (found >= 0 && found != i) sw_die(ln, "ambiguous enum case '.%s'", name);
                    found = i;
                    found_ci = j;
                }
        if (found < 0) sw_die(ln, "unknown enum case '.%s'", name);
        return sw_enum_value(p, &p->enums[found], found_ci, ln);
    }
    if (tok.kind == SW_ID) {
        if (!strcmp(tok.text, "super") && sw_is_class(p, p->type_scope) &&
            p->classes[p->types[p->type_scope].ref].view_dealloc &&
            p->classes[p->types[p->type_scope].ref].appkit_controller != SW_WINDOW_CONTROLLER) {
            SwVar *self = sw_find_var(p, "self");
            if (!self || self->type != p->type_scope) sw_die(line, "super requires NSView instance");
            sw_view_isolation(p, line);
            sw_next(&p->lex);
            sw_expect_sym(p, ".");
            SwToken method = p->lex.t;
            if (p->classes[p->types[p->type_scope].ref].appkit_controller == SW_NATIVE_WINDOW &&
                !strcmp(method.text, "constrainFrameRect")) {
                sw_next(&p->lex);
                uint16_t obj = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), sw_read_slot(self->slots[0]), WIRE_NONE, WIRE_NONE, 0);
                return sw_window_constrain(p, obj, 1, line);
            }
            int parent = p->classes[p->types[p->type_scope].ref].view_parent;
            if (parent && !sw_view_update_name(method.text)) {
                SwClass *base = &p->classes[p->types[parent].ref];
                int index = sw_class_method_index(base, method.text);
                if (index >= 0 && !base->methods[index].is_getter) {
                    sw_next(&p->lex);
                    return sw_class_call_impl(p, base, &base->methods[index], sw_read_slot(self->slots[0]), 1, line);
                }
            }
            if (p->classes[p->types[p->type_scope].ref].appkit_controller == SW_VIEW_CONTROLLER) {
                if (strcmp(method.text, "viewDidAppear")) sw_die(line, "expected super.viewDidAppear()");
            }
            if (!strcmp(method.text, "isOpaque") || !strcmp(method.text, "isFlipped") ||
                !strcmp(method.text, "acceptsFirstResponder")) {
                sw_next(&p->lex);
                uint16_t obj = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), sw_read_slot(self->slots[0]), WIRE_NONE, WIRE_NONE, 0);
                uint16_t base = sw_view_parent(p, &p->classes[p->types[p->type_scope].ref]);
                uint16_t args[] = {sw_stack_buffer(p, 16), sw_objc_lookup(p, "sel_registerName", method.text)};
                sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), args[0], WIRE_NONE, obj, 0);
                sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), args[0], WIRE_NONE, base, 8);
                uint16_t flag = sw_call_import(p, cf_objc_extern("objc_msgSendSuper", 'B', "*@"), args, 2);
                return (SwVal){.type = SW_TYPE_BOOL, .n = 1, .w = {sw_actor_norm(flag, 1, true)}};
            }
            if (!sw_view_update_name(method.text) && p->classes[p->types[p->type_scope].ref].appkit_controller != SW_VIEW_CONTROLLER)
                sw_die(line, "unsupported NSView superclass method '%s'", method.text);
            sw_next(&p->lex);
            uint16_t obj = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), sw_read_slot(self->slots[0]), WIRE_NONE, WIRE_NONE, 0);
            return sw_view_update(p, obj, method.text, 1, line);
        }
        if (!strcmp(tok.text, "ObjectIdentifier") && !sw_find_var(p, tok.text) && !sw_func(p, tok.text)) {
            sw_next(&p->lex);
            sw_expect_sym(p, "(");
            SwVal object = sw_expr(p, 1);
            sw_expect_sym(p, ")");
            if (object.type < 0 || (!sw_is_class(p, object.type) && !sw_objc_kind(p->types[object.type].kind)))
                sw_die(line, "ObjectIdentifier requires a class instance");
            uint16_t identity = object.w[0];
            if (sw_is_class(p, object.type)) {
                SwClass *cd = &p->classes[p->types[object.type].ref];
                if (cd->view_dealloc || cd->url_protocol)
                    identity = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), identity, WIRE_NONE, WIRE_NONE, 0);
            }
            return (SwVal){.type = sw_named_type(p, "ObjectIdentifier"), .n = 1, .w = {identity}};
        }
        if (!strcmp(tok.text, "UnicodeScalar") && !sw_find_var(p, tok.text) && !sw_func(p, tok.text)) {
            sw_next(&p->lex);
            return sw_scalar_init(p, tok.line);
        }
        if (!strcmp(tok.text, "Unicode") && !sw_find_var(p, tok.text)) {
            sw_next(&p->lex);
            sw_expect_sym(p, ".");
            sw_expect_word(p, "Scalar");
            return sw_scalar_init(p, tok.line);
        }
        if (!strcmp(tok.text, "CommandLine") && !sw_find_var(p, tok.text) &&
            cf_target_darwin() && !(g_cf.cli_flags & CLI_VERILOG)) {
            sw_next(&p->lex);
            sw_expect_sym(p, ".");
            sw_expect_word(p, "arguments");
            return sw_command_line_arguments(p, line);
        }
        if (!sw_find_var(p, tok.text) && sw_dispatch_uptime_expr(p))
            return sw_dispatch_uptime(p, line);
        if (!sw_find_var(p, tok.text) && sw_environment_expr(p))
            return sw_process_environment(p, line);
        if (sw_locale_identifier_expr(p)) {
            uint16_t pool = sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPush", '@', ""), NULL, 0);
            uint16_t cls = sw_objc_lookup(p, "objc_getClass", "NSLocale");
            uint16_t locale = sw_objc_send(p, "NSLocale", "currentLocale", cls, NULL, 0);
            uint16_t name = sw_objc_send(p, NULL, "localeIdentifier", locale, NULL, 0);
            SwVal identifier = sw_nsstring_copy(p, name, SW_TYPE_STRING, line);
            sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPop", 'v', "@"), &pool, 1);
            return identifier;
        }
        if ((p->imports_darwin || p->imports_foundation) && !(g_cf.cli_flags & CLI_VERILOG) &&
            !strcmp(tok.text, "exit") && !sw_func(p, tok.text) && !sw_find_var(p, tok.text)) {
            sw_next(&p->lex);
            sw_expect_sym(p, "(");
            int i32 = sw_type_intern(p, SW_T_INT32, 0, 0);
            SwVal code = sw_convert(p, sw_typed_expr(p, i32), i32, line);
            sw_expect_sym(p, ")");
            CType status = {.base = TY_I32};
            sw_extern_call(p, "exit", (CType){.base = TY_VOID}, code.w, 1, &status, line);
            return sw_void_value();
        }
        if (p->imports_os && !strcmp(tok.text, "Logger") && !sw_find_var(p, tok.text))
            return sw_logger_init(p, line);
        if (p->imports_appkit && sw_is_id_start(tok.text[0]) && !sw_find_var(p, tok.text)) {
            int type = sw_named_type(p, tok.text);
            if (type >= 0 && (p->types[type].kind == SW_T_NS_PATH || p->types[type].kind == SW_T_NS_IMAGE)) {
                sw_next(&p->lex);
                return sw_drawing_init(p, type, line);
            }
        }
        if (p->imports_appkit && !strcmp(tok.text, "NSGraphicsContext") && !sw_find_var(p, tok.text)) {
            sw_next(&p->lex);
            sw_expect_sym(p, ".");
            sw_expect_word(p, "current");
            sw_load_framework(p, "/System/Library/Frameworks/AppKit.framework", line);
            uint16_t cls = sw_objc_lookup(p, "objc_getClass", "NSGraphicsContext");
            uint16_t obj = sw_objc_send(p, "NSGraphicsContext", "currentContext", cls, NULL, 0);
            sw_objc_reference(p, obj, 1);
            int type = sw_type_intern(p, SW_T_OPTIONAL, 0, sw_named_type(p, "NSGraphicsContext"));
            SwVal context = {.type = type, .n = 2, .w = {sw_compare(CC_NE, obj, sw_const(0)), obj}};
            sw_owned_result(p, context, line);
            return context;
        }
        if (p->imports_appkit && !strcmp(tok.text, "NSPasteboard") && !sw_find_var(p, tok.text)) {
            sw_next(&p->lex);
            if (!strcmp(p->lex.t.text, "(")) return sw_pasteboard(p, line);
            sw_expect_sym(p, ".");
            if (strcmp(p->lex.t.text, "PasteboardType")) return sw_pasteboard(p, line);
            sw_expect_word(p, "PasteboardType");
            return sw_string_key(p, line, SW_T_PASTEBOARD_TYPE);
        }
        if (p->imports_appkit && (!strcmp(tok.text, "NSBitmapImageRep") || !strcmp(tok.text, "NSFilePromiseReceiver")) &&
            !sw_find_var(p, tok.text)) {
            const char *selector = !strcmp(tok.text, "NSBitmapImageRep") ? "imageTypes" : "readableDraggedTypes";
            sw_next(&p->lex);
            sw_expect_sym(p, ".");
            sw_expect_word(p, selector);
            uint16_t pool = sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPush", '@', ""), NULL, 0);
            sw_load_framework(p, "/System/Library/Frameworks/AppKit.framework", line);
            uint16_t cls = sw_objc_lookup(p, "objc_getClass", tok.text);
            sw_require_objc(cls, line);
            uint16_t names = sw_objc_send(p, tok.text, selector, cls, NULL, 0);
            SwVal list = sw_copy_foundation_entries(p, names, WIRE_NONE, 0, line);
            sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPop", 'v', "@"), &pool, 1);
            return list;
        }
        if (p->imports_foundation && (!strcmp(tok.text, "NSAttributedString") || !strcmp(tok.text, "NSMutableAttributedString"))) {
            sw_next(&p->lex);
            if (!strcmp(tok.text, "NSAttributedString") && sw_accept_sym(p, ".")) {
                sw_expect_word(p, "Key");
                return sw_string_key(p, line, SW_T_ATTRIBUTE_KEY);
            }
            return sw_attributed_string(p, tok.text, line);
        }
        if (p->imports_foundation && !strcmp(tok.text, "NSHashTable") && !sw_gen_type_find(p, tok.text))
            return sw_hash_table(p, line);
        if (p->imports_foundation && !strcmp(tok.text, "NSMapTable") && !sw_gen_type_find(p, tok.text))
            return sw_map_table_init(p, line);
        if (p->imports_metalkit && !strcmp(tok.text, "MTKTextureLoader"))
            return sw_mtk_loader(p, line);
        if (p->imports_metal && (!strcmp(tok.text, "MTLCreateSystemDefaultDevice") ||
            !strcmp(tok.text, "MTLTextureDescriptor")) && !sw_find_var(p, tok.text) && !sw_func(p, tok.text))
            return sw_metal_factory(p, !strcmp(tok.text, "MTLCreateSystemDefaultDevice"), line);
        if (p->imports_coretext && !sw_find_var(p, tok.text) && !sw_func(p, tok.text)) {
            if (!strcmp(tok.text, "CTFontCopyAvailableTables") || !strcmp(tok.text, "CTFontGetSymbolicTraits") ||
                !strcmp(tok.text, "CTFontHasTable")) return sw_font_table_query(p, tok.text, line);
            if (!strcmp(tok.text, "CFArrayGetCount") || !strcmp(tok.text, "CFArrayGetValueAtIndex"))
                return sw_cf_array_query(p, !strcmp(tok.text, "CFArrayGetValueAtIndex"), line);
            static const struct { const char *name; uint32_t bits; } tags[] = {
                {"kCTFontTableSbix", 0x73626978}, {"kCTFontTableCBDT", 0x43424454},
                {"kCTFontTableCOLR", 0x434f4c52}, {"kCTFontTableSVG", 0x53564720}
            };
            for (unsigned i = 0; i < sizeof(tags) / sizeof(tags[0]); i++) {
                if (strcmp(tok.text, tags[i].name)) continue;
                sw_next(&p->lex);
                return (SwVal){.type = SW_TYPE_INT, .n = 1, .w = {sw_const(tags[i].bits)}};
            }
        }
        if (p->imports_corevideo && !(g_cf.cli_flags & CLI_VERILOG) &&
            (!strncmp(tok.text, "CVDisplayLink", 13) || !strcmp(tok.text, "kCVReturnSuccess") ||
             !strcmp(tok.text, "kCVReturnError")) && !sw_func(p, tok.text) && !sw_find_var(p, tok.text))
            return sw_display_link(p, tok.text, line);
        if (p->imports_quartzcore && (!strcmp(tok.text, "CALayer") || !strcmp(tok.text, "CAMetalLayer")) &&
            !sw_find_var(p, tok.text)) {
            sw_next(&p->lex);
            sw_expect_sym(p, "(");
            sw_expect_sym(p, ")");
            sw_load_framework(p, "/System/Library/Frameworks/QuartzCore.framework", line);
            uint16_t obj = sw_objc_new(p, tok.text);
            sw_require_objc(obj, line);
            SwVal layer = {.type = sw_named_type(p, tok.text), .n = 1, .w = {obj}};
            sw_owned_result(p, layer, line);
            return layer;
        }
        if (p->imports_quartzcore && !strcmp(tok.text, "CATransaction") && !sw_find_var(p, tok.text))
            return sw_ca_transaction(p, line);
        if (p->imports_foundation && cf_target_darwin() && (!strcmp(tok.text, "NSKeyedArchiver") ||
            !strcmp(tok.text, "NSKeyedUnarchiver")) && !sw_find_var(p, tok.text))
            return sw_coder_init(p, tok.text, line);
        if (p->imports_graphics && (tok.text[0] == 'C' || tok.text[0] == 'N') && !sw_find_var(p, tok.text)) {
            int geometry = sw_named_type(p, tok.text);
            if (sw_geometry_type(p, geometry)) {
                SwLexer look = p->lex;
                sw_next(&look);
                if (look.t.kind == SW_SYM && !strcmp(look.t.text, ".")) {
                    SwLexer member = look;
                    sw_next(&member);
                    if (member.t.kind == SW_ID && !strcmp(member.t.text, "zero")) {
                        p->lex = look;
                        return sw_geometry_zero(p, geometry);
                    }
                }
            }
        }
        if (p->imports_foundation && cf_target_darwin() && !strcmp(tok.text, "NSSelectorFromString") &&
            !sw_func(p, tok.text) && !sw_find_var(p, tok.text)) {
            sw_next(&p->lex);
            sw_expect_sym(p, "(");
            SwVal name = sw_convert(p, sw_expr(p, 1), SW_TYPE_STRING, line);
            sw_expect_sym(p, ")");
            uint16_t text = sw_nsstring_object(p, name, line);
            uint16_t sel = sw_call_import(p, cf_objc_extern("NSSelectorFromString", '*', "@"), &text, 1);
            sw_objc_reference(p, text, 0);
            return (SwVal){.type = sw_named_type(p, "Selector"), .n = 1, .w = {sel}};
        }
        if (p->imports_appkit && (!strcmp(tok.text, "NSMenuItem") || !strcmp(tok.text, "NSAlert")) && !sw_find_var(p, tok.text)) {
            sw_view_isolation(p, line);
            sw_next(&p->lex);
            sw_expect_sym(p, "(");
            sw_expect_sym(p, ")");
            sw_load_framework(p, "/System/Library/Frameworks/AppKit.framework", line);
            uint16_t cls = sw_objc_lookup(p, "objc_getClass", tok.text);
            uint16_t obj = sw_objc_send(p, tok.text, "new", cls, NULL, 0);
            sw_require_objc(obj, line);
            SwVal result = {.type = sw_named_type(p, tok.text), .n = 1, .w = {obj}};
            sw_owned_result(p, result, line);
            return result;
        }
        if (p->imports_appkit && !strcmp(tok.text, "NSCursor") && !sw_find_var(p, tok.text)) {
            sw_next(&p->lex);
            return sw_cursor_factory(p, line);
        }
        if (p->imports_appkit && !strcmp(tok.text, "NSEvent") && !sw_find_var(p, tok.text)) {
            SwLexer look = p->lex;
            sw_next(&look);
            if (strcmp(look.t.text, ".")) sw_die(line, "expected NSEvent member");
            sw_next(&look);
            if (strcmp(look.t.text, "ModifierFlags") && strcmp(look.t.text, "Phase")) return sw_key_event(p, line);
        }
        if (p->imports_appkit && (!strcmp(tok.text, "NSView") || !strcmp(tok.text, "NSVisualEffectView") || !strcmp(tok.text, "NSScroller") || !strcmp(tok.text, "NSTextView") || !strcmp(tok.text, "NSButton") || !strcmp(tok.text, "NSSplitView")) && !sw_find_var(p, tok.text)) {
            sw_next(&p->lex);
            return sw_view_init(p, tok.text, line);
        }
        if (p->imports_appkit && (!strcmp(tok.text, "NSColor") || !strcmp(tok.text, "NSFont")) &&
            !sw_find_var(p, tok.text)) return sw_appkit_factory(p, tok.text, line);
        if (p->imports_coretext && !strcmp(tok.text, "CTFontGetSize") && !sw_func(p, tok.text)) {
            sw_next(&p->lex);
            sw_expect_sym(p, "(");
            SwVal font = sw_convert(p, sw_expr(p, 1), sw_named_type(p, "CTFont"), line);
            sw_expect_sym(p, ")");
            return sw_appkit_property(p, font, "pointSize", line);
        }
        if (p->imports_coretext && !strcmp(tok.text, "CTFontManagerRegisterFontsForURL") &&
            !sw_find_var(p, tok.text) && !sw_func(p, tok.text))
            return sw_register_fonts(p, line);
        if (p->imports_foundation && !strcmp(tok.text, "Bundle") && !sw_find_var(p, tok.text))
            return sw_main_bundle(p, line);
        if (p->imports_uniform_types && !strcmp(tok.text, "UTType") && !sw_find_var(p, tok.text)) {
            sw_next(&p->lex);
            sw_expect_sym(p, "(");
            int mime = !strcmp(p->lex.t.text, "mimeType");
            if (mime) sw_foundation_label(p, "mimeType");
            SwVal input = sw_convert(p, sw_expr(p, 1), SW_TYPE_STRING, line);
            sw_expect_sym(p, ")");
            return sw_uniform_type(p, input, mime, 0, line);
        }
        int singleton = sw_native_singleton_type(p);
        if (singleton >= 0) {
            uint16_t ref = sw_system_singleton(p, p->types[singleton].kind, line);
            return (SwVal){.type = singleton, .n = 1, .w = {ref}};
        }
        if (p->imports_security && !strcmp(tok.text, "SecRandomCopyBytes"))
            return sw_random_bytes(p, line);
        if (!strcmp(tok.text, "true") || !strcmp(tok.text, "false")) {
            sw_next(&p->lex);
            SwVal v;
            memset(&v, 0, sizeof(v));
            v.type = SW_TYPE_BOOL;
            v.n = 1;
            v.w[0] = sw_const(!strcmp(tok.text, "true") ? 1 : 0);
            return v;
        }
        if (!strcmp(tok.text, "nil")) {
            sw_next(&p->lex);
            SwVal v;
            memset(&v, 0, sizeof(v));
            v.type = -1;
            v.n = 1;
            v.w[0] = sw_const(0);
            return v;
        }
        sw_next(&p->lex);
        if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, ".") && !sw_find_var(p, tok.text)) {
            SwLexer look = p->lex;
            sw_next(&look);
            if (look.t.kind == SW_ID && !strcmp(look.t.text, "self")) {
                int concrete = sw_active_type(p, tok.text);
                if (concrete < 0) concrete = sw_type_lookup(p, tok.text, line);
                sw_next(&look);
                p->lex = look;
                if (sw_is_class(p, concrete) && p->classes[p->types[concrete].ref].url_protocol &&
                    cf_target_darwin() && !(g_cf.cli_flags & CLI_VERILOG)) {
                    SwClass *cd = &p->classes[p->types[concrete].ref];
                    cd->url_line = line;
                    return (SwVal){.type = sw_type_intern(p, SW_T_URL_PROTOCOL_CLASS, 0, 0),
                                   .n = 1, .w = {sw_url_class(p, cd, line)}};
                }
                return (SwVal){.type = sw_type_intern(p, SW_T_METATYPE, 0, concrete),
                               .n = 1, .w = {sw_const(concrete)}};
            }
        }
        if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "<") &&
            sw_generic(p, tok.text) && !sw_find_var(p, tok.text))
            sw_die(tok.line, "explicit generic arguments are not in the S8a subset");
        if (!strcmp(tok.text, "Unmanaged") && !sw_find_var(p, tok.text) && !sw_class_find(p, tok.text))
            return sw_unmanaged_init(p, line);
        if (!strcmp(tok.text, "withExtendedLifetime") && !sw_func(p, tok.text) && !sw_find_var(p, tok.text))
            return sw_extended_lifetime(p, line);
        if (cf_target_darwin() && !strcmp(tok.text, "withThrowingTaskGroup") && !sw_func(p, tok.text))
            return sw_deadline_group(p, line);
        if (cf_target_darwin() && !strcmp(tok.text, "Task") && !sw_find_var(p, "Task") &&
            !sw_func(p, "Task") && sw_accept_sym(p, ".")) return sw_current_task(p, line);
        if (!strcmp(tok.text, "Task") && cf_target_darwin() && !sw_find_var(p, "Task") &&
            !sw_func(p, "Task") && p->lex.t.kind == SW_SYM &&
            (!strcmp(p->lex.t.text, "{") || !strcmp(p->lex.t.text, "<")))
            return sw_make_task(p, line);
        if (!strcmp(tok.text, "isKnownUniquelyReferenced") && !sw_func(p, tok.text) &&
            !sw_find_var(p, tok.text)) {
            sw_expect_sym(p, "(");
            sw_expect_sym(p, "&");
            SwVal ref = sw_expr(p, 1);
            sw_expect_sym(p, ")");
            if (!ref.lv_mem && (!ref.lv_var || (!ref.lv_var->is_var &&
                !(p->in_mutating_method && !strcmp(ref.lv_var->name, "self")))))
                sw_die(line, "uniqueness requires mutable storage");
            int optional = sw_is_optional(p, ref.type);
            int type = optional ? p->types[ref.type].inner : ref.type;
            if (!sw_is_class(p, type)) sw_die(line, "uniqueness requires a class reference");
            SwClass *cd = &p->classes[p->types[type].ref];
            if (cd->nsobject || cd->view_dealloc || cd->url_protocol || !cd->deinit.name[0])
                return (SwVal){.type = SW_TYPE_BOOL, .n = 1, .w = {sw_const(0)}};
            uint16_t object = ref.w[optional];
            unsigned slot = sw_new_slot(p->core);
            uint32_t done = cf_new_label(line);
            sw_write_slot(slot, sw_const(0));
            if (optional) sw_node(OP_BRZ, 0, 0, ref.w[0], WIRE_NONE, WIRE_NONE, done);
            uint16_t count = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), object, WIRE_NONE, WIRE_NONE,
                                     cd->total_nvals * 8);
            sw_write_slot(slot, sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, count, sw_const(1), WIRE_NONE, 0));
            sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
            return (SwVal){.type = SW_TYPE_BOOL, .n = 1, .w = {sw_read_slot(slot)}};
        }
        if (!strcmp(tok.text, "zip") && !sw_func(p, "zip") && !sw_find_var(p, "zip"))
            return sw_zip_predicate(p, line);
        if (!strcmp(tok.text, "Dictionary") && !sw_find_var(p, tok.text) &&
            !sw_func(p, tok.text) && sw_accept_sym(p, "("))
            return sw_dictionary_pairs(p, line);
        if (!strcmp(tok.text, "Set") && !sw_find_var(p, "Set") && !sw_func(p, "Set")) {
            int type = -1;
            if (sw_accept_sym(p, "<")) {
                type = sw_set_type(p, sw_parse_type(p), line);
                sw_expect_sym(p, ">");
            }
            sw_expect_sym(p, "(");
            SwVal array = {.type = SW_TYPE_EMPTY_ARRAY};
            if (!sw_accept_sym(p, ")")) {
                array = sw_expr(p, 1);
                sw_expect_sym(p, ")");
            }
            return sw_make_set(p, type, array, line);
        }
        if ((!strcmp(tok.text, "AsyncStream") || !strcmp(tok.text, "AsyncThrowingStream")) &&
            !sw_find_var(p, tok.text))
            return sw_make_stream(p, !strcmp(tok.text, "AsyncThrowingStream"), line);
        if (p->imports_foundation && !strcmp(tok.text, "CharacterSet") && !sw_find_var(p, tok.text)) {
            if (!sw_accept_sym(p, "(")) return sw_character_set_contains(p, line);
            sw_foundation_label(p, "charactersIn");
            SwVal characters = sw_convert(p, sw_expr(p, 1), SW_TYPE_STRING, line);
            sw_expect_sym(p, ")");
            characters = sw_copy_aggregate_field(p, characters, SW_TYPE_STRING, line);
            characters.type = sw_type_intern(p, SW_T_CHARACTER_SET, 0, 0);
            return characters;
        }
        /* Immutable dictionary storage is already a snapshot for iteration. */
        if (!strcmp(tok.text, "Array") && sw_accept_sym(p, "(")) {
            SwVal values = sw_expr(p, 1);
            sw_expect_sym(p, ")");
            if (sw_is_string(p, values.type) || (values.type >= 0 && p->types[values.type].kind == SW_T_SUBSTRING))
                return sw_array_transform(p, sw_materialize_field_payload(p, values, values.type, line), SW_COLLECT, line);
            if (values.type >= 0 && p->types[values.type].kind == SW_T_UTF8) {
                int byte = sw_type_intern(p, SW_T_UINT8, 0, 0);
                return sw_materialize_field_payload(p, values, sw_array_type(p, byte, line), line);
            }
            if (values.type >= 0 && p->types[values.type].kind == SW_T_SCALAR_VIEW)
                return (SwVal){.type = sw_type_intern(p, SW_T_SCALAR_ARRAY, 0, 0),
                               .n = 2, .w = {values.w[0], values.w[1]}};
            if (values.type >= 0 && p->types[values.type].kind == SW_T_REVERSED_ARRAY)
                return sw_collect_view(p, values, line);
            if (values.type >= 0 && p->types[values.type].kind == SW_T_VALUE_SLICE)
                return sw_rebase_slice(p, values, line);
            if (values.type >= 0 && (sw_is_array(p, values.type) || p->types[values.type].kind == SW_T_VALUE_ARRAY))
                return (SwVal){.type = values.type, .n = 2, .w = {values.w[0], values.w[1]}};
            if (values.type >= 0 && p->types[values.type].kind == SW_T_SET) {
                int elem = p->types[values.type].inner;
                return (SwVal){.type = sw_array_type(p, elem, line), .n = 2,
                               .w = {values.w[0], values.w[1]}};
            }
            if (values.type >= 0 && (p->types[values.type].kind == SW_T_KEYS || p->types[values.type].kind == SW_T_VALUES))
                return sw_collect_view(p, values, line);
            sw_die(line, "unsupported sequence for Array conversion");
        }
        if (!strcmp(tok.text, "Substring") && !sw_find_var(p, "Substring") && sw_accept_sym(p, "(")) {
            SwVal text;
            if (sw_accept_sym(p, ")")) text = sw_string_value(p, "", 0, line);
            else {
                text = sw_expr(p, 1);
                sw_expect_sym(p, ")");
            }
            if (!sw_is_string(p, text.type) && (text.type < 0 || p->types[text.type].kind != SW_T_SUBSTRING))
                sw_die(line, "Substring requires a String or Substring");
            int type = sw_type_intern(p, SW_T_SUBSTRING, 0, 0);
            return sw_materialize_field_payload(p, text, type, line);
        }
        /* S7d: String(Int) decimal conversion. */
        if (!strcmp(tok.text, "String") && p->lex.t.kind == SW_SYM &&
            !strcmp(p->lex.t.text, "(") && !sw_find_var(p, "String")) {
            int sline = p->lex.t.line;
            SwLexer look = p->lex;
            sw_next(&look);
            if (p->imports_foundation && look.t.kind == SW_ID && !strcmp(look.t.text, "cString")) {
                p->lex = look;
                sw_foundation_label(p, "cString");
                SwVal value = sw_expr(p, 1);
                sw_expect_sym(p, ")");
                if (value.type >= 0 && p->types[value.type].kind == SW_T_C_POINTER &&
                    p->types[p->types[value.type].inner].kind == SW_T_UINT8) {
                    CType ptr = {.base = TY_VOID, .ptr_depth = 1};
                    uint16_t len = sw_extern_call(p, "strlen", (CType){.base = TY_I64}, value.w, 1, &ptr, line);
                    sw_index_check(sw_compare(CC_LS, len, sw_const(p->string_limit)), line);
                    uint16_t dst = sw_field_arena_alloc_words(p, len, line);
                    sw_unpack_bytes(p, dst, value.w[0], len, line);
                    return (SwVal){.type = SW_TYPE_STRING, .n = 2, .w = {dst, len}};
                }
                if (value.type < 0 || p->types[value.type].kind != SW_T_FS_PATH)
                    sw_die(line, "expected a byte pointer or file system representation");
                return (SwVal){.type = SW_TYPE_STRING, .n = 2, .w = {value.w[0], value.w[1]}};
            }
            if (p->imports_foundation && look.t.kind == SW_ID && !strcmp(look.t.text, "format")) {
                p->lex = look;
                return sw_numeric_format(p, sline);
            }
            if (p->imports_foundation && look.t.kind == SW_ID &&
                (!strcmp(look.t.text, "contentsOf") || !strcmp(look.t.text, "contentsOfFile"))) {
                p->lex = look;
                return sw_data_file(p, NULL, 1, sline);
            }
            if (p->imports_foundation && look.t.kind == SW_ID && !strcmp(look.t.text, "data")) {
                sw_next(&look);
                if (look.t.kind == SW_SYM && !strcmp(look.t.text, ":")) {
                    p->lex = look;
                    sw_next(&p->lex);
                    SwVal data = sw_expr(p, 1);
                    if (data.type < 0 || p->types[data.type].kind != SW_T_DATA) sw_die(sline, "expected Data");
                    sw_expect_sym(p, ",");
                    sw_expect_word(p, "encoding");
                    sw_expect_sym(p, ":");
                    sw_expect_sym(p, ".");
                    sw_expect_word(p, "utf8");
                    sw_expect_sym(p, ")");
                    /* Validate with Foundation and keep the original UTF-8 bytes. */
                    uint16_t object = sw_nsstring_object(p, data, sline);
                    uint16_t valid = sw_compare(CC_NE, object, sw_const(0));
                    sw_objc_send(p, NULL, "release", object, NULL, 0);
                    return (SwVal){.type = sw_type_intern(p, SW_T_OPTIONAL, 0, SW_TYPE_STRING),
                                   .n = 3, .w = {valid, data.w[0], data.w[1]}};
                }
            }
            if (look.t.kind == SW_ID && !strcmp(look.t.text, "decoding")) {
                p->lex = look;
                return sw_decode_utf8_view(p, sline);
            }
            SwVal args[64];
            unsigned nargs = 0;
            char labels[16][48];
            sw_labeled_args(p, args, &nargs, sline, labels);
            if (nargs == 2 && !strcmp(labels[0], "repeating") && !strcmp(labels[1], "count"))
                return sw_string_repeat(p, args[0], args[1], sline);
            if (nargs != 1)
                sw_die(sline, "String(...) expects 1 argument, got %u", nargs);
            if (args[0].type >= 0 && (args[0].type == SW_TYPE_STRING ||
                                      p->types[args[0].type].kind == SW_T_SCALAR ||
                                      p->types[args[0].type].kind == SW_T_SCALAR_VIEW ||
                                      p->types[args[0].type].kind == SW_T_SCALAR_ARRAY ||
                                      p->types[args[0].type].kind == SW_T_SCALAR_SLICE ||
                                      p->types[args[0].type].kind == SW_T_SUBSTRING ||
                                      p->types[args[0].type].kind == SW_T_CHARACTER))
                return (SwVal){.type = SW_TYPE_STRING, .n = 2, .w = {args[0].w[0], args[0].w[1]}};
            if (args[0].type == SW_TYPE_DOUBLE && cf_target_darwin() && !(g_cf.cli_flags & CLI_VERILOG))
                return sw_double_string(p, args[0], sline);
            if (sw_fixed_integer(p, args[0].type)) return sw_stringify(p, args[0], sline);
            SwVal v = sw_convert(p, args[0], SW_TYPE_INT, sline);
            uint16_t w = sw_int_wire(p, v, "String(...)", sline);
            return sw_int_to_string(p, w, 0, sline);
        }
        if (!strcmp(tok.text, "Duration") && !sw_find_var(p, tok.text)) return sw_duration(p, line);
        if (cf_target_darwin() && !strcmp(tok.text, "ContinuousClock")) {
            if (sw_accept_sym(p, "(")) {
                sw_expect_sym(p, ")");
                return (SwVal){.type = sw_type_intern(p, SW_T_CLOCK, 0, 0), .n = 1, .w = {sw_const(0)}};
            }
            sw_expect_sym(p, ".");
            if (p->lex.t.kind != SW_ID || strcmp(p->lex.t.text, "now"))
                sw_die(line, "expected ContinuousClock.now");
            sw_next(&p->lex);
            return sw_clock_now(p, line);
        }
        if ((p->imports_foundation || p->imports_dispatch) && !strcmp(tok.text, "DispatchSource") && !sw_find_var(p, tok.text))
            return sw_timer_new(p, line);
        if ((p->imports_foundation || p->imports_dispatch) && !sw_find_var(p, tok.text)) {
            int type = sw_named_type(p, tok.text);
            if (type >= 0 && p->types[type].kind == SW_T_WORK_ITEM) return sw_dispatch_item(p, type, line);
            if (type >= 0 && p->types[type].kind == SW_T_QUEUE) return sw_queue_new(p, line);
        }
        if (!strcmp(tok.text, "Hasher") && !sw_find_var(p, tok.text) && sw_accept_sym(p, "(")) {
            sw_expect_sym(p, ")");
            return (SwVal){.type = sw_type_intern(p, SW_T_HASHER, 0, 0), .n = 1,
                           .w = {sw_const(-3750763034362895579LL)}};
        }
        if (p->imports_foundation && !strcmp(tok.text, "NSRegularExpression") && !sw_find_var(p, tok.text))
            return sw_foundation_regex(p, NULL, line);
        if (p->imports_foundation && !strcmp(tok.text, "Process") && !sw_find_var(p, tok.text))
            return sw_foundation_new(p, SW_T_PROCESS, line);
        if (p->imports_foundation && !strcmp(tok.text, "Pipe") && !sw_find_var(p, tok.text))
            return sw_foundation_new(p, SW_T_PIPE, line);
        if (p->imports_foundation && !strcmp(tok.text, "Locale") && sw_accept_sym(p, "(")) {
            sw_foundation_label(p, "identifier");
            SwVal identifier = sw_convert(p, sw_expr(p, 1), SW_TYPE_STRING, line);
            sw_expect_sym(p, ")");
            uint16_t cls = sw_objc_lookup(p, "objc_getClass", "NSLocale");
            uint16_t obj = sw_objc_send(p, "NSObject", "alloc", cls, NULL, 0);
            uint16_t text = sw_nsstring_object(p, identifier, line);
            obj = sw_objc_send(p, NULL, "initWithLocaleIdentifier:", obj, &text, 1);
            sw_objc_reference(p, text, 0);
            SwVal result = {.type = sw_type_intern(p, SW_T_LOCALE, 0, 0), .n = 1, .w = {obj}};
            sw_owned_result(p, result, line);
            return result;
        }
        if (p->imports_foundation && (!strcmp(tok.text, "ceil") || !strcmp(tok.text, "floor")) &&
            !sw_find_var(p, tok.text) && sw_accept_sym(p, "(")) {
            SwVal arg = sw_typed_expr(p, SW_TYPE_DOUBLE);
            sw_expect_sym(p, ")");
            int type = arg.type == SW_TYPE_FLOAT ? SW_TYPE_FLOAT : SW_TYPE_DOUBLE;
            arg = sw_convert(p, arg, type, line);
            return sw_round_fp(p, arg, tok.text, 0, line);
        }
        if (p->imports_notifications && !strcmp(tok.text, "UNMutableNotificationContent") && !sw_find_var(p, tok.text))
            return sw_foundation_new(p, SW_T_NOTIFICATION_CONTENT, line);
        if (p->imports_foundation && cf_target_darwin() && !(g_cf.cli_flags & CLI_VERILOG) &&
            !strcmp(tok.text, "ISO8601DateFormatter") && !sw_find_var(p, tok.text)) {
            sw_expect_sym(p, "(");
            sw_expect_sym(p, ")");
            SwVal fmt = {.type = sw_named_type(p, tok.text), .n = 1, .w = {sw_objc_new(p, "NSISO8601DateFormatter")}};
            sw_owned_result(p, fmt, line);
            return fmt;
        }
        if (p->imports_foundation && !strcmp(tok.text, "DateFormatter") && !sw_find_var(p, tok.text))
            return sw_foundation_new(p, SW_T_DATE_FORMATTER, line);
        if (p->imports_notifications && !strcmp(tok.text, "UNCalendarNotificationTrigger") && !sw_find_var(p, tok.text))
            return sw_calendar_trigger(p, line);
        if (p->imports_foundation && !strcmp(tok.text, "TimeZone") && !sw_find_var(p, tok.text))
            return sw_fixed_zone(p, line);
        if (p->imports_foundation && !strcmp(tok.text, "DateComponents") && !sw_find_var(p, tok.text))
            return sw_date_components(p, line);
        if (p->imports_foundation && !strcmp(tok.text, "Calendar") && !sw_find_var(p, tok.text)) {
            if (sw_accept_sym(p, "(")) return sw_gregorian_calendar(p, line);
            sw_expect_sym(p, ".");
            if (strcmp(p->lex.t.text, "current")) sw_die(line, "expected Calendar.current");
            sw_next(&p->lex);
            return sw_current_calendar(p, line);
        }
        if (p->imports_foundation && !strcmp(tok.text, "Range") && !sw_find_var(p, "Range") &&
            p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "(") && cf_target_darwin())
            return sw_range_from_nsrange(p, line);
        if (p->imports_foundation && !strcmp(tok.text, "Date") && !sw_find_var(p, "Date")) {
            SwLexer look = p->lex;
            if (look.t.kind == SW_SYM && !strcmp(look.t.text, ".")) {
                sw_next(&look);
                if (look.t.kind == SW_ID && !strcmp(look.t.text, "ISO8601FormatStyle")) {
                    p->lex = look;
                    sw_next(&p->lex);
                    return sw_iso_style(p, line);
                }
            }
            return sw_date_init(p, line);
        }
        if (p->imports_foundation && !strcmp(tok.text, "NSNull") && sw_accept_sym(p, "(")) {
            sw_expect_sym(p, ")");
            return (SwVal){.type = sw_type_intern(p, SW_T_NSNULL, 0, 0),
                           .n = 1, .w = {sw_const(0)}};
        }
        if (p->imports_foundation && cf_target_darwin() && !strcmp(tok.text, "JSONSerialization"))
            return sw_json_serialization(p, line);
        if (p->imports_foundation && !strcmp(tok.text, "JSONDecoder") && sw_accept_sym(p, "(")) {
            sw_expect_sym(p, ")");
            uint16_t config = sw_const(0);
            if (p->json_custom_dates || p->json_user_info) {
                int count = p->json_user_info ? 3 : 1;
                config = sw_field_arena_alloc_words(p, sw_const(count), line);
                for (int j = 0; j < count; j++) sw_node(OP_MEM_ST, 0, MEM_I64, config, WIRE_NONE, sw_const(0), 8*j);
            }
            return (SwVal){.type = sw_type_intern(p, SW_T_JSON_DECODER, 0, 0), .n = 1, .w = {config}};
        }
        if (p->imports_foundation && !strcmp(tok.text, "JSONEncoder") && sw_accept_sym(p, "(")) {
            sw_expect_sym(p, ")");
            return sw_new_json_encoder(p, line);
        }
        if (p->imports_foundation && !strcmp(tok.text, "InputStream") && !sw_find_var(p, tok.text)) {
            sw_expect_sym(p, "(");
            sw_foundation_label(p, "data");
            SwVal data = sw_convert(p, sw_expr(p, 1), sw_type_intern(p, SW_T_DATA, 0, 0), line);
            sw_expect_sym(p, ")");
            uint16_t cls = sw_objc_lookup(p, "objc_getClass", "NSInputStream");
            uint16_t raw = sw_nsdata_object(p, data, line);
            uint16_t obj = sw_objc_send(p, "NSInputStream", "inputStreamWithData:", cls, &raw, 1);
            return (SwVal){.type = sw_type_intern(p, SW_T_INPUT_STREAM, 0, 0), .n = 1, .w = {obj}};
        }
        if (p->imports_foundation && !strcmp(tok.text, "FileHandle") && !sw_find_var(p, tok.text))
            return sw_file_handle(p, line);
        if (p->imports_foundation && !strcmp(tok.text, "Data") && sw_accept_sym(p, "(")) {
            if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "contentsOf"))
                return sw_data_file(p, NULL, 0, line);
            if (cf_target_darwin() && p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "base64Encoded"))
                return sw_base64_data(p, line);
            int data = sw_type_intern(p, SW_T_DATA, 0, 0);
            SwLexer label = p->lex;
            if (label.t.kind == SW_ID && !strcmp(label.t.text, "bytes")) sw_next(&label);
            if (label.t.kind == SW_SYM && !strcmp(label.t.text, ":")) {
                sw_foundation_label(p, "bytes");
                SwVal ptr = sw_expr(p, 1);
                if (ptr.type < 0 || (p->types[ptr.type].kind != SW_T_RAW_POINTER &&
                                     p->types[ptr.type].kind != SW_T_C_POINTER))
                    sw_die(line, "Data(bytes:count:) requires a pointer");
                sw_expect_sym(p, ",");
                sw_foundation_label(p, "count");
                SwVal count = sw_convert(p, sw_expr(p, 1), SW_TYPE_INT, line);
                sw_expect_sym(p, ")");
                /* Native callback storage may be reused immediately on return. */
                uint16_t dst = sw_byte_storage(p, count.w[0], line);
                sw_unpack_bytes(p, dst, ptr.w[0], count.w[0], line);
                return (SwVal){.type = data, .n = 2, .w = {dst, count.w[0]}};
            }
            if (sw_accept_sym(p, ")"))
                return (SwVal){.type = data, .n = 2, .w = {sw_const(0), sw_const(0)}};
            SwVal bytes = sw_expr(p, 1);
            sw_expect_sym(p, ")");
            if (bytes.type == data)
                return (SwVal){.type = data, .n = 2, .w = {bytes.w[0], bytes.w[1]}};
            if (bytes.type < 0 || p->types[bytes.type].kind != SW_T_UTF8)
                sw_die(line, "Data requires a String UTF-8 view");
            return sw_materialize_field_payload(p, bytes, data, line);
        }
        if (p->imports_foundation && cf_target_darwin() && !strcmp(tok.text, "CocoaError")) {
            if (!sw_accept_sym(p, "(")) return sw_cocoa_error_code(p, line);
            int type = sw_type_intern(p, SW_T_COCOA_CODE, 0, 0);
            SwVal code = sw_convert(p, sw_typed_expr(p, type), type, line);
            sw_expect_sym(p, ")");
            return (SwVal){.type = sw_type_intern(p, SW_T_COCOA_ERROR, 0, 0), .n = 1, .w = {code.w[0]}};
        }
        if (p->imports_foundation && cf_target_darwin() && !strcmp(tok.text, "URLError"))
            return sw_foundation_error(p, 1, line);
        if (p->imports_foundation && cf_target_darwin() && !strcmp(tok.text, "NSError"))
            return sw_foundation_error(p, 0, line);
        if (p->imports_foundation && cf_target_darwin() && !strcmp(tok.text, "HTTPURLResponse") && sw_accept_sym(p, "("))
            return sw_http_response(p, line);
        if (p->imports_foundation && !strcmp(tok.text, "URLResponse") && sw_accept_sym(p, "("))
            return sw_objc_kind(SW_T_URL_RESPONSE) ? sw_native_response(p, line) : sw_url_response(p, line);
        if (p->imports_foundation && cf_target_darwin() && !strcmp(tok.text, "URLSession") && sw_accept_sym(p, "("))
            return sw_session_init(p, line);
        if (p->imports_foundation && cf_target_darwin() && !strcmp(tok.text, "URLSessionConfiguration") && sw_accept_sym(p, ".")) {
            const char *name = p->lex.t.text;
            const char *sel = !strcmp(name, "ephemeral") ? "ephemeralSessionConfiguration" :
                              !strcmp(name, "default") ? "defaultSessionConfiguration" : NULL;
            if (!sel) sw_die(line, "unsupported URLSessionConfiguration member '%s'", name);
            sw_next(&p->lex);
            uint16_t cls = sw_objc_lookup(p, "objc_getClass", "NSURLSessionConfiguration");
            uint16_t obj = sw_objc_send(p, "NSURLSessionConfiguration", sel, cls, NULL, 0);
            return (SwVal){.type = sw_type_intern(p, SW_T_SESSION_CONFIGURATION, 0, 0), .n = 1, .w = {obj}};
        }
        if (p->imports_foundation && !strcmp(tok.text, "URLRequest") && sw_accept_sym(p, "(")) {
            if (p->lex.t.kind != SW_ID || strcmp(p->lex.t.text, "url")) sw_die(line, "expected URLRequest(url:)");
            sw_next(&p->lex);
            sw_expect_sym(p, ":");
            SwVal url = sw_expr(p, 1);
            if (sw_objc_kind(SW_T_URL_REQUEST)) return sw_request_init(p, url, line);
            sw_expect_sym(p, ")");
            if (url.type < 0 || p->types[url.type].kind != SW_T_URL) sw_die(line, "URLRequest requires a URL");
            url.type = sw_type_intern(p, SW_T_URL_REQUEST, 0, 0);
            return url;
        }
        if (p->imports_foundation && !strcmp(tok.text, "NSHomeDirectory") && sw_accept_sym(p, "(")) {
            sw_expect_sym(p, ")");
            return sw_home_directory(p, line);
        }
        if (p->imports_foundation && !strcmp(tok.text, "URLComponents") && sw_accept_sym(p, "("))
            return sw_components_init(p, line);
        if (p->imports_foundation && !strcmp(tok.text, "URL") && sw_accept_sym(p, "(")) {
            if (cf_target_darwin() && p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "string")) {
                sw_next(&p->lex);
                sw_expect_sym(p, ":");
                SwVal text = sw_convert(p, sw_expr(p, 1), SW_TYPE_STRING, line);
                SwVal base = {.type = SW_TYPE_NIL};
                if (sw_accept_sym(p, ",")) {
                    sw_foundation_label(p, "relativeTo");
                    base = sw_expr(p, 1);
                }
                sw_expect_sym(p, ")");
                uint16_t pool = sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPush", '@', ""), NULL, 0);
                uint16_t str = sw_nsstring_object(p, text, line);
                SwVal parsed;
                if (base.type == SW_TYPE_NIL) parsed = sw_parse_url_object(p, str, line);
                else {
                    uint16_t cls = sw_objc_lookup(p, "objc_getClass", "NSURL");
                    uint16_t args[] = {str, sw_nullable_url(p, base, line)};
                    uint16_t obj = sw_objc_send(p, "NSURL", "URLWithString:relativeToURL:", cls, args, 2);
                    parsed = sw_optional_url_snapshot(p, obj, line);
                }
                sw_objc_reference(p, str, 0);
                sw_call_import(p, cf_objc_extern("objc_autoreleasePoolPop", 'v', "@"), &pool, 1);
                return parsed;
            }
            return sw_file_url(p, line);
        }
        if (p->imports_foundation && !strcmp(tok.text, "CodingUserInfoKey") && sw_accept_sym(p, "(")) {
            if (p->lex.t.kind != SW_ID || strcmp(p->lex.t.text, "rawValue"))
                sw_die(line, "CodingUserInfoKey requires rawValue:");
            sw_next(&p->lex);
            sw_expect_sym(p, ":");
            SwVal raw = sw_convert(p, sw_expr(p, 1), SW_TYPE_STRING, line);
            sw_expect_sym(p, ")");
            raw = sw_copy_aggregate_field(p, raw, SW_TYPE_STRING, line);
            int key = sw_named_type(p, tok.text);
            int opt = sw_type_intern(p, SW_T_OPTIONAL, 0, key);
            return (SwVal){.type = opt, .n = 3, .w = {sw_const(1), raw.w[0], raw.w[1]}};
        }
        if (!strcmp(tok.text, "withUnsafeBytes") && !sw_find_var(p, tok.text) && sw_accept_sym(p, "(")) {
            sw_expect_word(p, "of");
            sw_expect_sym(p, ":");
            SwVal value = sw_expr(p, 1);
            if (value.type < 0 || (value.type != SW_TYPE_INT && p->types[value.type].kind != SW_T_INT64 &&
                p->types[value.type].kind != SW_T_UINT64)) sw_die(line, "expected a 64-bit integer");
            sw_expect_sym(p, ",");
            sw_expect_word(p, "Array");
            sw_expect_sym(p, ".");
            sw_expect_word(p, "init");
            sw_expect_sym(p, ")");
            /* Array.init copies the bytes before the temporary expires. */
            uint16_t storage = sw_stack_buffer(p, 8);
            sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), storage, WIRE_NONE, value.w[0], 0);
            uint16_t count = sw_const(8);
            uint16_t base = sw_field_arena_alloc_words(p, count, line);
            sw_unpack_bytes(p, base, storage, count, line);
            int type = sw_array_type(p, sw_type_intern(p, SW_T_UINT8, 0, 0), line);
            return (SwVal){.type = type, .n = 2, .w = {base, count}};
        }
        if (p->imports_foundation && !strcmp(tok.text, "UUID") && sw_accept_sym(p, "(")) {
            if (sw_accept_sym(p, ")")) return sw_make_uuid(p, line);
            if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "uuid")) {
                sw_next(&p->lex);
                sw_expect_sym(p, ":");
                sw_expect_sym(p, "(");
                uint16_t bytes = sw_stack_buffer(p, 16);
                int byte = sw_type_intern(p, SW_T_UINT8, 0, 0);
                for (int j = 0; j < 16; j++) {
                    if (j) sw_expect_sym(p, ",");
                    SwVal value = sw_convert(p, sw_expr(p, 1), byte, line);
                    sw_node(OP_MEM_ST, 0, MEM_AUX(MEM_U8, 0), bytes, WIRE_NONE, value.w[0], j);
                }
                sw_expect_sym(p, ")");
                sw_expect_sym(p, ")");
                SwVal uuid = {.type = sw_type_intern(p, SW_T_UUID, 0, 0), .n = 2};
                for (int j = 0; j < 2; j++)
                    uuid.w[j] = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), bytes, WIRE_NONE, WIRE_NONE, 8*j);
                return uuid;
            }
            sw_expect_word(p, "uuidString");
            sw_expect_sym(p, ":");
            SwVal text = sw_expr(p, 1);
            sw_expect_sym(p, ")");
            return sw_parse_uuid(p, text, line);
        }
        if (p->imports_foundation && (!strcmp(tok.text, "NSString") || !strcmp(tok.text, "NSMutableString")) &&
            sw_accept_sym(p, "(")) {
            if (p->lex.t.kind != SW_ID || strcmp(p->lex.t.text, "string"))
                sw_die(line, "expected NSString(string:)");
            sw_next(&p->lex);
            sw_expect_sym(p, ":");
            SwVal text = sw_expr(p, 1);
            sw_expect_sym(p, ")");
            if (!sw_is_string(p, text.type)) sw_die(line, "NSString requires a String");
            if (!strcmp(tok.text, "NSMutableString")) {
                uint16_t str = sw_nsstring_object(p, text, line);
                uint16_t cls = sw_objc_lookup(p, "objc_getClass", "NSMutableString");
                uint16_t obj = sw_objc_send(p, "NSMutableString", "alloc", cls, NULL, 0);
                obj = sw_objc_send(p, NULL, "initWithString:", obj, &str, 1);
                sw_objc_reference(p, str, 0);
                SwVal value = {.type = sw_type_intern(p, SW_T_MUTABLE_STRING, 0, 0), .n = 1, .w = {obj}};
                sw_owned_result(p, value, line);
                return value;
            }
            return (SwVal){.type = sw_type_intern(p, SW_T_NSSTRING, 0, 0),
                           .n = 2, .w = {text.w[0], text.w[1]}};
        }
        if (p->imports_foundation && (!strcmp(tok.text, "NSLock") || !strcmp(tok.text, "NSRecursiveLock")) &&
            p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "(")) {
            sw_expect_sym(p, "(");
            sw_expect_sym(p, ")");
            SwVal lock = {.type = sw_named_type(p, tok.text), .n = 1};
            lock.w[0] = sw_make_lock(p, lock.type, line);
            return lock;
        }
        if (p->imports_foundation && !(g_cf.cli_flags & CLI_VERILOG) &&
            (!strcmp(tok.text, "log") || !strcmp(tok.text, "sqrt") || !strcmp(tok.text, "pow")) &&
            !sw_find_var(p, tok.text) && !sw_func(p, tok.text) && !sw_static_callable(p, &tok, NULL) &&
            sw_accept_sym(p, "(")) {
            SwVal arg = sw_typed_expr(p, SW_TYPE_DOUBLE);
            if (!strcmp(tok.text, "pow")) {
                int type = arg.type == SW_TYPE_FLOAT ? SW_TYPE_FLOAT : SW_TYPE_DOUBLE;
                arg = sw_convert(p, arg, type, line);
                sw_expect_sym(p, ",");
                SwVal power = sw_convert(p, sw_typed_expr(p, type), type, line);
                sw_expect_sym(p, ")");
                uint16_t args[] = {sw_double_bits(p, arg.w[0], 1), sw_double_bits(p, power.w[0], 1)};
                int single = type == SW_TYPE_FLOAT;
                if (single) for (int i = 0; i < 2; i++) args[i] = sw_single(args[i]);
                CType fp = {.base = single ? TY_F32 : TY_F64};
                CType params[] = {fp, fp};
                return sw_fp_result(p, type, sw_extern_call(p, single ? "powf" : "pow", fp, args, 2, params, line));
            }
            sw_expect_sym(p, ")");
            int single = arg.type == SW_TYPE_FLOAT;
            if (!single) arg = sw_convert(p, arg, SW_TYPE_DOUBLE, line);
            uint16_t x = sw_double_bits(p, arg.w[0], 1);
            if (single) x = sw_single(x);
            CType fp = {.base = single ? TY_F32 : TY_F64};
            const char *function = !strcmp(tok.text, "log") ? (single ? "logf" : "log") : (single ? "sqrtf" : "sqrt");
            return sw_fp_result(p, arg.type, sw_extern_call(p, function, fp, &x, 1, &fp, line));
        }
        if (p->imports_graphics && !strcmp(tok.text, "CGFloat") && !sw_find_var(p, tok.text)) {
            if (!strcmp(p->lex.t.text, ".")) return sw_float_constant(p, SW_TYPE_DOUBLE, line);
            sw_expect_sym(p, "(");
            SwVal arg = sw_expr(p, 1);
            sw_expect_sym(p, ")");
            return sw_float_convert(p, arg, SW_TYPE_DOUBLE, line);
        }
        if ((!strcmp(tok.text, "Double") || !strcmp(tok.text, "Float")) &&
            p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "."))
            return sw_float_constant(p, !strcmp(tok.text, "Double") ? SW_TYPE_DOUBLE : SW_TYPE_FLOAT, line);
        if ((!strcmp(tok.text, "Double") || !strcmp(tok.text, "Float")) &&
            !sw_find_var(p, tok.text) && sw_accept_sym(p, "(")) {
            SwVal arg = sw_expr(p, 1);
            sw_expect_sym(p, ")");
            if (!strcmp(tok.text, "Double") && (sw_is_string(p, arg.type) ||
                (arg.type >= 0 && p->types[arg.type].kind == SW_T_SUBSTRING)))
                return sw_parse_double(p, arg, line);
            return sw_float_convert(p, arg, !strcmp(tok.text, "Float") ? SW_TYPE_FLOAT : SW_TYPE_DOUBLE, line);
        }
        if (!strcmp(tok.text, "withUnsafePointer") && !(g_cf.cli_flags & CLI_VERILOG) &&
            !sw_find_var(p, tok.text) && sw_accept_sym(p, "(")) return sw_with_pointer(p, line);
        int typed_pointer = !strcmp(tok.text, "UnsafePointer") || !strcmp(tok.text, "UnsafeMutablePointer");
        if ((typed_pointer || !strcmp(tok.text, "OpaquePointer") || !strcmp(tok.text, "UnsafeRawPointer") ||
             !strcmp(tok.text, "UnsafeMutableRawPointer")) && !(g_cf.cli_flags & CLI_VERILOG) &&
            !sw_find_var(p, tok.text) && sw_accept_sym(p, typed_pointer ? "<" : "(")) {
            int type;
            if (typed_pointer) {
                int elem = sw_parse_type(p);
                sw_expect_sym(p, ">");
                sw_expect_sym(p, "(");
                type = sw_type_intern(p, SW_T_C_POINTER, !strcmp(tok.text, "UnsafeMutablePointer"), elem);
            } else type = sw_named_type(p, tok.text);
            if (p->lex.t.kind != SW_ID || strcmp(p->lex.t.text, "bitPattern"))
                sw_die(line, "expected %s(bitPattern:)", tok.text);
            sw_next(&p->lex);
            sw_expect_sym(p, ":");
            SwVal bits = sw_expr(p, 1);
            sw_expect_sym(p, ")");
            if (bits.type != SW_TYPE_INT) sw_die(line, "pointer bit pattern requires Int");
            uint16_t present = sw_compare(CC_NE, bits.w[0], sw_const(0));
            return (SwVal){.type = sw_type_intern(p, SW_T_OPTIONAL, 0, type), .n = 2,
                           .w = {present, bits.w[0]}};
        }
        if (!strcmp(tok.text, "UInt") && p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "(")) {
            SwLexer look = p->lex;
            sw_next(&look);
            if (look.t.kind == SW_ID && !strcmp(look.t.text, "bitPattern")) {
                p->lex = look;
                sw_foundation_label(p, "bitPattern");
                SwVal ptr = sw_expr(p, 1);
                sw_expect_sym(p, ")");
                int optional = sw_is_optional(p, ptr.type);
                int inner = optional ? p->types[ptr.type].inner : ptr.type;
                if (inner < 0 || (p->types[inner].kind != SW_T_RAW_POINTER && p->types[inner].kind != SW_T_C_POINTER))
                    sw_die(line, "UInt(bitPattern:) requires a pointer");
                return (SwVal){.type = sw_type_intern(p, SW_T_UINT64, 0, 0), .n = 1, .w = {ptr.w[optional]}};
            }
        }
        if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "(") && !sw_find_var(p, tok.text)) {
            int concrete = sw_active_type(p, tok.text);
            if (concrete == SW_TYPE_INT || sw_fixed_integer(p, concrete))
                sw_type_display(p, concrete, tok.text, sizeof(tok.text));
        }
        if ((!strcmp(tok.text, "Int64") || (!strcmp(tok.text, "Int") &&
            p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "."))) && !sw_find_var(p, tok.text)) {
            int target = sw_named_type(p, tok.text);
            if (sw_accept_sym(p, ".")) {
                if (p->lex.t.kind != SW_ID || (strcmp(p->lex.t.text, "min") && strcmp(p->lex.t.text, "max")))
                    sw_die(line, "expected %s.min or %s.max", tok.text, tok.text);
                int64_t limit = !strcmp(p->lex.t.text, "max") ? INT64_MAX : INT64_MIN;
                sw_next(&p->lex);
                return (SwVal){.type = target, .n = 1, .w = {sw_const(limit)}};
            }
            if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "(")) {
                SwVal value = sw_decimal_int(p, line);
                value.type = value.type == SW_TYPE_INT ? target : sw_type_intern(p, SW_T_OPTIONAL, 0, target);
                value.integer_literal = 0;
                return value;
            }
        }
        if (!strcmp(tok.text, "Int") && p->lex.t.kind == SW_SYM &&
            !strcmp(p->lex.t.text, "(") && !sw_find_var(p, "Int"))
            return sw_decimal_int(p, line);
        for (int i = 0; i < p->c_constant_count; i++) {
            if (strcmp(tok.text, p->c_constants[i].name) || sw_find_var(p, tok.text)) continue;
            return (SwVal){.type = SW_TYPE_INT, .n = 1, .w = {sw_const(p->c_constants[i].value)}};
        }
        if (p->imports_power && !sw_find_var(p, tok.text)) {
            if (!strcmp(tok.text, "kIOPMAssertionTypePreventUserIdleSystemSleep")) {
                const char text[] = "PreventUserIdleSystemSleep";
                return sw_string_value(p, text, sizeof(text) - 1, line);
            }
            if (!strcmp(tok.text, "IOPMAssertionCreateWithName") || !strcmp(tok.text, "IOPMAssertionRelease"))
                return sw_power_assertion(p, tok.text, line);
        }
        if (p->imports_power && !sw_find_var(p, tok.text) &&
            (!strcmp(tok.text, "kIOPMAssertionLevelOff") || !strcmp(tok.text, "kIOPMAssertionLevelOn") ||
             !strcmp(tok.text, "kIOReturnSuccess"))) {
            int value = !strcmp(tok.text, "kIOPMAssertionLevelOn") ? 255 : 0;
            return (SwVal){.type = SW_TYPE_INT, .n = 1, .w = {sw_const(value)}};
        }
        if (!strcmp(tok.text, "UInt64") && !sw_find_var(p, tok.text) && sw_accept_sym(p, "(")) {
            SwVal arg = sw_expr(p, 1);
            sw_expect_sym(p, ")");
            if (arg.type < 0) sw_die(line, "UInt64 requires an integer");
            SwTKind kind = p->types[arg.type].kind;
            if (kind == SW_T_INT || kind == SW_T_INT32 || kind == SW_T_INT64)
                sw_index_check(sw_compare(CC_GE, arg.w[0], sw_const(0)), line);
            else if (kind != SW_T_UINT8 && kind != SW_T_UINT16 && kind != SW_T_UINT32 && kind != SW_T_UINT64)
                sw_die(line, "UInt64 requires an integer");
            return (SwVal){.type = sw_type_intern(p, SW_T_UINT64, 0, 0), .n = 1, .w = {arg.w[0]}};
        }
        if ((!strcmp(tok.text, "Int32") || !strcmp(tok.text, "Int8") || !strcmp(tok.text, "CChar") || !strcmp(tok.text, "UInt8") || !strcmp(tok.text, "UInt16") || !strcmp(tok.text, "UInt32") ||
             (p->imports_coretext && !strcmp(tok.text, "CTFontTableTag")) ||
             (p->imports_graphics && (!strcmp(tok.text, "CGGlyph") || !strcmp(tok.text, "CGDirectDisplayID"))) ||
             (p->imports_power &&
             (!strcmp(tok.text, "IOPMAssertionID") || !strcmp(tok.text, "IOPMAssertionLevel")))) &&
            sw_accept_sym(p, "(")) {
            if (!strcmp(tok.text, "UInt8") && p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "ascii")) {
                sw_next(&p->lex);
                sw_expect_sym(p, ":");
                SwToken ch = p->lex.t;
                if (ch.kind != SW_STR || ch.interp || ch.value != 1 || (unsigned char)ch.text[0] > 127)
                    sw_die(line, "UInt8(ascii:) requires one ASCII literal");
                sw_next(&p->lex);
                sw_expect_sym(p, ")");
                return (SwVal){.type = sw_type_intern(p, SW_T_UINT8, 0, 0), .n = 1, .w = {sw_const(ch.text[0])}};
            }
            if (p->lex.t.kind == SW_ID && (!strcmp(p->lex.t.text, "bigEndian") || !strcmp(p->lex.t.text, "littleEndian"))) {
                int swap = !strcmp(p->lex.t.text, "bigEndian");
                sw_next(&p->lex);
                sw_expect_sym(p, ":");
                SwVal value = sw_convert(p, sw_expr(p, 1), sw_named_type(p, tok.text), line);
                sw_expect_sym(p, ")");
                return sw_endian(p, value, swap);
            }
            int exact = p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "exactly");
            if (exact) {
                sw_next(&p->lex);
                sw_expect_sym(p, ":");
            }
            SwVal arg = sw_expr(p, 1);
            SwTKind kind = p->types[sw_named_type(p, tok.text)].kind;
            int parse = !exact && (sw_is_string(p, arg.type) ||
                (arg.type >= 0 && p->types[arg.type].kind == SW_T_SUBSTRING));
            int radix = parse ? sw_integer_radix(p, arg, line) : 10;
            sw_expect_sym(p, ")");
            if (parse) {
                SwVal parsed = sw_parse_integer(p, arg, radix, 0, line);
                SwVal integer = {.type = SW_TYPE_INT, .n = 1, .w = {parsed.w[1]}};
                SwVal narrowed = sw_exact_integer(p, integer, kind, line);
                narrowed.w[0] = sw_node(OP_AND, FLAG_PURE | FLAG_BOOL, 0, parsed.w[0], narrowed.w[0], WIRE_NONE, 0);
                return narrowed;
            }
            if (arg.type == SW_TYPE_DOUBLE || arg.type == SW_TYPE_FLOAT) {
                /* Check truncation to Int before narrowing to the target width. */
                arg = sw_int_initializer(p, arg, exact, 10, line);
                if (exact) {
                    SwVal integer = {.type = SW_TYPE_INT, .n = 1, .w = {arg.w[1]}};
                    SwVal narrowed = sw_exact_integer(p, integer, kind, line);
                    narrowed.w[0] = sw_node(OP_AND, FLAG_PURE | FLAG_BOOL, 0, arg.w[0], narrowed.w[0], WIRE_NONE, 0);
                    return narrowed;
                }
            }
            return exact ? sw_exact_integer(p, arg, kind, line) : sw_checked_integer(p, arg, kind, line);
        }
        if ((!strcmp(tok.text, "Int32") || !strcmp(tok.text, "Int8") || !strcmp(tok.text, "CChar") || !strcmp(tok.text, "UInt8") || !strcmp(tok.text, "UInt16") || !strcmp(tok.text, "UInt32") || !strcmp(tok.text, "UInt64") || !strcmp(tok.text, "UInt")) && sw_accept_sym(p, ".")) {
            if (p->lex.t.kind != SW_ID ||
                (strcmp(p->lex.t.text, "min") && strcmp(p->lex.t.text, "max")))
                sw_die(line, "expected %s.min or %s.max", tok.text, tok.text);
            SwVal bound = {.type = sw_named_type(p, tok.text), .n = 1};
            bound.w[0] = sw_const(sw_integer_bound(p, bound.type, !strcmp(p->lex.t.text, "max")));
            sw_next(&p->lex);
            return bound;
        }
        if (!sw_find_var(p, tok.text)) {
            if (p->static_owner && sw_is_struct(p, p->static_owner)) {
                SwStruct *sd = &p->structs[p->types[p->static_owner].ref];
                char member[48];
                if (sd->from_generic && snprintf(member, sizeof(member), "$%s", tok.text) < (int)sizeof(member)) {
                    int i = sw_struct_method_index(sd, member);
                    if (i >= 0) return sw_generic_static_call(p, sd, i, line);
                }
            }
            if (p->static_owner && !p->initializing_value && !strcmp(tok.text, "self") &&
                p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, ".")) tok.text[0] = 'S';
            if (!strcmp(tok.text, "Self") && p->type_gen_active >= 0 &&
                p->gen_types[p->type_gen_active].kind == 1 &&
                p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, ".")) {
                SwGenericType *gt = &p->gen_types[p->type_gen_active];
                int owner = sw_instantiate_generic_type(p, gt, p->type_gen_active_types, gt->ntypes, line);
                return sw_generic_static_member(p, owner, line);
            }
            if (!strcmp(tok.text, "Self")) {
                int owner = p->static_owner ? p->static_owner : p->type_scope;
                if (owner) sw_type_display(p, owner, tok.text, sizeof(tok.text));
            }
            sw_qualify_type(p, tok.text, sizeof(tok.text));
        }
        if (!strcmp(tok.text, "MemoryLayout") && !sw_find_var(p, tok.text) &&
            p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "<") && !sw_gen_type_find(p, tok.text)) {
            int size = sw_memory_layout(p, line);
            return (SwVal){.type = SW_TYPE_INT, .n = 1, .w = {sw_const(size)}};
        }
        int lanes = sw_simd_width(p, tok.text);
        if (lanes && !sw_find_var(p, tok.text)) {
            int type = sw_simd_type(p, lanes, line);
            if (lanes == 16) {
                if (sw_accept_sym(p, ".")) {
                    sw_expect_word(p, "scalarCount");
                    return (SwVal){.type = SW_TYPE_INT, .n = 1, .w = {sw_const(16)}};
                }
                return sw_construct_struct(p, &p->structs[p->types[type].ref], line);
            }
            SwVal vector = {.type = type, .n = lanes};
            sw_expect_sym(p, "(");
            for (int i = 0; i < lanes; i++) {
                if (i) sw_expect_sym(p, ",");
                vector.w[i] = sw_convert(p, sw_typed_expr(p, SW_TYPE_FLOAT), SW_TYPE_FLOAT, line).w[0];
            }
            sw_expect_sym(p, ")");
            return vector;
        }
        /* S8c: generic type construction and generic enum cases. */
        SwGenericType *gtype = sw_gen_type_find(p, tok.text);
        if (gtype && !sw_find_var(p, tok.text)) {
            int is_lt = p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "<");
            int is_lp = p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "(");
            int is_dot = p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, ".");
            if (is_lt || is_lp || is_dot) {
                int tid = -1;
                if (is_lt) tid = sw_parse_generic_type_args(p, gtype, tok.line);
                if (gtype->kind == 1) {
                    if (tid >= 0 && p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "."))
                        return sw_generic_static_member(p, tid, line);
                    if (tid < 0 && !is_lp)
                        sw_die(tok.line, "generic struct '%s' must be initialized",
                               gtype->name);
                    return sw_generic_struct_construct(p, gtype, tid, tok.line);
                }
                if (gtype->kind == 3) {
                    if (tid < 0 && !is_lp)
                        sw_die(tok.line, "generic class '%s' must be initialized",
                               gtype->name);
                    return sw_generic_class_construct(p, gtype, tid, tok.line);
                }
                if (tid < 0)
                    sw_die(tok.line,
                           "generic enum '%s' requires explicit type arguments in the S8c subset",
                           gtype->name);
                if (!(p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, ".")))
                    sw_die(tok.line,
                           "expected enum case after generic enum type '%s'",
                           gtype->name);
                sw_next(&p->lex);
                if (p->lex.t.kind != SW_ID)
                    sw_die(p->lex.t.line, "expected an enum case after '.'");
                int ln = p->lex.t.line;
                SwEnum *genen = &p->enums[p->types[tid].ref];
                int ci = sw_enum_case_index(p, genen, p->lex.t.text, ln);
                sw_next(&p->lex);
                return sw_enum_value(p, genen, ci, ln);
            }
        }
        /* Type-qualified constants and functions, then enum cases. */
        if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, ".") &&
            !sw_find_var(p, tok.text)) {
            if (!strcmp(tok.text, "Self") && p->static_owner && sw_scope_name(p))
                snprintf(tok.text, sizeof(tok.text), "%s", sw_scope_name(p));
            int nominal = sw_named_type(p, tok.text);
            if (sw_is_enum(p, nominal) || sw_is_struct(p, nominal) || sw_is_class(p, nominal))
                sw_type_display(p, nominal, tok.text, sizeof(tok.text));
            SwEnum *en = sw_enum_find(p, tok.text);
            SwStruct *sd = sw_struct_find(p, tok.text);
            SwClass *cd = sw_class_find(p, tok.text);
            SwActor *actor = sw_actor_find(p, tok.text);
            if (actor) {
                SwLexer look = p->lex;
                sw_next(&look);
                for (int i = 0; i < actor->ninstances; i++)
                    if (actor->inst[i].static_name[0] && !strcmp(actor->inst[i].static_name, look.t.text))
                        return sw_actor_static(p, actor, line);
            }
            int owner = actor ? actor->type_id : en ? en->type_id : sd ? sd->type_id : cd ? cd->type_id : sw_builtin_extension(p, tok.text);
            if (owner >= 0) {
                sw_next(&p->lex);
                int projected = sw_accept_sym(p, "$");
                if (p->lex.t.kind != SW_ID) sw_die(line, "expected a static member name");
                SwToken member = p->lex.t;
                sw_next(&p->lex);
                if (sd && !projected && !strcmp(member.text, "init"))
                    return sw_construct_struct(p, sd, line);
                if (owner == SW_TYPE_STRING && !strcmp(member.text, "UnicodeScalarView")) {
                    sw_expect_sym(p, "(");
                    SwVal source = sw_expr(p, 1);
                    sw_expect_sym(p, ")");
                    if (source.type < 0 || (p->types[source.type].kind != SW_T_SCALAR_ARRAY &&
                        p->types[source.type].kind != SW_T_SCALAR_VIEW &&
                        p->types[source.type].kind != SW_T_SCALAR_SLICE))
                        sw_die(line, "UnicodeScalarView expects a sequence of scalars");
                    return (SwVal){.type = sw_type_intern(p, SW_T_SCALAR_VIEW, 0, 0),
                                   .n = 2, .w = {source.w[0], source.w[1]}};
                }
                SwStaticLet *item = sw_static_let(p, owner, member.text);
                if (projected) {
                    if (!item || !item->task_local) sw_die(line, "expected a task-local property");
                    return sw_task_value(p, item, 1, line);
                }
                if (item) return sw_static_value(p, item, line);
                if (strlen(tok.text) + strlen(member.text) + 1 < SW_FUNCTION_NAME_SIZE) {
                    char qualified[SW_FUNCTION_NAME_SIZE];
                    sw_static_name(qualified, sizeof(qualified), tok.text, &member);
                    int call = p->lex.t.kind == SW_SYM && (!strcmp(p->lex.t.text, "(") || !strcmp(p->lex.t.text, "{"));
                    SwFunc *method = sw_static_overload(p, qualified, !call);
                    if (method && !method->is_getter && !method->is_extern && !method->isolated_param &&
                        !method->inout_mask && strcmp(p->lex.t.text, "(") && strcmp(p->lex.t.text, "{"))
                        return sw_function_reference(p, method, member.line);
                    SwGeneric *generic = sw_generic(p, qualified);
                    if (sw_prefer_generic(p, method, generic)) return sw_generic_call(p, generic, member.line);
                    if (method) return sw_named_call(p, method, member.line);
                    method = sw_protocol_static(p, owner, &member);
                    if (method) return sw_named_call(p, method, member.line);
                }
                if (!en) sw_die(line, "unknown static member '%s.%s'", tok.text, member.text);
                if (en->case_iterable && !strcmp(member.text, "allCases"))
                    return sw_enum_all_cases(p, en, member.line);
                int ci = sw_enum_case_index(p, en, member.text, member.line);
                return sw_enum_value(p, en, ci, member.line);
            }
        }
        if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "(")) {
            SwEnum *en = !strcmp(tok.text, "CodingKeys") ? sw_coding_keys(p, &tok) : NULL;
            if (!en) {
                int type = sw_named_type(p, tok.text);
                if (sw_is_enum(p, type)) en = &p->enums[p->types[type].ref];
            }
            if (en && en->initializers) {
                SwLexer args = p->lex;
                sw_next(&args);
                for (SwInitializer *init = en->initializers; init; init = init->next) {
                    if ((en->string_raw || en->double_raw || en->integer_raw) && !sw_init_matches(args, init, NULL)) continue;
                    p->lex = args;
                    return sw_explicit_init(p, en->type_id, 0, line);
                }
            }
            if (en && (en->string_raw || en->double_raw || en->integer_raw)) return sw_raw_enum_init(p, en, line);
        }
        /* Actor initializer: Counter(1) */
        SwActor *ctor_actor = sw_actor_find(p, tok.text);
        if (ctor_actor && p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "("))
            return sw_actor_construct(p, ctor_actor, tok.line);
        /* Class initializer: Counter(1) / Point(...) */
        SwClass *ctor_class = sw_class_find(p, tok.text);
        if (ctor_class && p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "("))
            return sw_class_construct(p, ctor_class, tok.line);
        /* A typealias may already identify a specialized generic struct. */
        if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "(")) {
            int type = sw_named_type(p, tok.text);
            if (sw_is_class(p, type))
                return sw_class_construct(p, &p->classes[p->types[type].ref], line);
            if (sw_is_struct(p, type))
                return sw_construct_struct(p, &p->structs[p->types[type].ref], line);
        }
        if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "(")) {
            SwVar *local = sw_find_var(p, tok.text);
            if (local && local->actor_block) return sw_actor_block_call(p, local->actor_block, line);
            if (local && local->local_function.line) return sw_local_call(p, local, NULL, line);
            if (local && local->type >= 0 && (p->types[local->type].kind == SW_T_CALLBACK ||
                                             p->types[local->type].kind == SW_T_C_CALLBACK ||
                                             p->types[local->type].kind == SW_T_MAIN_CALLBACK ||
                                             p->types[local->type].kind == SW_T_INOUT_CALLBACK))
                return sw_read_var(p, local);
            if (!local && (!strcmp(tok.text, "data") || !strcmp(tok.text, "bytes"))) {
                SwVar *receiver = sw_find_var(p, "self");
                if (receiver && receiver->type >= 0 && p->types[receiver->type].kind == SW_T_URL_SESSION)
                    return sw_session_load(p, sw_read_var(p, receiver), !strcmp(tok.text, "bytes"), line);
            }
            if (!local && p->initializing_value) {
                int owner = p->initializing_value->type;
                SwStruct *sd = &p->structs[p->types[owner].ref];
                int mi = sw_struct_member_index(sd, tok.text, 0);
                if (mi >= 0)
                    return sw_value_call_method(p, owner, sd->name, &sd->methods[mi], sw_initialized_self(p, line), line);
            }
            SwVar *self = sw_find_var(p, "self");
            if (!local && p->in_actor_method && self == &p->vars[0] && sw_is_actor(p, self->type)) {
                SwActor *ac = &p->actors[p->types[self->type].ref];
                int mi = sw_actor_method_index(ac, tok.text);
                if (mi >= 0) return sw_isolated_method(p, ac, mi, line);
            }
            SwTransform op;
            if (!local && self && self->type >= 0 && p->types[self->type].kind == SW_T_VALUE_ARRAY &&
                sw_array_operation(tok.text, &op))
                return sw_array_transform(p, sw_read_var(p, self), op, line);
            if (!local && self) {
                SwFunc *method = sw_builtin_method(p, self->type, tok.text, line);
                if (method) {
                    char owner[48];
                    sw_type_display(p, self->type, owner, sizeof(owner));
                    return sw_value_call_method(p, self->type, owner, method, sw_read_var(p, self), line);
                }
            }
            if (!local && self && sw_is_protocol(p, self->type)) {
                SwProtocol *pr = &p->protocols[p->types[self->type].ref];
                int mi = sw_protocol_method_index(pr, tok.text);
                if (mi >= 0) {
                    SwVal args[64];
                    unsigned nargs = 0;
                    SwFunc *selected = sw_protocol_args(p, pr, &pr->methods[mi], args, &nargs, line);
                    return sw_proto_call(p, pr, selected, sw_read_var(p, self), args, nargs, line);
                }
            }
            if (!local && self && sw_is_enum(p, self->type)) {
                SwEnum *en = &p->enums[p->types[self->type].ref];
                int mi = sw_enum_method_index(en, tok.text);
                if (mi >= 0 && !en->methods[mi].is_getter)
                    return sw_value_call_method(p, self->type, en->name, &en->methods[mi],
                                                sw_read_var(p, self), line);
            }
            if (!local && self && sw_is_struct(p, self->type)) {
                SwStruct *sd = &p->structs[p->types[self->type].ref];
                int fi = sw_struct_field_index(sd, tok.text);
                if (fi >= 0 && sw_callable_field(p, sd->fields[fi].type))
                    return sw_struct_field(p, sw_read_var(p, self), fi);
                int mi = sw_struct_member_index(sd, tok.text, 0);
                if (mi >= 0)
                    return sw_value_call_method(p, self->type, sd->name, &sd->methods[mi],
                                                sw_read_var(p, self), line);
            }
            if (!local && self && sw_is_class(p, self->type)) {
                SwClass *cd = &p->classes[p->types[self->type].ref];
                int fi = sw_class_field_index(cd, tok.text);
                if (cd->view_dealloc && !cd->appkit_controller && !strcmp(tok.text, "addCursorRect") && fi < 0 && sw_class_method_index(cd, tok.text) < 0) {
                    uint16_t obj = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), sw_read_slot(self->slots[0]), WIRE_NONE, WIRE_NONE, 0);
                    return sw_view_member(p, obj, cd->view_base, tok.text, line);
                }
                if (fi >= 0 && sw_callable_field(p, cd->fields[fi].type))
                    return sw_class_load_field(p, cd, fi, sw_read_slot(self->slots[0]), line);
                int mi = sw_class_member_index(cd, tok.text, 0);
                if (mi >= 0)
                    return sw_class_call_method(p, cd, &cd->methods[mi], sw_read_slot(self->slots[0]), line);
            }
            SwGeneric *g = NULL;
            SwFunc *f = sw_static_callable(p, &tok, &g);
            if (!f && !g && p->static_owner)
                f = sw_protocol_static(p, p->static_owner, &tok);
            if (!f && !g) g = sw_generic(p, tok.text);
            if (sw_prefer_generic(p, f, g)) return sw_generic_call(p, g, tok.line);
            if (!f) f = sw_func(p, tok.text);
            if (!f && !local && !strcmp(tok.text, "abs")) return sw_absolute_value(p, tok.line);
            if (!f && !local && (!strcmp(tok.text, "min") || !strcmp(tok.text, "max")))
                return sw_extremum(p, tok.text, tok.line);
            if (!f && !local)
                for (int i = 0; i < p->c_function_count; i++)
                    if (!strcmp(tok.text, p->c_functions[i].name))
                        return sw_imported_c_call(p, &p->c_functions[i], tok.line);
            if (!f) sw_die(tok.line, "unknown function '%s'", tok.text);
            return sw_named_call(p, f, tok.line);
        }
        SwVar *plain = sw_find_var(p, tok.text);
        if (!plain) {
            if (p->initializing_value) {
                SwVar *value = p->initializing_value;
                SwStruct *sd = &p->structs[p->types[value->type].ref];
                int explicit_self = !strcmp(tok.text, "self");
                if (explicit_self) sw_expect_sym(p, ".");
                int fi = sw_struct_field_index(sd, explicit_self ? p->lex.t.text : tok.text);
                if (fi >= 0) {
                    if (!(p->initialized_fields & (UINT64_C(1) << fi)))
                        sw_die(line, "field '%s' read before initialization", sd->fields[fi].name);
                    if (explicit_self) sw_next(&p->lex);
                    int type = sd->fields[fi].type;
                    SwVal field = {.type = type, .n = sw_type_nvals(p, type)};
                    if (!sd->fields[fi].is_let) {
                        field.lv_var = value;
                        field.lv_off = sd->field_off[fi];
                    }
                    for (int j = 0; j < field.n; j++) field.w[j] = sw_read_slot(value->slots[sd->field_off[fi]+j]);
                    return field;
                }
                if (explicit_self) {
                    int mi = sw_struct_member_index(sd, p->lex.t.text, 0);
                    if (mi < 0) sw_die(line, "expected initialized stored field or method");
                    sw_next(&p->lex);
                    return sw_value_call_method(p, value->type, sd->name, &sd->methods[mi], sw_initialized_self(p, line), line);
                }
            }
            if (p->static_owner) {
                SwStaticLet *item = sw_static_let(p, p->static_owner, tok.text);
                if (item) return sw_static_value(p, item, line);
                SwFunc *getter = sw_static_callable(p, &tok, NULL);
                if (getter && getter->is_getter) return sw_named_call(p, getter, line);
                if (!strcmp(tok.text, "allCases") && p->types[p->static_owner].kind == SW_T_ENUM) {
                    SwEnum *owner = &p->enums[p->types[p->static_owner].ref];
                    if (owner->case_iterable) return sw_enum_all_cases(p, owner, line);
                }
            }
            SwVar *self = sw_find_var(p, "self");
            if (self && sw_is_struct(p, self->type) && p->lex.t.kind == SW_SYM &&
                !strcmp(p->lex.t.text, "{")) {
                SwStruct *sd = &p->structs[p->types[self->type].ref];
                int mi = sw_methods_find(sd->methods, sd->nmethods, tok.text, 1);
                if (mi >= 0 && sd->methods[mi].is_generic) {
                    SwGeneric *g = &p->generics[sd->methods[mi].gen_index];
                    int callback = g->ptypes[0], result = g->ret_type;
                    if (result >= 0 && p->types[result].kind == SW_T_EFFECT_RESULT) result = p->types[result].inner;
                    if (g->ntypes == 1 && sw_is_param(p, result) && callback >= 0 &&
                        (p->types[callback].kind == SW_T_INOUT_CALLBACK || p->types[callback].kind == SW_T_CALLBACK) &&
                        sw_inference_pattern(p, callback) == result) {
                        int expected = p->expression_type;
                        if (expected >= 0 && p->types[expected].kind == SW_T_EFFECT_RESULT)
                            expected = p->types[expected].inner;
                        if (expected < 0) expected = sw_type_intern(p, SW_T_UNIT, 0, 0);
                        int type = sw_subst_type(p, callback, &expected, 1);
                        SwCaptureUpdates updates = {0};
                        SwVal arg = (g->escaping_mask & 1) ? sw_closure_value(p, type, line) :
                                                           sw_argument_closure(p, type, line, &updates);
                        SwFunc *method = sw_generic_instantiate(p, g, &arg, 1, line);
                        return sw_invoke_value_method(p, sd->name, method, sw_read_var(p, self), &arg, 1, &updates, line);
                    }
                }
                if (mi >= 0 && !sd->methods[mi].is_generic) {
                    SwFunc *method = &sd->methods[mi];
                    int type = method->ptypes[0];
                    if (p->types[type].kind == SW_T_INOUT_CALLBACK || p->types[type].kind == SW_T_CALLBACK) {
                        SwVal arg = sw_closure_value(p, type, line);
                        return sw_invoke_value_method(p, sd->name, method, sw_read_var(p, self), &arg, 1, NULL, line);
                    }
                }
            }
            if (self && sw_is_protocol(p, self->type)) {
                SwProtocol *pr = &p->protocols[p->types[self->type].ref];
                if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "{")) {
                    int mi = sw_methods_find(pr->methods, pr->nmethods, tok.text, 1);
                    if (mi >= 0 && !pr->methods[mi].is_generic &&
                        p->types[pr->methods[mi].ptypes[0]].kind == SW_T_CALLBACK) {
                        SwVal arg;
                        return sw_proto_call(p, pr, &pr->methods[mi], sw_read_var(p, self), &arg, 0, line);
                    }
                }
                int pi = sw_protocol_prop_index(pr, tok.text);
                if (pi >= 0)
                    return sw_proto_get_property(p, pr, &pr->props[pi], sw_read_var(p, self), line);
            }
            if (self && self->type == SW_TYPE_STRING && !strcmp(tok.text, "isEmpty")) {
                SwVal value = sw_read_var(p, self);
                return (SwVal){.type = SW_TYPE_BOOL, .n = 1,
                    .w = {sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ,
                                  value.w[1], sw_const(0), WIRE_NONE, 0)}};
            }
            if (p->in_actor_method && self && sw_is_actor(p, self->type)) {
                SwActor *ac = &p->actors[p->types[self->type].ref];
                int fi = sw_actor_field_index(ac, tok.text);
                if (fi >= 0) {
                    if (ac->nonisolated[fi])
                        return sw_actor_shared_value(p, ac, fi, sw_const(p->actor_self_id), line);
                    return sw_actor_isolated_field(p, self, fi, line);
                }
                int mi = sw_actor_method_index(ac, tok.text);
                if (mi >= 0 && ac->methods[mi].is_getter)
                    return sw_isolated_method(p, ac, mi, line);
            }
            if (self && self->type >= 0 && p->types[self->type].kind == SW_T_ATTRIBUTED_STRING && !strcmp(tok.text, "length")) {
                uint16_t n = sw_objc_send(p, NULL, "length", sw_read_var(p, self).w[0], NULL, 0);
                return (SwVal){.type = SW_TYPE_INT, .n = 1, .w = {n}};
            }
            if (self && sw_is_enum(p, self->type)) {
                SwEnum *en = &p->enums[p->types[self->type].ref];
                if ((en->double_raw || en->integer_raw) && !strcmp(tok.text, "rawValue"))
                    return sw_enum_raw_number(en, sw_read_var(p, self));
                if (en->string_raw && !strcmp(tok.text, "rawValue"))
                    return sw_enum_raw_string(p, sw_read_var(p, self), line);
                int mi = sw_enum_method_index(en, tok.text);
                if (mi >= 0 && en->methods[mi].is_getter)
                    return sw_value_call_method(p, self->type, en->name, &en->methods[mi],
                                                sw_read_var(p, self), line);
            }
            if (self && sw_is_struct(p, self->type)) {
                SwStruct *sd = &p->structs[p->types[self->type].ref];
                for (int i = 0; i < sd->nfields; i++)
                    if (!strcmp(sd->fields[i].name, tok.text)) {
                        SwVal field = sw_struct_field(p, sw_read_var(p, self), i);
                        if (sd->fields[i].is_let) field.lv_var = NULL;
                        return field;
                    }
                int mi = sw_struct_member_index(sd, tok.text, 1);
                if (mi >= 0 && sd->methods[mi].is_getter)
                    return sw_value_call_method(p, self->type, sd->name, &sd->methods[mi],
                                                sw_read_var(p, self), line);
            }
            if (self && sw_is_class(p, self->type)) {
                SwClass *cd = &p->classes[p->types[self->type].ref];
                if (cd->view_dealloc && (!cd->appkit_controller || (cd->appkit_controller == SW_WINDOW_CONTROLLER && !strcmp(tok.text, "window"))) && (!strcmp(tok.text, "window") || !strcmp(tok.text, "bounds") ||
                    !strcmp(tok.text, "frame")) && sw_class_field_index(cd, tok.text) < 0 &&
                    sw_class_method_index(cd, tok.text) < 0) {
                    uint16_t obj = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), sw_read_slot(self->slots[0]), WIRE_NONE, WIRE_NONE, 0);
                    return sw_view_member(p, obj, cd->view_base, tok.text, line);
                }
                if (cd->view_dealloc && !cd->appkit_controller && (!strcmp(tok.text, "isHidden") ||
                    (p->types[cd->view_base].ref == 4 && !strcmp(tok.text, "isEnabled")))) {
                    uint16_t obj = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), sw_read_slot(self->slots[0]), WIRE_NONE, WIRE_NONE, 0);
                    return sw_view_bool(p, obj, !strcmp(tok.text, "isHidden"), line);
                }
                if (cd->view_dealloc && p->types[cd->view_base].ref == 2 && !strcmp(tok.text, "scrollerStyle")) {
                    uint16_t obj = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), sw_read_slot(self->slots[0]), WIRE_NONE, WIRE_NONE, 0);
                    return sw_scroller_style(p, obj, line);
                }
                if (cd->url_protocol && (!strcmp(tok.text, "request") || !strcmp(tok.text, "client")))
                    return sw_url_protocol_property(p, sw_read_slot(self->slots[0]), tok.text, line);
                int fi = sw_class_field_index(cd, tok.text);
                if (fi >= 0) {
                    uint16_t obj = sw_read_slot(self->slots[0]);
                    SwVal field = sw_class_load_field(p, cd, fi, obj, line);
                    if (p->class_init_core == p->core) field.class_observer = 0;
                    field.lv_mem = !cd->fields[fi].is_let ||
                        (p->core == p->class_init_core && !sw_field_has_default(cd, fi) &&
                         p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "="));
                    field.lv_base = obj;
                    field.lv_byte_off = cd->field_off[fi] * 8;
                    return field;
                }
                int mi = sw_class_method_index(cd, tok.text);
                if (mi >= 0 && !cd->methods[mi].is_getter && p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "{"))
                    return sw_class_call_method(p, cd, &cd->methods[mi], sw_read_slot(self->slots[0]), line);
                if (mi >= 0 && cd->methods[mi].is_getter)
                    return sw_class_call_method(p, cd, &cd->methods[mi], sw_read_slot(self->slots[0]), line);
            }
            SwFunc *fn = sw_func(p, tok.text);
            if (fn && !fn->isolated_param && !fn->is_extern &&
                (!fn->inout_mask || (fn->nparams == 1 && (sw_is_struct(p, fn->ptypes[0]) ||
                                      p->types[fn->ptypes[0]].kind == SW_T_DICT)))) {
                return sw_function_reference(p, fn, line);
            }
            const char *scope = sw_scope_name(p);
            if (scope && strchr(scope, '.')) {
                char owner[48];
                snprintf(owner, sizeof(owner), "%s", scope);
                char *dot;
                while ((dot = strrchr(owner, '.'))) {
                    *dot = 0;
                    int type = sw_named_type(p, owner);
                    if (type < 0) continue;
                    SwStaticLet *item = sw_static_let(p, type, tok.text);
                    if (item) return sw_static_value(p, item, line);
                }
            }
            sw_die(line, "unknown variable '%s'", tok.text);
        }
        if (plain->is_pending && !p->awaiting)
            sw_die(tok.line, "async let value '%s' must be awaited with 'await'",
                   plain->name);
        if (plain->is_pending > 0) return sw_actor_await_pending(p, plain, tok.line);
        if (p->weak_actor_self && plain == &p->vars[0]) {
            SwVal self = sw_read_var(p, plain);
            int optional = sw_type_intern(p, SW_T_OPTIONAL, 0, self.type);
            return (SwVal){.type = optional, .n = 2, .w = {sw_const(1), self.w[0]}, .lv_var = plain};
        }
        if (plain->actor_block) sw_die(line, "isolated closure must be called directly");
        return sw_read_var(p, plain);
    }
    sw_die(tok.line, "expected an expression, found '%s'",
           tok.text[0] ? tok.text : "end of file");
    return (SwVal){0};
}



static void sw_callback_argument(SwiftParser *p, SwVal *arg, SwVal actual, int type_id, int native, int line) {
    if (actual.n != sw_type_nvals(p, type_id)) sw_die(line, "wrong callback argument shape");
    int indirect = native && sw_indirect_value(actual.n);
    if (arg->n + (indirect ? 1 : actual.n) > MAX_CALL_ARGS)
        sw_die(line, "too many flattened callback arguments");
    int first = !native && sw_is_optional(p, type_id);
    if (indirect) arg->n += sw_pack_value(p, &actual, arg->w + arg->n, 1, line);
    else for (int i = first; i < actual.n; i++) arg->w[arg->n++] = actual.w[i];
}

static SwVal sw_invoke_callback(SwiftParser *p, SwVal value, int optional, int line) {
    if (optional) sw_expect_sym(p, "?");
    sw_expect_sym(p, "(");
    int type = optional ? p->types[value.type].inner : value.type;
    int hop = p->types[type].kind == SW_T_MAIN_CALLBACK && !p->in_top_level && !p->in_main_actor;
    if (hop && !p->awaiting) sw_die(line, "calling a @MainActor callback requires main actor isolation");
    int result = p->types[type].inner;
    if (sw_type_nvals(p, result) > SW_MAX_WIRES)
        sw_die(line, "callback result exceeds the wire limit");
    unsigned slot = 0;
    uint32_t done = 0;
    if (optional) {
        done = cf_new_label(line);
        slot = sw_new_slot(p->core);
        sw_write_slot(slot, sw_const(0));
        sw_node(OP_BRZ, 0, 0, value.w[0], WIRE_NONE, WIRE_NONE, done);
    }
    SwVal arg = {0};
    int param = p->types[type].ref - 1;
    if (p->types[type].kind == SW_T_INOUT_CALLBACK) {
        sw_expect_sym(p, "&");
        if (p->lex.t.kind != SW_ID) sw_die(line, "expected mutable callback argument");
        SwVar *v = sw_var(p, p->lex.t.text, line);
        if (!v->is_var || v->type != param)
            sw_die(line, "inout callback requires a mutable variable of the exact parameter type");
        sw_next(&p->lex);
        arg = sw_read_var(p, v);
        arg.lv_var = v;
        arg.is_borrow = 1;
    } else if (param >= 0) {
        for (;;) {
            SwType part = p->types[param];
            int type_id = part.kind == SW_T_PARAM_LIST ? part.ref : param;
            SwVal actual = sw_convert(p, sw_typed_expr(p, type_id), type_id, line);
            sw_callback_argument(p, &arg, actual, type_id, p->types[type].kind != SW_T_C_CALLBACK, line);
            if (part.kind != SW_T_PARAM_LIST) break;
            sw_expect_sym(p, ",");
            param = part.inner;
        }
    }
    sw_expect_sym(p, ")");
    if (hop) {
        if (p->types[result].kind != SW_T_UNIT) sw_die(line, "awaited main actor callback must return Void");
        SwVal call = sw_main_callback(p, value.w[optional], arg, line);
        if (optional) sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
        return call;
    }
    SwVal call = sw_call_callback(p, value.w[optional], arg, result, line, p->types[type].kind != SW_T_C_CALLBACK);
    if (!optional) return call;
    if (call.type == SW_TYPE_VOID || call.n != 1)
        sw_die(line, "optional callback invocation requires a scalar result");
    result = call.type;
    sw_write_slot(slot, call.w[0]);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
    return (SwVal){.type = sw_type_intern(p, SW_T_OPTIONAL, 0, result),
                   .n = 2, .w = {value.w[0], sw_read_slot(slot)}};
}

static int sw_callable_field(SwiftParser *p, int type) {
    SwTKind kind = p->types[type].kind;
    return kind == SW_T_CALLBACK || kind == SW_T_C_CALLBACK || kind == SW_T_MAIN_CALLBACK || kind == SW_T_INOUT_CALLBACK;
}

/* String.Index is a byte offset at a scalar boundary. Validate before
 * loading, including indices supplied by callers or another string. */
static void sw_index_check(uint16_t valid, int line) {
    uint32_t ok = cf_new_label(line);
    sw_node(OP_BRNZ, 0, 0, valid, WIRE_NONE, WIRE_NONE, ok);
    sw_node(OP_BREAKPOINT, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, 0);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, ok);
}

static uint16_t sw_index_byte(SwiftParser *p, SwVal s, uint16_t index, int line) {
    uint16_t ptr = sw_array_elem_addr(p, s.w[0], index, line);
    return sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), ptr, WIRE_NONE, WIRE_NONE, 0);
}

static uint16_t sw_scalar_boundary(uint16_t byte) {
    uint16_t high = sw_node(OP_AND, FLAG_PURE, 0, byte, sw_const(192), WIRE_NONE, 0);
    return sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE, high, sw_const(128), WIRE_NONE, 0);
}

static void sw_index_boundary(SwiftParser *p, SwVal s, uint16_t index, int line) {
    sw_index_check(sw_compare(CC_LS, index, s.w[1]), line);
    uint32_t end = cf_new_label(line);
    sw_node(OP_BRNZ, 0, 0, sw_compare(CC_EQ, index, s.w[1]), WIRE_NONE, WIRE_NONE, end);
    sw_index_check(sw_scalar_boundary(sw_index_byte(p, s, index, line)), line);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, end);
}

static uint16_t sw_index_step(SwiftParser *p, SwVal s, uint16_t index, int back, int line) {
    if (!back) {
        sw_index_check(sw_compare(CC_LO, index, s.w[1]), line);
        uint16_t byte = sw_index_byte(p, s, index, line);
        sw_index_check(sw_scalar_boundary(byte), line);
        uint16_t next = sw_utf8_next(index, byte);
        sw_index_check(sw_compare(CC_LS, next, s.w[1]), line);
        return next;
    }
    sw_index_boundary(p, s, index, line);
    unsigned slot = sw_new_slot(p->core);
    sw_write_slot(slot, index);
    uint32_t loop = cf_new_label(line);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, loop);
    uint16_t pos = sw_read_slot(slot);
    sw_index_check(pos, line);
    pos = sw_node(OP_SUB, FLAG_PURE, 0, pos, sw_const(1), WIRE_NONE, 0);
    sw_write_slot(slot, pos);
    sw_node(OP_BRZ, 0, 0, sw_scalar_boundary(sw_index_byte(p, s, pos, line)), WIRE_NONE, WIRE_NONE, loop);
    return sw_read_slot(slot);
}

/* Indices are byte offsets. Count scalar boundaries in either direction
 * and test a directional limit before stepping beyond it. */
static SwVal sw_string_walk(SwiftParser *p, SwVal text, int distance, int line) {
    int index = sw_type_intern(p, SW_T_STRING_INDEX, 0, 0);
    if (distance) {
        sw_expect_word(p, "from");
        sw_expect_sym(p, ":");
    }
    SwVal start = sw_convert(p, sw_expr(p, 1), index, line);
    sw_expect_sym(p, ",");
    sw_expect_word(p, distance ? "to" : "offsetBy");
    sw_expect_sym(p, ":");
    SwVal target = sw_convert(p, sw_expr(p, 1), distance ? index : SW_TYPE_INT, line);
    int limited = !distance && sw_accept_sym(p, ",");
    uint16_t limit = WIRE_NONE;
    if (limited) {
        sw_expect_word(p, "limitedBy");
        sw_expect_sym(p, ":");
        limit = sw_convert(p, sw_expr(p, 1), index, line).w[0];
    }
    sw_expect_sym(p, ")");
    unsigned position = sw_new_slot(p->core), steps = sw_new_slot(p->core);
    sw_write_slot(position, start.w[0]);
    sw_write_slot(steps, sw_const(0));
    uint16_t back = sw_compare(CC_LT, target.w[0], distance ? start.w[0] : sw_const(0));
    uint32_t loop = cf_new_label(line), done = cf_new_label(line), forward = cf_new_label(line);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, loop);
    uint16_t pos = sw_read_slot(position), n = sw_read_slot(steps);
    uint16_t reached = sw_compare(CC_EQ, distance ? pos : n, target.w[0]);
    sw_node(OP_BRNZ, 0, 0, reached, WIRE_NONE, WIRE_NONE, done);
    if (limited) sw_node(OP_BRNZ, 0, 0, sw_compare(CC_EQ, pos, limit), WIRE_NONE, WIRE_NONE, done);
    sw_node(OP_BRZ, 0, 0, back, WIRE_NONE, WIRE_NONE, forward);
    sw_write_slot(position, sw_index_step(p, text, pos, 1, line));
    sw_write_slot(steps, sw_node(OP_SUB, FLAG_PURE, 0, n, sw_const(1), WIRE_NONE, 0));
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, loop);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, forward);
    sw_write_slot(position, sw_index_step(p, text, pos, 0, line));
    sw_write_slot(steps, sw_node(OP_ADD, FLAG_PURE, 0, n, sw_const(1), WIRE_NONE, 0));
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, loop);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
    if (limited) return (SwVal){.type = sw_type_intern(p, SW_T_OPTIONAL, 0, index), .n = 2,
                                .w = {reached, sw_node(OP_MUX, FLAG_PURE, 0, pos, sw_const(0), reached, 0)}};
    return (SwVal){.type = distance ? SW_TYPE_INT : index, .n = 1, .w = {distance ? n : pos}};
}

/* Advance only over the maximal valid prefix of a malformed sequence.
 * The first offending byte starts another decoding attempt. */
static void sw_validate_utf8_sequence(SwiftParser *p, SwVal bytes, unsigned offset,
                                      uint16_t lead, uint16_t end, uint32_t invalid, int line) {
    uint32_t valid = cf_new_label(line);
    sw_node(OP_BRNZ, 0, 0, sw_compare(CC_LO, lead, sw_const(0x80)), WIRE_NONE, WIRE_NONE, valid);
    sw_node(OP_BRNZ, 0, 0, sw_compare(CC_LO, lead, sw_const(0xc2)), WIRE_NONE, WIRE_NONE, invalid);
    sw_node(OP_BRNZ, 0, 0, sw_compare(CC_HI, lead, sw_const(0xf4)), WIRE_NONE, WIRE_NONE, invalid);
    for (int i = 0; i < 3; i++) {
        uint16_t pos = sw_read_slot(offset);
        if (i) sw_node(OP_BRNZ, 0, 0, sw_compare(CC_EQ, pos, end), WIRE_NONE, WIRE_NONE, valid);
        sw_node(OP_BRNZ, 0, 0, sw_compare(CC_EQ, pos, bytes.w[1]), WIRE_NONE, WIRE_NONE, invalid);
        uint16_t byte = sw_index_byte(p, bytes, pos, line);
        uint16_t lo = sw_const(0x80), hi = sw_const(0xbf);
        if (!i) {
            /* Exclude overlong forms, surrogates and values above U+10FFFF. */
            lo = sw_node(OP_MUX, FLAG_PURE, 0, sw_const(0xa0), lo, sw_compare(CC_EQ, lead, sw_const(0xe0)), 0);
            lo = sw_node(OP_MUX, FLAG_PURE, 0, sw_const(0x90), lo, sw_compare(CC_EQ, lead, sw_const(0xf0)), 0);
            hi = sw_node(OP_MUX, FLAG_PURE, 0, sw_const(0x9f), hi, sw_compare(CC_EQ, lead, sw_const(0xed)), 0);
            hi = sw_node(OP_MUX, FLAG_PURE, 0, sw_const(0x8f), hi, sw_compare(CC_EQ, lead, sw_const(0xf4)), 0);
        }
        sw_node(OP_BRNZ, 0, 0, sw_compare(CC_LO, byte, lo), WIRE_NONE, WIRE_NONE, invalid);
        sw_node(OP_BRNZ, 0, 0, sw_compare(CC_HI, byte, hi), WIRE_NONE, WIRE_NONE, invalid);
        sw_write_slot(offset, sw_node(OP_ADD, FLAG_PURE, 0, pos, sw_const(1), WIRE_NONE, 0));
    }
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, valid);
}

static SwVal sw_decode_utf8_view(SwiftParser *p, int line) {
    sw_next(&p->lex);
    sw_expect_sym(p, ":");
    SwVal bytes = sw_expr(p, 1);
    int data = bytes.type >= 0 && p->types[bytes.type].kind == SW_T_DATA;
    if (!data && (bytes.type < 0 || p->types[bytes.type].kind != SW_T_UTF8))
        sw_die(line, "expected Data or a String UTF-8 view");
    sw_expect_sym(p, ",");
    sw_expect_word(p, "as");
    sw_expect_sym(p, ":");
    sw_expect_word(p, "UTF8");
    sw_expect_sym(p, ".");
    sw_expect_word(p, "self");
    sw_expect_sym(p, ")");
    /* A String view is valid UTF-8 except at slice boundaries. Each leading
     * continuation byte needs a replacement. A truncated final scalar
     * forms one maximal invalid subsequence. */
    unsigned offset = sw_new_slot(p->core), written = sw_new_slot(p->core);
    sw_write_slot(offset, sw_const(0));
    sw_write_slot(written, sw_const(0));
    uint16_t capacity = data ? sw_node(OP_MUL, FLAG_PURE, 0, bytes.w[1], sw_const(3), WIRE_NONE, 0) :
        sw_node(OP_ADD, FLAG_PURE, 0, bytes.w[1], sw_const(8), WIRE_NONE, 0);
    uint16_t base = sw_field_arena_alloc_words(p, capacity, line);
    uint32_t loop = cf_new_label(line), invalid = cf_new_label(line), done = cf_new_label(line);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, loop);
    uint16_t pos = sw_read_slot(offset);
    sw_node(OP_BRZ, 0, 0, sw_compare(CC_LO, pos, bytes.w[1]), WIRE_NONE, WIRE_NONE, done);
    uint16_t lead = sw_index_byte(p, bytes, pos, line);
    uint16_t dest = sw_array_elem_addr(p, base, sw_read_slot(written), line);
    uint16_t end = sw_utf8_next(pos, lead);
    uint16_t next = sw_node(OP_ADD, FLAG_PURE, 0, pos, sw_const(1), WIRE_NONE, 0);
    if (data) {
        sw_write_slot(offset, next);
        sw_validate_utf8_sequence(p, bytes, offset, lead, end, invalid, line);
    } else {
        uint16_t boundary = sw_scalar_boundary(lead);
        sw_write_slot(offset, sw_node(OP_MUX, FLAG_PURE, 0, end, next, boundary, 0));
        sw_node(OP_BRZ, 0, 0, boundary, WIRE_NONE, WIRE_NONE, invalid);
        sw_node(OP_BRNZ, 0, 0, sw_compare(CC_HI, end, bytes.w[1]), WIRE_NONE, WIRE_NONE, invalid);
    }
    uint16_t width = sw_node(OP_SUB, FLAG_PURE, 0, end, pos, WIRE_NONE, 0);
    sw_array_copy_dynamic(p, dest, sw_array_elem_addr(p, bytes.w[0], pos, line), width, line);
    sw_write_slot(written, sw_node(OP_ADD, FLAG_PURE, 0, sw_read_slot(written), width, WIRE_NONE, 0));
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, loop);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, invalid);
    const int replacement[] = {0xef, 0xbf, 0xbd};
    for (int j = 0; j < 3; j++)
        sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), dest, WIRE_NONE, sw_const(replacement[j]), j*8);
    sw_write_slot(written, sw_node(OP_ADD, FLAG_PURE, 0, sw_read_slot(written), sw_const(3), WIRE_NONE, 0));
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, loop);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
    uint16_t size = sw_read_slot(written);
    return (SwVal){.type = SW_TYPE_STRING, .n = 2, .w = {base, size}};
}

static SwVal sw_string_view(SwiftParser *p, SwVal s, uint16_t lo, uint16_t hi,
                            SwTKind kind, int line) {
    int type = sw_type_intern(p, kind, 0, 0);
    SwVal view = {.type = type, .n = 2,
                  .w = {sw_array_elem_addr(p, s.w[0], lo, line),
                        sw_node(OP_SUB, FLAG_PURE, 0, hi, lo, WIRE_NONE, 0)}};
    return sw_materialize_field_payload(p, view, type, line);
}

static SwVal sw_character_search(SwiftParser *p, SwVal text, int last, int element, int line) {
    int parens = sw_accept_sym(p, "(");
    int predicate = !parens || !strcmp(p->lex.t.text, "where");
    int character = sw_type_intern(p, SW_T_CHARACTER, 0, 0);
    SwVal needle = {0};
    if (parens) {
        sw_expect_word(p, predicate ? "where" : "of");
        sw_expect_sym(p, ":");
        if (!predicate) needle = sw_convert(p, sw_expr(p, 1), character, line);
    }
    unsigned payload[2];
    for (int j = 0; element && j < 2; j++) {
        payload[j] = sw_new_slot(p->core);
        sw_write_slot(payload[j], sw_const(0));
    }
    unsigned cursor = sw_new_slot(p->core), found = sw_new_slot(p->core);
    sw_write_slot(cursor, last ? text.w[1] : sw_const(0));
    sw_write_slot(found, sw_const(0));
    uint32_t loop = cf_new_label(line), done = cf_new_label(line);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, loop);
    uint16_t pos = sw_read_slot(cursor);
    uint16_t end = last ? sw_const(0) : text.w[1];
    sw_node(OP_BRNZ, 0, 0, sw_compare(CC_EQ, pos, end), WIRE_NONE, WIRE_NONE, done);
    uint16_t next = sw_index_step(p, text, pos, last, line);
    SwVal item = sw_string_view(p, text, last ? next : pos, last ? pos : next, SW_T_CHARACTER, line);
    uint16_t equal = predicate ? sw_character_predicate(p, item, line) :
                                 sw_string_compare(p, item, needle, "==", line).w[0];
    if (parens) sw_expect_sym(p, ")");
    for (int j = 0; element && j < 2; j++)
        sw_write_slot(payload[j], sw_node(OP_MUX, FLAG_PURE, 0, item.w[j], sw_const(0), equal, 0));
    sw_write_slot(found, equal);
    sw_write_slot(cursor, last ? next : sw_node(OP_MUX, FLAG_PURE, 0, pos, next, equal, 0));
    sw_node(OP_BRZ, 0, 0, equal, WIRE_NONE, WIRE_NONE, loop);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
    if (element)
        return (SwVal){.type = sw_type_intern(p, SW_T_OPTIONAL, 0, character), .n = 3,
                       .w = {sw_read_slot(found), sw_read_slot(payload[0]), sw_read_slot(payload[1])}};
    int index = sw_type_intern(p, SW_T_STRING_INDEX, 0, 0);
    return (SwVal){.type = sw_type_intern(p, SW_T_OPTIONAL, 0, index), .n = 2,
                   .w = {sw_read_slot(found), sw_read_slot(cursor)}};
}


SwVal sw_unary_transform(SwiftParser *p, SwVal item, int line) {
    SwToken owner = p->lex.t;
    SwLexer look = p->lex;
    sw_next(&look);
    if (!strcmp(look.t.text, ".")) {
        sw_next(&look);
        SwVar *bound = sw_find_var(p, owner.text);
        if (!bound && p->imports_foundation && !strcmp(owner.text, "NSRegularExpression") &&
            !strcmp(look.t.text, "escapedPattern")) {
            sw_next(&p->lex);
            return sw_foundation_regex(p, &item, line);
        }
        if (bound && bound->type == SW_TYPE_STRING && item.type == SW_TYPE_STRING &&
            look.t.kind == SW_ID && !strcmp(look.t.text, "contains")) {
            p->lex = look;
            sw_next(&p->lex);
            return sw_string_contains(p, sw_read_var(p, bound), item, line);
        }
        if (bound && bound->type >= 0 && p->types[bound->type].kind == SW_T_SET &&
            look.t.kind == SW_ID && !strcmp(look.t.text, "contains")) {
            p->lex = look;
            sw_next(&p->lex);
            return sw_dict_access(p, sw_read_var(p, bound), item, NULL, line);
        }
        if (!bound && !strcmp(owner.text, "Self")) {
            int scope = p->static_owner ? p->static_owner : p->type_scope;
            if (scope) sw_type_display(p, scope, owner.text, sizeof(owner.text));
        }
        if (!bound && look.t.kind == SW_ID) {
            int type = sw_named_type(p, owner.text);
            if (sw_is_enum(p, type)) {
                SwEnum *en = &p->enums[p->types[type].ref];
                for (int i = 0; i < en->ncases; i++) {
                    SwEnumCase *ec = &en->cases[i];
                    if (strcmp(ec->name, look.t.text) || ec->nfields != 1 || ec->field_types[0] != item.type)
                        continue;
                    p->lex = look;
                    sw_next(&p->lex);
                    return sw_unary_case(p, en, ec, item, line);
                }
            }
        }
        if (look.t.kind == SW_ID && !strcmp(look.t.text, "init")) {
            int type = sw_named_type(p, owner.text);
            SwInitializer *list = NULL;
            if (sw_is_enum(p, type)) list = p->enums[p->types[type].ref].initializers;
            if (sw_is_struct(p, type)) list = p->structs[p->types[type].ref].initializers;
            p->lex = look;
            sw_next(&p->lex);
            if (type == SW_TYPE_INT) {
                int exact = sw_accept_sym(p, "(");
                if (exact) {
                    sw_expect_word(p, "exactly");
                    sw_expect_sym(p, ":");
                    sw_expect_sym(p, ")");
                }
                return sw_int_initializer(p, item, exact, 10, line);
            }
            if (type == SW_TYPE_DOUBLE && (sw_is_string(p, item.type) || p->types[item.type].kind == SW_T_SUBSTRING))
                return sw_parse_double(p, item, line);
            if (type == SW_TYPE_DOUBLE || type == SW_TYPE_FLOAT)
                return sw_float_convert(p, item, type, line);
            if (type == SW_TYPE_STRING && (item.type == SW_TYPE_STRING || item.type == SW_TYPE_INT || sw_fixed_integer(p, item.type) ||
                p->types[item.type].kind == SW_T_SUBSTRING || p->types[item.type].kind == SW_T_CHARACTER))
                return sw_stringify(p, item, line);
            sw_expect_sym(p, "(");
            SwToken label = p->lex.t;
            sw_next(&p->lex);
            sw_expect_sym(p, ":");
            if (type >= 0 && p->types[type].kind == SW_T_DATE) {
                sw_expect_sym(p, ")");
                return sw_date_from_interval(p, label.text, item, line);
            }
            for (SwInitializer *init = list; init; init = init->next)
                if (init->nparams == 1 && init->types[0] == item.type && !strcmp(init->labels[0], label.text))
                    return sw_call_initializer(p, type, 0, line, list, init, owner.text, &item, 1);
            sw_die(line, "no matching unary initializer for '%s'", owner.text);
        }
    }
    SwVar *local = sw_find_var(p, owner.text);
    if (local && local->local_function.line && !strcmp(look.t.text, ")")) {
        p->lex = look;
        return sw_local_call(p, local, &item, line);
    }
    if (!local && !strcmp(look.t.text, ")")) {
        SwVar *self = sw_find_var(p, "self");
        if (self && sw_is_class(p, self->type)) {
            SwClass *cd = &p->classes[p->types[self->type].ref];
            SwFunc *match = NULL;
            for (int i = 0; i < cd->nmethods; i++) {
                SwFunc *m = &cd->methods[i];
                if (strcmp(m->name, owner.text) || m->is_getter || m->is_generic ||
                    m->inout_mask || m->nparams != 1 || m->ptypes[0] != item.type) continue;
                if (match) sw_die(line, "ambiguous transform method '%s'", owner.text);
                match = m;
            }
            if (match) {
                p->lex = look;
                SwVal args[16] = {item};
                return sw_invoke_class_method(p, cd, match, sw_read_var(p, self).w[0], args, 1, NULL, 0, line);
            }
        }
    }
    SwVar *receiver = sw_find_var(p, "self");
    if (!strcmp(look.t.text, ")")) {
        int type = local ? local->type : SW_TYPE_INVALID;
        if (!local && receiver && sw_is_struct(p, receiver->type)) {
            SwStruct *sd = &p->structs[p->types[receiver->type].ref];
            int fi = sw_struct_field_index(sd, owner.text);
            if (fi >= 0) type = sd->fields[fi].type;
        } else if (!local && receiver && sw_is_class(p, receiver->type)) {
            SwClass *cd = &p->classes[p->types[receiver->type].ref];
            int fi = sw_class_field_index(cd, owner.text);
            if (fi >= 0) type = cd->fields[fi].type;
        }
        SwType callback = type >= 0 ? p->types[type] : (SwType){0};
        if (callback.kind == SW_T_CALLBACK || callback.kind == SW_T_C_CALLBACK ||
            callback.kind == SW_T_MAIN_CALLBACK) {
            if (callback.kind == SW_T_MAIN_CALLBACK && !p->in_top_level && !p->in_main_actor)
                sw_die(line, "calling a @MainActor callback requires main actor isolation");
            if (callback.ref != item.type + 1) sw_die(line, "expected a function of one transform argument");
            SwVal function = sw_primary(p);
            int native = callback.kind != SW_T_C_CALLBACK;
            SwVal arg = {0};
            sw_callback_argument(p, &arg, item, item.type, native, line);
            return sw_call_callback(p, function.w[0], arg, callback.inner, line, native);
        }
    }
    if (receiver && sw_is_struct(p, receiver->type) && !strcmp(look.t.text, ")")) {
        SwStruct *sd = &p->structs[p->types[receiver->type].ref];
        SwFunc *match = NULL;
        for (int i = 0; i < sd->nmethods; i++) {
            SwFunc *method = &sd->methods[i];
            if (strcmp(method->name, owner.text) || method->is_generic || method->is_mutating ||
                method->inout_mask || method->nparams != 1 || method->ptypes[0] != item.type) continue;
            if (match) sw_die(line, "ambiguous transform method '%s'", owner.text);
            match = method;
        }
        if (match) {
            sw_next(&p->lex);
            return sw_invoke_value_method(p, sd->name, match, sw_read_var(p, receiver), &item, 1, NULL, line);
        }
    }
    SwFunc *f = sw_transform_function(p, &item, 1, line);
    if (f->nparams != 1 || f->inout_mask || f->isolated_param || f->ptypes[0] != item.type)
        sw_die(line, "expected a function of one transform argument");
    return sw_call(p, f, &item, 1, line);
}

SwFunc *sw_transform_function(SwiftParser *p, SwVal *items, unsigned count, int line) {
    SwToken name = p->lex.t;
    if (name.kind != SW_ID) sw_die(line, "expected a named function");
    sw_next(&p->lex);
    char qualified[SW_FUNCTION_NAME_SIZE];
    if (sw_accept_sym(p, ".")) {
        if (!strcmp(name.text, "Self"))
            sw_type_display(p, p->type_scope, name.text, sizeof(name.text));
        sw_static_name(qualified, sizeof(qualified), name.text, &p->lex.t);
        sw_next(&p->lex);
    } else {
        SwGeneric *generic = NULL;
        SwFunc *method = sw_static_callable(p, &name, &generic);
        if (!method && generic) return sw_generic_instantiate(p, generic, items, count, line);
        if (!method && p->static_owner) method = sw_protocol_static(p, p->static_owner, &name);
        if (method) return method;
        snprintf(qualified, sizeof(qualified), "%s", name.text);
    }
    SwFunc *f = sw_func(p, qualified);
    if (!f) {
        SwGeneric *generic = sw_generic(p, qualified);
        if (generic) return sw_generic_instantiate(p, generic, items, count, line);
    }
    if (!f) sw_die(line, "unknown function '%s'", qualified);
    return f;
}

static SwFunc *sw_sort_comparator(SwiftParser *p, int elem, int line) {
    SwVal items[] = {{.type = elem}, {.type = elem}};
    SwFunc *f = sw_transform_function(p, items, 2, line);
    sw_expect_sym(p, ")");
    if (f->nparams != 2 || f->ptypes[0] != elem || f->ptypes[1] != elem ||
        f->ret_type != SW_TYPE_BOOL || f->inout_mask || f->is_extern || f->isolated_param)
        sw_die(line, "expected a synchronous (Element, Element) -> Bool comparator '%s'", f->name);
    if (f->main_actor && !p->in_top_level && !p->in_main_actor)
        sw_die(line, "comparator requires main actor isolation");
    return f;
}

/* Lower the nonescaping comparator in the binary search loop. Captures
 * resolve against the enclosing scope and each matching arm exits locally. */
static uint16_t sw_sort_closure(SwiftParser *p, int elem, uint16_t lhs, uint16_t rhs, int line) {
    unsigned saved = p->var_count;
    char names[2][48] = {"$0", "$1"};
    SwLexer look = p->lex;
    sw_next(&look);
    if (p->lex.t.kind == SW_ID && !strcmp(look.t.text, ",")) {
        for (int k = 0; k < 2; k++) {
            if (k) sw_expect_sym(p, ",");
            if (p->lex.t.kind != SW_ID) sw_die(line, "expected a comparator parameter");
            cf_str_copy(names[k], sizeof(names[k]), p->lex.t.text);
            sw_next(&p->lex);
        }
        sw_expect_word(p, "in");
    }
    for (int k = 0; k < 2; k++) {
        SwVal item = {.type = elem, .n = sw_type_nvals(p, elem)};
        for (int j = 0; j < item.n; j++)
            item.w[j] = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), k ? rhs : lhs, WIRE_NONE, WIRE_NONE, j*8);
        sw_add_local(p, names[k], elem, (SwVal){.type = SW_TYPE_INVALID}, line);
        sw_write_var(p, &p->vars[p->var_count-1], item);
    }
    SwCleanup scope;
    sw_cleanup_begin(p, &scope);
    SwVal value = sw_transform_body(p, SW_TYPE_BOOL, elem, 0, line);
    uint16_t result = sw_bool_wire(p, value, "sort comparator", line);
    sw_expect_sym(p, "}");
    sw_cleanup_end(p, &scope, line);
    p->var_count = saved;
    return result;
}

/* Insert after equal elements. Sort addresses so wide indirect arguments
 * go straight to the comparator and each payload is copied only once. */
static SwVal sw_array_sorted(SwiftParser *p, SwVal v, int line) {
    int range = sw_is_range(p, v.type);
    int elem = range ? SW_TYPE_INT : sw_collection_element(p, v.type);
    int width = sw_type_nvals(p, elem);
    int view = p->types[v.type].kind == SW_T_VALUES || p->types[v.type].kind == SW_T_KEYS ||
               p->types[v.type].kind == SW_T_SET;
    int parens = sw_accept_sym(p, "(");
    int natural = parens && sw_accept_sym(p, ")");
    if (parens && !natural) {
        sw_expect_word(p, "by");
        sw_expect_sym(p, ":");
    }
    SwFunc *f = NULL;
    uint16_t callback = WIRE_NONE;
    if (!natural && !sw_accept_sym(p, "{")) {
        SwLexer look = p->lex;
        SwVar *local = look.t.kind == SW_ID ? sw_find_var(p, look.t.text) : NULL;
        sw_next(&look);
        while (!strcmp(look.t.text, ".")) {
            sw_next(&look);
            sw_next(&look);
        }
        if (local || !strcmp(look.t.text, "(")) {
            /* Evaluate a comparator factory once, even for an empty input. */
            int args[] = {elem, elem};
            int type = sw_type_intern(p, SW_T_CALLBACK, sw_callback_parameters(p, args, 2), SW_TYPE_BOOL);
            SwVal fn = local && local->local_function.line && !strcmp(look.t.text, ")")
                ? sw_local_callback(p, local, type, line, NULL)
                : sw_convert(p, sw_typed_expr(p, type), type, line);
            if (local && local->local_function.line && !strcmp(look.t.text, ")")) sw_next(&p->lex);
            callback = fn.w[0];
            sw_expect_sym(p, ")");
        } else f = sw_sort_comparator(p, elem, line);
    }
    uint16_t size = v.w[1];
    if (range) {
        SwType bounds = p->types[v.type];
        if (bounds.ref != SW_TYPE_INT) sw_die(line, "sorted requires an Int range");
        sw_index_check(sw_compare(CC_LE, v.w[0], size), line);
        size = sw_node(OP_SUB, FLAG_PURE, 0, size, v.w[0], WIRE_NONE, 0);
        sw_index_check(sw_compare(CC_LO, size, sw_const(INT64_MAX / 2)), line);
        if (bounds.inner) size = sw_node(OP_ADD, FLAG_PURE, 0, size, sw_const(1), WIRE_NONE, 0);
    }
    uint16_t words = sw_node(OP_MUL, FLAG_PURE, 0, size, sw_const(width + 1), WIRE_NONE, 0);
    uint16_t order = sw_field_arena_alloc_words(p, sw_node(OP_MUX, FLAG_PURE, 0, words, sw_const(1), size, 0), line);
    uint16_t output = sw_array_elem_addr(p, order, size, line);
    unsigned index = sw_new_slot(p->core), low = sw_new_slot(p->core), high = sw_new_slot(p->core);
    sw_write_slot(index, sw_const(0));
    uint32_t loop = cf_new_label(line), search = cf_new_label(line), shift = cf_new_label(line);
    uint32_t move = cf_new_label(line), insert = cf_new_label(line), copy = cf_new_label(line);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, loop);
    uint16_t i = sw_read_slot(index);
    sw_node(OP_BRZ, 0, 0, sw_compare(CC_LO, i, size), WIRE_NONE, WIRE_NONE, copy);
    uint16_t item;
    if (range) {
        /* Generate range elements in the scratch half as the sort visits
         * them. The gather pass can overwrite each consumed pointer. */
        item = sw_array_elem_addr(p, output, i, line);
        uint16_t value = sw_node(OP_ADD, FLAG_PURE, 0, v.w[0], i, WIRE_NONE, 0);
        sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), item, WIRE_NONE, value, 0);
    } else item = sw_sequence_address(p, v, i, width, line);
    sw_write_slot(low, sw_const(0));
    sw_write_slot(high, i);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, search);
    uint16_t lo = sw_read_slot(low), hi = sw_read_slot(high);
    sw_node(OP_BRZ, 0, 0, sw_compare(CC_LO, lo, hi), WIRE_NONE, WIRE_NONE, shift);
    uint16_t sum = sw_node(OP_ADD, FLAG_PURE, 0, lo, hi, WIRE_NONE, 0);
    uint16_t mid = sw_node(OP_LSR, FLAG_PURE, 0, sum, sw_const(1), WIRE_NONE, 0);
    uint16_t ptr = sw_array_elem_addr(p, order, mid, line);
    uint16_t other = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), ptr, WIRE_NONE, WIRE_NONE, 0);
    uint16_t before;
    if (natural) {
        SwVal lhs = {.type = elem, .n = width}, rhs = lhs;
        for (int j = 0; j < width; j++) {
            lhs.w[j] = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), item, WIRE_NONE, WIRE_NONE, j*8);
            rhs.w[j] = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), other, WIRE_NONE, WIRE_NONE, j*8);
        }
        before = sw_binary(p, lhs, "<", rhs, line).w[0];
    } else if (!f && callback == WIRE_NONE) {
        before = sw_sort_closure(p, elem, item, other, line);
        if (parens) sw_expect_sym(p, ")");
    } else {
        uint16_t args[MAX_CALL_ARGS] = {item, other};
        int argc = 2;
        if (!sw_indirect_value(width)) {
            if (width * 2 > MAX_CALL_ARGS) sw_die(line, "too many comparator arguments");
            argc = width * 2;
            for (int j = 0; j < width; j++) {
                args[j] = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), item, WIRE_NONE, WIRE_NONE, j*8);
                args[j+width] = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), other, WIRE_NONE, WIRE_NONE, j*8);
            }
        }
        if (f) before = sw_call_raw(p, f->core, args, argc, line);
        else {
            SwVal pair = {.n = argc};
            memcpy(pair.w, args, argc * sizeof(*args));
            before = sw_call_callback(p, callback, pair, SW_TYPE_BOOL, line, 1).w[0];
        }
    }
    uint16_t next = sw_node(OP_ADD, FLAG_PURE, 0, mid, sw_const(1), WIRE_NONE, 0);
    sw_write_slot(low, sw_node(OP_MUX, FLAG_PURE, 0, lo, next, before, 0));
    sw_write_slot(high, sw_node(OP_MUX, FLAG_PURE, 0, mid, hi, before, 0));
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, search);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, shift);
    sw_write_slot(high, i);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, move);
    uint16_t j = sw_read_slot(high);
    uint16_t slot = sw_array_elem_addr(p, order, j, line);
    sw_node(OP_BRZ, 0, 0, sw_compare(CC_LO, lo, j), WIRE_NONE, WIRE_NONE, insert);
    uint16_t prev = sw_node(OP_SUB, FLAG_PURE, 0, j, sw_const(1), WIRE_NONE, 0);
    ptr = sw_array_elem_addr(p, order, prev, line);
    uint16_t prior = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), ptr, WIRE_NONE, WIRE_NONE, 0);
    sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), slot, WIRE_NONE, prior, 0);
    sw_write_slot(high, prev);
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, move);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, insert);
    sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), slot, WIRE_NONE, item, 0);
    sw_write_slot(index, sw_node(OP_ADD, FLAG_PURE, 0, i, sw_const(1), WIRE_NONE, 0));
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, loop);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, copy);
    if (range) output = order;
    uint32_t gather = cf_new_label(line), done = cf_new_label(line);
    sw_write_slot(index, sw_const(0));
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, gather);
    i = sw_read_slot(index);
    sw_node(OP_BRZ, 0, 0, sw_compare(CC_LO, i, size), WIRE_NONE, WIRE_NONE, done);
    ptr = sw_array_elem_addr(p, order, i, line);
    item = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), ptr, WIRE_NONE, WIRE_NONE, 0);
    uint16_t offset = sw_node(OP_MUL, FLAG_PURE, 0, i, sw_const(width), WIRE_NONE, 0);
    sw_array_copy_dynamic(p, sw_array_elem_addr(p, output, offset, line), item, sw_const(width), line);
    sw_write_slot(index, sw_node(OP_ADD, FLAG_PURE, 0, i, sw_const(1), WIRE_NONE, 0));
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, gather);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
    return (SwVal){.type = (view || range) ? sw_array_type(p, elem, line) : v.type, .n = 2, .w = {output, size}};
}

uint16_t sw_slice_count(SwiftParser *p, int drop, int line) {
    sw_expect_sym(p, "(");
    uint16_t count = sw_const(1);
    if (!drop || !sw_accept_sym(p, ")")) {
        SwVal n = sw_typed_expr(p, SW_TYPE_INT);
        sw_expect_sym(p, ")");
        if (n.type != SW_TYPE_INT) sw_die(line, "expected Int slice count");
        count = n.w[0];
        sw_index_check(sw_compare(CC_GE, count, sw_const(0)), line);
    }
    return count;
}

static uint16_t sw_data_prefix_end(SwiftParser *p, SwVal data, int line) {
    int closed = sw_accept_sym(p, "...");
    if (!closed) sw_expect_sym(p, "..<");
    uint16_t end = sw_int_wire(p, sw_expr(p, 1), "Data range bound", line);
    sw_index_check(sw_compare(closed ? CC_LO : CC_LS, end, data.w[1]), line);
    return closed ? sw_node(OP_ADD, FLAG_PURE, 0, end, sw_const(1), WIRE_NONE, 0) : end;
}

static SwVal sw_array_window(SwiftParser *p, SwVal v, const char *field, int line) {
    int range = sw_is_range(p, v.type);
    int data = p->types[v.type].kind == SW_T_DATA;
    int elem = range || data || sw_is_array(p, v.type) ? SW_TYPE_INT : p->types[v.type].inner;
    if (sw_managed_type(p, elem)) sw_die(line, "managed slice elements are unsupported");
    int drop = field[0] == 'd';
    int predicate = !strcmp(field, "drop");
    if (!range && !data && !strcmp(field, "prefix")) {
        SwLexer look = p->lex;
        if (!strcmp(look.t.text, "(")) sw_next(&look);
        predicate = !strcmp(look.t.text, "while") || !strcmp(p->lex.t.text, "{");
    }
    uint16_t count;
    if (predicate) {
        SwVal source = v.n == 3 ? sw_rebase_slice(p, v, line) : v;
        count = sw_array_transform(p, source, SW_PREFIX_COUNT, line).w[0];
    } else count = sw_slice_count(p, drop, line);
    uint16_t start = range ? v.w[0] : v.n == 3 ? v.w[2] : sw_const(0), end = v.w[1];
    uint16_t length = sw_node(OP_SUB, FLAG_PURE, 0, end, start, WIRE_NONE, 0);
    count = sw_node(OP_MUX, FLAG_PURE, 0, count, length, sw_compare(CC_LO, count, length), 0);
    if (!strcmp(field, "dropFirst") || !strcmp(field, "drop"))
        start = sw_node(OP_ADD, FLAG_PURE, 0, start, count, WIRE_NONE, 0);
    else if (!strcmp(field, "dropLast"))
        end = sw_node(OP_SUB, FLAG_PURE, 0, end, count, WIRE_NONE, 0);
    else if (!strcmp(field, "prefix"))
        end = sw_node(OP_ADD, FLAG_PURE, 0, start, count, WIRE_NONE, 0);
    else start = sw_node(OP_SUB, FLAG_PURE, 0, end, count, WIRE_NONE, 0);
    if (data) {
        uint16_t base = sw_array_elem_addr(p, v.w[0], start, line);
        uint16_t size = sw_node(OP_SUB, FLAG_PURE, 0, end, start, WIRE_NONE, 0);
        return (SwVal){.type = v.type, .n = 2, .w = {base, size}};
    }
    if (range) return (SwVal){.type = v.type, .n = 2, .w = {start, end}};
    return (SwVal){.type = sw_type_intern(p, SW_T_VALUE_SLICE, 0, elem), .n = 3,
                   .w = {v.w[0], end, start}};
}

static SwVal sw_string_split(SwiftParser *p, SwVal s, int components, int line) {
    int path = p->types[s.type].kind == SW_T_URL;
    int trailing = !path && !components && p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "{");
    if (!path && !trailing) sw_expect_sym(p, "(");
    uint16_t separator = WIRE_NONE, limit = WIRE_NONE, omit = WIRE_NONE;
    SwLexer predicate = {0};
    SwVal delimiter = {0};
    int spaces = 0, lines = 0;
    if (path) {
        separator = sw_const('/');
        s = sw_url_member(p, s, "path", line);
    } else if (components) {
        sw_expect_word(p, "separatedBy");
        sw_expect_sym(p, ":");
        if (sw_accept_sym(p, ".")) {
            int both = !strcmp(p->lex.t.text, "whitespacesAndNewlines");
            spaces = both || !strcmp(p->lex.t.text, "whitespaces");
            lines = both || !strcmp(p->lex.t.text, "newlines");
            if (!spaces && !lines) sw_die(line, "expected a character set separator");
            sw_next(&p->lex);
        } else delimiter = sw_convert(p, sw_expr(p, 1), SW_TYPE_STRING, line);
        omit = sw_const(0);
    } else {
        int literal = !trailing && !strcmp(p->lex.t.text, "separator");
        if (literal) {
            sw_next(&p->lex);
            sw_expect_sym(p, ":");
            SwVal ch = sw_convert(p, sw_expr(p, 1), sw_type_intern(p, SW_T_CHARACTER, 0, 0), line);
            separator = sw_scalar_code(p, ch, line);
        }
        while (!trailing && (literal ? sw_accept_sym(p, ",") : strcmp(p->lex.t.text, "whereSeparator"))) {
            int max = !strcmp(p->lex.t.text, "maxSplits");
            sw_expect_word(p, max ? "maxSplits" : "omittingEmptySubsequences");
            sw_expect_sym(p, ":");
            SwVal arg = sw_expr(p, 1);
            if (max) {
                limit = sw_int_wire(p, arg, "maxSplits", line);
                sw_index_check(sw_compare(CC_GE, limit, sw_const(0)), line);
            } else omit = sw_bool_wire(p, arg, "omittingEmptySubsequences", line);
            if (!literal) sw_expect_sym(p, ",");
        }
        if (!literal) {
            if (!trailing) {
                sw_expect_word(p, "whereSeparator");
                sw_expect_sym(p, ":");
            }
            if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "{")) {
                predicate = p->lex;
                sw_skip_block(p);
            } else {
                sw_expect_sym(p, "\\");
                sw_expect_sym(p, ".");
                if (!strcmp(p->lex.t.text, "isNewline")) {
                    lines = 1;
                    sw_next(&p->lex);
                } else sw_expect_word(p, "isWhitespace");
            }
        }
    }
    if (!path && !trailing) sw_expect_sym(p, ")");
    /* A count-only consumer needs no array of substring descriptors. */
    SwLexer look = p->lex;
    int counting = sw_accept_sym(p, ".") && p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "count");
    if (counting) sw_next(&p->lex);
    else p->lex = look;
    uint16_t base = WIRE_NONE;
    if (!counting) {
        if (components) s = sw_copy_aggregate_field(p, s, SW_TYPE_STRING, line);
        uint16_t words = sw_node(OP_ADD, FLAG_PURE, 0, s.w[1], sw_const(1), WIRE_NONE, 0);
        if (omit != WIRE_NONE || path) words = sw_node(OP_ADD, FLAG_PURE, 0, words, words, WIRE_NONE, 0);
        base = sw_field_arena_alloc_words(p, words, line);
    }
    unsigned cursor = sw_new_slot(p->core), start = sw_new_slot(p->core), count = sw_new_slot(p->core);
    /* File URLs store an absolute path. Its leading slash is the first
     * component, including when the path is just the root directory. */
    if (path && !counting) {
        sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), base, WIRE_NONE, s.w[0], 0);
        sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), base, WIRE_NONE, sw_const(1), 8);
    }
    sw_write_slot(cursor, sw_const(path));
    sw_write_slot(start, sw_const(path));
    sw_write_slot(count, sw_const(path));
    uint32_t loop = cf_new_label(line), emit = cf_new_label(line), next = cf_new_label(line);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, loop);
    uint16_t pos = sw_read_slot(cursor);
    if (limit != WIRE_NONE)
        pos = sw_node(OP_MUX, FLAG_PURE, 0, pos, s.w[1], sw_compare(CC_LO, sw_read_slot(count), limit), 0);
    uint16_t end = sw_compare(CC_EQ, pos, s.w[1]);
    sw_node(OP_BRNZ, 0, 0, end, WIRE_NONE, WIRE_NONE, emit);
    uint16_t addr = sw_array_elem_addr(p, s.w[0], pos, line);
    uint16_t lead = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), addr, WIRE_NONE, WIRE_NONE, 0);
    uint16_t width = sw_utf8_next(sw_const(0), lead);
    uint16_t after = sw_node(OP_ADD, FLAG_PURE, 0, pos, width, WIRE_NONE, 0);
    sw_index_check(sw_compare(CC_LS, after, s.w[1]), line);
    sw_write_slot(cursor, after);
    SwVal scalar = {.n = 2, .w = {addr, width}};
    uint16_t match;
    if (spaces || lines) {
        match = sw_whitespace(sw_scalar_code(p, scalar, line), spaces, lines, 1);
    } else if (components) {
        SwVal tail = sw_string_view(p, s, pos, s.w[1], SW_T_STRING, line);
        uint16_t prefix = sw_string_has_affix(p, tail, delimiter, 0, line).w[0];
        match = sw_node(OP_AND, FLAG_PURE | FLAG_BOOL, 0, prefix,
                        sw_compare(CC_NE, delimiter.w[1], sw_const(0)), WIRE_NONE, 0);
        uint16_t skip = sw_node(OP_ADD, FLAG_PURE, 0, pos, delimiter.w[1], WIRE_NONE, 0);
        sw_write_slot(cursor, sw_node(OP_MUX, FLAG_PURE, 0, skip, after, match, 0));
    } else if (predicate.src) {
        SwLexer saved = p->lex;
        p->lex = predicate;
        match = sw_character_predicate(p, scalar, line);
        p->lex = saved;
    } else {
        uint16_t code = sw_scalar_code(p, scalar, line);
        match = separator == WIRE_NONE ? sw_whitespace(code, 1, 1, 0) : sw_compare(CC_EQ, code, separator);
    }
    sw_node(OP_BRZ, 0, 0, match, WIRE_NONE, WIRE_NONE, loop);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, emit);
    uint16_t first = sw_read_slot(start);
    uint16_t len = sw_node(OP_SUB, FLAG_PURE, 0, pos, first, WIRE_NONE, 0);
    uint16_t keep = omit == WIRE_NONE ? len : sw_node(OP_MUX, FLAG_PURE, 0, len, sw_const(1), omit, 0);
    sw_node(OP_BRZ, 0, 0, keep, WIRE_NONE, WIRE_NONE, next);
    uint16_t n = sw_read_slot(count);
    if (!counting) {
        uint16_t offset = sw_node(OP_ADD, FLAG_PURE, 0, n, n, WIRE_NONE, 0);
        uint16_t dest = sw_array_elem_addr(p, base, offset, line);
        sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), dest, WIRE_NONE, sw_array_elem_addr(p, s.w[0], first, line), 0);
        sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), dest, WIRE_NONE, len, 8);
    }
    sw_write_slot(count, sw_node(OP_ADD, FLAG_PURE, 0, n, sw_const(1), WIRE_NONE, 0));
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, next);
    sw_write_slot(start, sw_read_slot(cursor));
    sw_node(OP_BRZ, 0, 0, end, WIRE_NONE, WIRE_NONE, loop);
    if (counting) return (SwVal){.type = SW_TYPE_INT, .n = 1, .w = {sw_read_slot(count)}};
    int elem = components || path ? SW_TYPE_STRING : sw_type_intern(p, SW_T_SUBSTRING, 0, 0);
    return (SwVal){.type = sw_array_type(p, elem, line), .n = 2, .w = {base, sw_read_slot(count)}};
}

static uint16_t sw_string_cut(SwiftParser *p, SwVal s, uint16_t start, uint16_t count,
                              int back, int strict, int line) {
    unsigned cursor = sw_new_slot(p->core), remaining = sw_new_slot(p->core);
    sw_write_slot(cursor, back ? s.w[1] : start);
    sw_write_slot(remaining, count);
    uint32_t loop = cf_new_label(line), done = cf_new_label(line);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, loop);
    uint16_t left = sw_read_slot(remaining), pos = sw_read_slot(cursor);
    sw_node(OP_BRZ, 0, 0, left, WIRE_NONE, WIRE_NONE, done);
    uint16_t more = back ? sw_compare(CC_LO, start, pos) : sw_compare(CC_LO, pos, s.w[1]);
    sw_node(OP_BRZ, 0, 0, more, WIRE_NONE, WIRE_NONE, done);
    sw_write_slot(cursor, sw_index_step(p, s, pos, back, line));
    sw_write_slot(remaining, sw_node(OP_SUB, FLAG_PURE, 0, left, sw_const(1), WIRE_NONE, 0));
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, loop);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
    if (strict) sw_index_check(sw_compare(CC_EQ, sw_read_slot(remaining), sw_const(0)), line);
    return sw_read_slot(cursor);
}

static SwVal sw_string_window(SwiftParser *p, SwVal s, const char *field, int line) {
    int indices = p->types[s.type].kind == SW_T_STRING_INDICES;
    uint16_t start = indices ? s.w[2] : sw_const(0);
    int first = indices && !strcmp(field, "first");
    int drop_while = !strcmp(field, "drop"), contains = !strcmp(field, "contains");
    SwLexer look = p->lex;
    int wrapped = !strcmp(look.t.text, "(");
    if (wrapped) sw_next(&look);
    if (first || contains || drop_while || (!strcmp(field, "prefix") &&
        (!strcmp(p->lex.t.text, "{") || (wrapped && !strcmp(look.t.text, "while"))))) {
        if (wrapped) {
            sw_expect_sym(p, "(");
            sw_expect_word(p, first || contains ? "where" : "while");
            sw_expect_sym(p, ":");
        }
        unsigned cursor = sw_new_slot(p->core);
        sw_write_slot(cursor, start);
        uint32_t loop = cf_new_label(line), done = cf_new_label(line);
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, loop);
        uint16_t pos = sw_read_slot(cursor);
        sw_node(OP_BRZ, 0, 0, sw_compare(CC_LO, pos, s.w[1]), WIRE_NONE, WIRE_NONE, done);
        uint16_t after = sw_index_step(p, s, pos, 0, line);
        SwVal ch = first ? (SwVal){.type = sw_type_intern(p, SW_T_STRING_INDEX, 0, 0),
                                   .n = 1, .w = {pos}} :
                           sw_string_view(p, s, pos, after, SW_T_CHARACTER, line);
        uint16_t keep;
        if (!first && sw_accept_sym(p, "\\")) {
            sw_expect_sym(p, ".");
            int spaces = !strcmp(p->lex.t.text, "isWhitespace");
            if (!spaces && strcmp(p->lex.t.text, "isNewline")) sw_die(line, "unknown Character predicate");
            sw_next(&p->lex);
            keep = sw_whitespace(sw_scalar_code(p, ch, line), spaces, 1, 0);
        } else keep = sw_character_predicate(p, ch, line);
        if (wrapped) sw_expect_sym(p, ")");
        sw_node(first || contains ? OP_BRNZ : OP_BRZ, 0, 0, keep, WIRE_NONE, WIRE_NONE, done);
        sw_write_slot(cursor, after);
        sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, loop);
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
        if (first) return (SwVal){.type = sw_type_intern(p, SW_T_OPTIONAL, 0, ch.type), .n = 2,
                                  .w = {sw_compare(CC_LO, pos, s.w[1]), pos}};
        if (contains) return (SwVal){.type = SW_TYPE_BOOL, .n = 1, .w = {sw_compare(CC_LO, pos, s.w[1])}};
        return sw_string_view(p, s, drop_while ? pos : sw_const(0), drop_while ? s.w[1] : pos, SW_T_SUBSTRING, line);
    }
    int drop = field[0] == 'd';
    int back = !strcmp(field, "dropLast") || !strcmp(field, "suffix");
    uint16_t count = sw_slice_count(p, drop, line);
    uint16_t pos = sw_string_cut(p, s, start, count, back, 0, line);

    if (!drop) back = !back;
    if (indices) {
        s.w[back ? 1 : 2] = pos;
        return s;
    }
    return sw_string_view(p, s, back ? start : pos, back ? pos : s.w[1], SW_T_SUBSTRING, line);
}

static SwVal sw_string_subscript(SwiftParser *p, SwVal s, int line) {
    sw_expect_sym(p, "[");
    int index = sw_type_intern(p, SW_T_STRING_INDEX, 0, 0);
    int prefix = sw_accept_sym(p, "..<");
    int through = !prefix && sw_accept_sym(p, "...");
    if (through && sw_accept_sym(p, "]"))
        return sw_string_view(p, s, sw_const(0), s.w[1], SW_T_SUBSTRING, line);
    SwVal key = sw_expr(p, 1);
    int suffix = !prefix && !through && sw_accept_sym(p, "...");
    sw_expect_sym(p, "]");
    if (prefix || through || suffix) {
        if (key.type != index) sw_die(line, "String slice bound requires String.Index");
        sw_index_boundary(p, s, key.w[0], line);
        uint16_t hi = through ? sw_index_step(p, s, key.w[0], 0, line) : key.w[0];
        return sw_string_view(p, s, suffix ? key.w[0] : sw_const(0), suffix ? s.w[1] : hi, SW_T_SUBSTRING, line);
    }
    int range = sw_is_range(p, key.type);
    if ((range ? p->types[key.type].ref : key.type) != index)
        sw_die(line, "String subscript requires String.Index or a range of string indices");
    uint16_t lo = key.w[0], hi;
    if (range) {
        sw_index_boundary(p, s, lo, line);
        hi = key.w[1];
        if (p->types[key.type].inner) hi = sw_index_step(p, s, hi, 0, line);
        else sw_index_boundary(p, s, hi, line);
        sw_index_check(sw_compare(CC_LS, lo, hi), line);
    } else hi = sw_index_step(p, s, lo, 0, line);
    return sw_string_view(p, s, lo, hi, range ? SW_T_SUBSTRING : SW_T_CHARACTER, line);
}

static uint16_t sw_icu_scalar(SwiftParser *p, uint16_t code, const char *symbol, int floating, int line) {
    uint16_t open[] = {sw_url_cstring("/usr/lib/libicucore.A.dylib"), sw_const(1)};
    uint16_t lib = sw_call_import(p, cf_objc_extern("dlopen", '@', "*i"), open, 2);
    sw_require_objc(lib, line);
    uint16_t lookup[] = {lib, sw_url_cstring(symbol)};
    uint16_t fn = sw_call_import(p, cf_objc_extern("dlsym", '@', "@*"), lookup, 2);
    sw_require_objc(fn, line);
    uint16_t arg = sw_node(OP_ARG, 0, 0, code, WIRE_NONE, WIRE_NONE, 8);
    g_cf.nodes[arg].next = UINT16_MAX;
    uint16_t result = sw_node(OP_CALL_IND, floating ? FLAG_FLOAT : 0, 1, fn, WIRE_NONE, WIRE_NONE, floating ? 2 : 0);
    g_cf.nodes[result].next = 0;
    sw_call_import(p, cf_objc_extern("dlclose", 'i', "@"), &lib, 1);
    return result;
}

static SwVal sw_scalar_property(SwiftParser *p, SwVal scalar, int line) {
    sw_expect_sym(p, ".");
    SwToken property = p->lex.t;
    sw_next(&p->lex);
    if (!strcmp(property.text, "isEmoji") || !strcmp(property.text, "isEmojiPresentation"))
        return sw_unicode_match(p, scalar, !strcmp(property.text, "isEmoji") ?
                                "\\p{Emoji}" : "\\p{Emoji_Presentation}", line);
    if (strcmp(property.text, "generalCategory")) sw_die(line, "unknown scalar property '%s'", property.text);
    if (!cf_target_darwin() || (g_cf.cli_flags & CLI_VERILOG))
        sw_die(line, "Unicode generalCategory requires native macOS");
    /* ICU UCharCategory order, with Swift's Unicode.GeneralCategory names. */
    static const char *const names[] = {
        "unassigned", "uppercaseLetter", "lowercaseLetter", "titlecaseLetter", "modifierLetter",
        "otherLetter", "nonspacingMark", "enclosingMark", "spacingMark", "decimalNumber",
        "letterNumber", "otherNumber", "spaceSeparator", "lineSeparator", "paragraphSeparator",
        "control", "format", "privateUse", "surrogate", "dashPunctuation", "openPunctuation",
        "closePunctuation", "connectorPunctuation", "otherPunctuation", "mathSymbol", "currencySymbol",
        "modifierSymbol", "otherSymbol", "initialPunctuation", "finalPunctuation"
    };
    SwEnum *en = sw_enum_find(p, "Unicode.GeneralCategory");
    if (!en) {
        if (p->enum_count == SW_MAX_ENUMS) sw_die(line, "too many enums");
        int idx = p->enum_count++;
        en = &p->enums[idx];
        memset(en, 0, sizeof(*en));
        strcpy(en->name, "Unicode.GeneralCategory");
        en->type_id = sw_type_intern(p, SW_T_ENUM, idx, 0);
        en->equatable = 1;
        en->ncases = sizeof(names) / sizeof(*names);
        for (int i = 0; i < en->ncases; i++) {
            strcpy(en->cases[i].name, names[i]);
            en->cases[i].value = i;
        }
    }
    uint16_t tag = sw_icu_scalar(p, sw_scalar_code(p, scalar, line), "u_charType", 0, line);
    return (SwVal){.type = en->type_id, .n = 1,
                   .w = {sw_node(OP_AND, FLAG_PURE, 0, tag, sw_const(255), WIRE_NONE, 0)}};
}

static SwVal sw_whole_number(SwiftParser *p, SwVal v, int line) {
    if (!cf_target_darwin() || (g_cf.cli_flags & CLI_VERILOG))
        sw_die(line, "wholeNumberValue requires native macOS");
    unsigned number = sw_new_slot(p->core), present = sw_new_slot(p->core);
    uint32_t unicode = cf_new_label(line), done = cf_new_label(line);
    sw_node(OP_BRNZ, 0, 0, sw_compare(CC_NE, v.w[1], sw_const(1)), WIRE_NONE, WIRE_NONE, unicode);
    uint16_t byte = sw_index_byte(p, v, sw_const(0), line);
    uint16_t digit = sw_node(OP_SUB, FLAG_PURE, 0, byte, sw_const('0'), WIRE_NONE, 0);
    sw_write_slot(number, digit);
    sw_write_slot(present, sw_compare(CC_LO, digit, sw_const(10)));
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, unicode);
    /* ICU returns a negative sentinel for nonnumeric scalars. Fractions
     * have a numeric value but cannot be represented by this property. */
    uint16_t code = sw_scalar_code(p, v, line);
    uint16_t fp = sw_icu_scalar(p, code, "u_getNumericValue", 1, line);
    uint16_t n = sw_node(OP_FTOI, FLAG_PURE, 0, fp, WIRE_NONE, WIRE_NONE, 0);
    uint16_t back = sw_node(OP_ITOF, FLAG_PURE | FLAG_FLOAT, 0, n, WIRE_NONE, WIRE_NONE, 0);
    uint16_t exact = sw_node(OP_FCMP, FLAG_PURE | FLAG_BOOL, CC_EQ, fp, back, WIRE_NONE, 0);
    sw_write_slot(number, n);
    sw_write_slot(present, sw_node(OP_AND, FLAG_PURE | FLAG_BOOL, 0, exact, sw_compare(CC_GE, n, sw_const(0)), WIRE_NONE, 0));
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
    return (SwVal){.type = sw_type_intern(p, SW_T_OPTIONAL, 0, SW_TYPE_INT), .n = 2,
                   .w = {sw_read_slot(present), sw_read_slot(number)}};
}

static uint16_t sw_character_class(SwiftParser *p, SwVal v, const char *field, int line) {
    int upper = !strcmp(field, "isUppercase"), lower = !strcmp(field, "isLowercase");
    int letter = !strcmp(field, "isLetter");
    /* Avoid allocating Foundation objects for ASCII identifiers. */
    unsigned result = sw_new_slot(p->core);
    uint32_t unicode = cf_new_label(line), done = cf_new_label(line);
    sw_node(OP_BRNZ, 0, 0, sw_compare(CC_NE, v.w[1], sw_const(1)), WIRE_NONE, WIRE_NONE, unicode);
    uint16_t byte = sw_index_byte(p, v, sw_const(0), line);
    if (letter) byte = sw_node(OP_OR, FLAG_PURE, 0, byte, sw_const(32), WIRE_NONE, 0);
    uint16_t offset = sw_node(OP_SUB, FLAG_PURE, 0, byte, sw_const(upper ? 'A' : letter || lower ? 'a' : '0'), WIRE_NONE, 0);
    sw_write_slot(result, sw_compare(CC_LO, offset, sw_const(letter || upper || lower ? 26 : 10)));
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, unicode);
    const char *pattern = upper ? "\\p{Uppercase}" : lower ? "\\p{Lowercase}" : letter ? "\\p{Alphabetic}" : "\\P{Numeric_Type=None}";
    sw_write_slot(result, sw_unicode_match(p, v, pattern, line).w[0]);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
    return sw_read_slot(result);
}

/* Scalar sequences share an immutable UTF-8 snapshot. Advancing a slice
 * changes its pointer and remaining byte count, never the source buffer. */
static SwVal sw_scalar_member(SwiftParser *p, SwVal v, const char *field, int line) {
    if (!strcmp(field, "map")) return sw_array_transform(p, v, SW_MAP, line);
    if (!strcmp(field, "count"))
        return (SwVal){.type = SW_TYPE_INT, .n = 1, .w = {sw_utf8_length(p, v, 0, line)}};
    if (!strcmp(field, "isEmpty"))
        return (SwVal){.type = SW_TYPE_BOOL, .n = 1, .w = {sw_compare(CC_EQ, v.w[1], sw_const(0))}};
    if (!strcmp(field, "prefix") || !strcmp(field, "suffix") ||
        !strcmp(field, "dropFirst") || !strcmp(field, "dropLast")) {
        SwVal window = sw_string_window(p, v, field, line);
        window.type = sw_type_intern(p, SW_T_SCALAR_SLICE, 0, 0);
        return window;
    }
    int text = sw_is_string(p, v.type);
    int filter = !strcmp(field, "filter");
    int all = !strcmp(field, "allSatisfy");
    if (filter || all || !strcmp(field, "contains")) {
        int wrapped = sw_accept_sym(p, "(");
        int closure = !strcmp(p->lex.t.text, "{");
        uint16_t set = WIRE_NONE, needle = WIRE_NONE;
        int keypath = filter && text && wrapped && sw_accept_sym(p, "\\");
        if (keypath) sw_expect_sym(p, ".");
        if (filter && !closure && !keypath) sw_die(line, "expected scalar filter predicate");
        if (!all && !closure && !keypath) {
            if (!wrapped) sw_die(line, "expected scalar or predicate");
            if (!strcmp(p->lex.t.text, "where") && p->imports_foundation &&
                cf_target_darwin() && !(g_cf.cli_flags & CLI_VERILOG)) {
                sw_next(&p->lex);
                sw_expect_sym(p, ":");
                if (!strcmp(p->lex.t.text, "{")) closure = 1;
                else {
                    sw_expect_word(p, "CharacterSet");
                    sw_expect_sym(p, ".");
                    sw_expect_word(p, "controlCharacters");
                    sw_expect_sym(p, ".");
                    sw_expect_word(p, "contains");
                    uint16_t cls = sw_objc_lookup(p, "objc_getClass", "NSCharacterSet");
                    set = sw_objc_send(p, "NSCharacterSet", "controlCharacterSet", cls, NULL, 0);
                }
            } else {
                SwVal value = sw_convert(p, sw_expr(p, 1), sw_type_intern(p, SW_T_SCALAR, 0, 0), line);
                needle = sw_scalar_code(p, value, line);
            }
        }
        uint16_t output = WIRE_NONE;
        unsigned written = 0;
        if (filter) {
            output = sw_field_arena_alloc_words(p, v.w[1], line);
            written = sw_new_slot(p->core);
            sw_write_slot(written, sw_const(0));
        }
        unsigned cursor = sw_new_slot(p->core);
        sw_write_slot(cursor, sw_const(0));
        uint32_t loop = cf_new_label(line), done = cf_new_label(line);
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, loop);
        uint16_t pos = sw_read_slot(cursor);
        sw_node(OP_BRZ, 0, 0, sw_compare(CC_LO, pos, v.w[1]), WIRE_NONE, WIRE_NONE, done);
        uint16_t end = sw_index_step(p, v, pos, 0, line);
        SwVal scalar = sw_string_view(p, v, pos, end, text ? SW_T_CHARACTER : SW_T_SCALAR, line);
        uint16_t hit;
        if (keypath) {
            if (!strcmp(p->lex.t.text, "isLetter") || !strcmp(p->lex.t.text, "isNumber"))
                hit = sw_character_class(p, scalar, p->lex.t.text, line);
            else if (!strcmp(p->lex.t.text, "isWhitespace") || !strcmp(p->lex.t.text, "isNewline"))
                hit = sw_whitespace(sw_scalar_code(p, scalar, line), !strcmp(p->lex.t.text, "isWhitespace"), 1, 0);
            else sw_die(line, "unknown Character predicate");
            sw_next(&p->lex);
        } else if (all || closure) hit = sw_character_predicate(p, scalar, line);
        else {
            uint16_t code = sw_scalar_code(p, scalar, line);
            hit = set == WIRE_NONE ? sw_compare(CC_EQ, code, needle) :
                  sw_objc_send(p, NULL, "longCharacterIsMember:", set, &code, 1);
        }
        if (wrapped) sw_expect_sym(p, ")");
        if (filter) {
            uint32_t skip = cf_new_label(line);
            sw_node(OP_BRZ, 0, 0, hit, WIRE_NONE, WIRE_NONE, skip);
            uint16_t offset = sw_read_slot(written);
            sw_array_copy_dynamic(p, sw_array_elem_addr(p, output, offset, line), scalar.w[0], scalar.w[1], line);
            sw_write_slot(written, sw_node(OP_ADD, FLAG_PURE, 0, offset, scalar.w[1], WIRE_NONE, 0));
            sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, skip);
        } else sw_node(all ? OP_BRZ : OP_BRNZ, 0, 0, hit, WIRE_NONE, WIRE_NONE, done);
        sw_write_slot(cursor, end);
        sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, loop);
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
        if (filter) return (SwVal){.type = text ? SW_TYPE_STRING : sw_type_intern(p, SW_T_SCALAR_ARRAY, 0, 0), .n = 2,
                                   .w = {output, sw_read_slot(written)}};
        return (SwVal){.type = SW_TYPE_BOOL, .n = 1, .w = {sw_compare(all ? CC_EQ : CC_LO, sw_read_slot(cursor), v.w[1])}};
    }
    int pop = !strcmp(field, "popFirst");
    if (pop) {
        if (p->types[v.type].kind != SW_T_SCALAR_SLICE)
            sw_die(line, "expected a Unicode scalar slice");
        sw_expect_sym(p, "(");
        sw_expect_sym(p, ")");
        int mutable_self = v.lv_var && !strcmp(v.lv_var->name, "self") && p->in_mutating_method;
        if (!v.lv_mem && (!v.lv_var || (!v.lv_var->is_var && !mutable_self)))
            sw_die(line, "popFirst requires a mutable scalar slice");
    } else if (strcmp(field, "first")) sw_die(line, "unsupported scalar sequence member '%s'", field);
    SwVal head = sw_string_first(p, v, line);
    if (pop) {
        SwVal tail = {.type = v.type, .n = 2,
                      .w = {sw_array_elem_addr(p, v.w[0], head.w[2], line),
                            sw_node(OP_SUB, FLAG_PURE, 0, v.w[1], head.w[2], WIRE_NONE, 0)}};
        sw_lv_store_wires(p, v, tail, line);
    }
    return head;
}

static int sw_default_append_follows(SwLexer look) {
    const char *tokens[] = {"default", ":", "[", "]", "]", ".", "append"};
    for (unsigned i = 0; i < sizeof(tokens) / sizeof(tokens[0]); i++) {
        if (strcmp(look.t.text, tokens[i])) return 0;
        sw_next(&look);
    }
    return 1;
}

/* In a condition a brace after .first or .last normally opens the
 * statement body. An explicit closure parameter or shorthand argument
 * instead introduces a predicate, e.g. in a parenthesized expression. */
static int sw_trailing_predicate(SwiftParser *p) {
    if (p->lex.t.kind != SW_SYM || strcmp(p->lex.t.text, "{")) return 0;
    if (!p->in_condition) return 1;
    SwLexer look = p->lex;
    sw_next(&look);
    if (look.t.kind == SW_ID) {
        SwLexer param = look;
        sw_next(&param);
        if (param.t.kind == SW_ID && !strcmp(param.t.text, "in")) return 1;
    }
    while (look.t.kind != SW_EOF) {
        if (look.t.kind == SW_SYM && (!strcmp(look.t.text, "{") || !strcmp(look.t.text, "}"))) break;
        if (look.t.kind == SW_SYM && !strcmp(look.t.text, "$")) return 1;
        sw_next(&look);
    }
    return 0;
}

/* Both ! and ? project the same storage after checking the tag. A
 * mutating method must write back to the payload, never over the tag. */
/* AUDIT[BLACK] SWIFT-05 (verified): force unwrap ! skips nil check (nil! silently yields 0/NULL) */
SwVal sw_optional_payload(SwiftParser *p, SwVal v, int line) {
    int type = p->types[v.type].inner;
    SwVal out = {.type = type, .n = sw_type_nvals(p, type)};
    if (out.n + 1 != v.n) sw_die(line, "optional value has the wrong shape");
    for (int i = 0; i < out.n; i++) out.w[i] = v.w[i + 1];
    if (v.lv_var) {
        out.lv_var = v.lv_var;
        out.lv_off = v.lv_off + 1;
    }
    if (v.lv_mem) {
        out.lv_mem = 1;
        out.lv_base = v.lv_base;
        out.lv_byte_off = v.lv_byte_off + 8;
    }
    return out;
}

/* Swift implementations of optional Foundation requirements can be
 * referenced by their complete selector. A native delegate box can have
 * no nominal tag, so match the actual class registered by CFabric. */
static SwVal sw_delegate_method(SwiftParser *p, SwVal receiver, const char *name, int line) {
    char labels[16][48];
    int count = 0;
    sw_expect_sym(p, "(");
    while (!sw_accept_sym(p, ")")) {
        if (count == 16 || p->lex.t.kind != SW_ID) sw_die(line, "expected delegate method labels");
        cf_str_copy(labels[count++], sizeof(labels[0]), p->lex.t.text);
        sw_next(&p->lex);
        sw_expect_sym(p, ":");
    }
    uint16_t obj = receiver.w[1];
    uint16_t actual = sw_call_import(p, cf_objc_extern("object_getClass", '@', "@"), &obj, 1);
    uint16_t method = sw_const(0);
    SwFunc *signature = NULL;
    int params = 0;
    for (int i = 0; i < p->class_count; i++) {
        SwClass *cd = &p->classes[i];
        if (!cd->nsobject || !sw_type_conforms(p, cd->type_id, p->types[receiver.type].ref)) continue;
        for (int j = 0; j < cd->nmethods; j++) {
            SwFunc *m = &cd->methods[j];
            if (strcmp(m->name, name) || m->nparams != count || m->is_generic || m->has_result || m->inout_mask)
                continue;
            int k = 0;
            while (k < count && !strcmp(cd->method_labels[j][k], labels[k])) k++;
            if (k != count) continue;
            int types = sw_callback_parameters(p, m->ptypes, count);
            if (signature && types != params) sw_die(line, "ambiguous delegate method '%s'", name);
            signature = m;
            params = types;
            uint16_t slot = sw_glob_addr(cd->objc_class_off);
            uint16_t cls = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), slot, WIRE_NONE, WIRE_NONE, 0);
            uint16_t address = sw_node(OP_CORE_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, m->core);
            method = sw_node(OP_MUX, FLAG_PURE, 0, address, method, sw_compare(CC_EQ, cls, actual), 0);
        }
    }
    if (!signature) sw_die(line, "no Swift implementation for delegate selector '%s'", name);
    int unit = sw_type_intern(p, SW_T_UNIT, 0, 0);
    int type = sw_type_intern(p, SW_T_CALLBACK, params, unit);
    uint16_t found = sw_compare(CC_NE, method, sw_const(0));
    uint16_t callback = sw_bound_method(p, signature, obj, method, line);
    return (SwVal){.type = sw_type_intern(p, SW_T_OPTIONAL, 0, type), .n = 2,
                   .w = {found, sw_node(OP_MUX, FLAG_PURE, 0, callback, sw_const(0), found, 0)}};
}

/* A mutating array method on dict[key]? must write back the new
 * base/count pair, while a miss skips argument evaluation altogether. */
static SwVal sw_dict_array_mutate(SwiftParser *p, SwVal dict, SwVal key, const char *name,
                                  uint32_t missing, int line) {
    if (!sw_mutable_receiver(p, dict)) sw_die(line, "expected a mutable dictionary");
    uint16_t index;
    uint16_t present = sw_dict_position(p, dict, key, &index, line);
    sw_node(OP_BRZ, 0, 0, present, WIRE_NONE, WIRE_NONE, missing);
    SwType type = p->types[dict.type];
    int prefix = sw_type_nvals(p, type.ref);
    uint16_t stride = sw_const(prefix + 2);
    uint16_t words = sw_node(OP_MUL, FLAG_PURE, 0, dict.w[1], stride, WIRE_NONE, 0);
    uint16_t base = sw_field_arena_alloc_words(p, words, line);
    sw_array_copy_dynamic(p, base, dict.w[0], words, line);
    SwVal copy = {.type = dict.type, .n = 2, .w = {base, dict.w[1]}};
    if (sw_managed_type(p, dict.type)) {
        sw_retain_value(p, copy, line);
        sw_owned_result(p, copy, line);
    }
    uint16_t off = sw_node(OP_MUL, FLAG_PURE, 0, index, stride, WIRE_NONE, 0);
    uint16_t entry = sw_array_elem_addr(p, base, off, line);
    SwVal array = {.type = type.inner, .n = 2, .lv_mem = 1, .lv_base = entry, .lv_byte_off = prefix*8};
    for (int j = 0; j < 2; j++)
        array.w[j] = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), entry, WIRE_NONE, WIRE_NONE, (prefix+j)*8);
    SwVal result = (!strcmp(name, "append") || !strcmp(name, "insert")) ?
        sw_value_array_insert(p, array, !strcmp(name, "insert"), line) : sw_value_array_remove(p, array, name, line);
    sw_lv_store_wires(p, dict, copy, line);
    return result;
}

SwVal sw_postfix(SwiftParser *p, int stop_kind) {
    int chain_line = 0;
    uint32_t missing = 0;
    SwVal v = sw_primary(p);
    for (;;) {
        /* try? wraps the complete postfix expression. A failed call skips
         * every following projection, including subscript arguments. */
        if (v.try_payload) {
            v.try_payload = 0;
            if (p->lex.t.kind == SW_SYM && (!strcmp(p->lex.t.text, ".") || !strcmp(p->lex.t.text, "["))) {
                if (!chain_line) {
                    chain_line = p->lex.t.line;
                    missing = cf_new_label(chain_line);
                }
                sw_node(OP_BRZ, 0, 0, v.w[0], WIRE_NONE, WIRE_NONE, missing);
                v = sw_optional_payload(p, v, chain_line);
            }
        }
        if (stop_kind >= 0 && v.type >= 0 && (int)p->types[v.type].kind == stop_kind) break;
        if (v.type >= 0 && p->lex.t.kind == SW_SYM) {
            int optional = sw_is_optional(p, v.type);
            int type = optional ? p->types[v.type].inner : v.type;
            if (sw_callable_field(p, type) &&
                !strcmp(p->lex.t.text, optional ? "?" : "(")) {
                v = sw_invoke_callback(p, v, optional, p->lex.t.line);
                continue;
            }
        }
        if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "[")) {
            int line = p->lex.t.line;
            if (v.type >= 0 && p->types[v.type].kind == SW_T_FILE_ATTRIBUTES) {
                v = sw_file_attribute(p, v.w[0], line);
                continue;
            }
            if (v.type >= 0 && p->types[v.type].kind == SW_T_DATA) {
                sw_expect_sym(p, "[");
                if (!strcmp(p->lex.t.text, "..<") || !strcmp(p->lex.t.text, "...")) {
                    uint16_t end = sw_data_prefix_end(p, v, line);
                    sw_expect_sym(p, "]");
                    v = (SwVal){.type = v.type, .n = 2, .w = {v.w[0], end}};
                    continue;
                }
                SwVal index = sw_expr(p, 1);
                sw_expect_sym(p, "]");
                if (index.type != SW_TYPE_INT) sw_die(line, "Data index must be Int");
                sw_index_check(sw_compare(CC_LO, index.w[0], v.w[1]), line);
                v = (SwVal){.type = sw_type_intern(p, SW_T_UINT8, 0, 0), .n = 1,
                            .w = {sw_index_byte(p, v, index.w[0], line)}};
                continue;
            }
            if (v.type >= 0 && p->types[v.type].kind == SW_T_SCALAR_ARRAY) {
                sw_expect_sym(p, "[");
                sw_expect_sym(p, "...");
                sw_expect_sym(p, "]");
                v = (SwVal){.type = sw_type_intern(p, SW_T_SCALAR_SLICE, 0, 0),
                            .n = 2, .w = {v.w[0], v.w[1]}};
                continue;
            }
            if (sw_is_string(p, v.type) || (v.type >= 0 && p->types[v.type].kind == SW_T_SUBSTRING)) {
                v = sw_string_subscript(p, v, line);
                continue;
            }
            if (sw_is_class(p, v.type)) {
                v = sw_class_subscript(p, v, 0, line);
                continue;
            }
            if (sw_is_struct(p, v.type)) {
                SwStruct *sd = &p->structs[p->types[v.type].ref];
                SwLexer look = p->lex;
                sw_next(&look);
                if (look.t.kind == SW_ID && !strcmp(look.t.text, "keyPath")) {
                    sw_next(&look);
                    if (look.t.kind == SW_SYM && !strcmp(look.t.text, ":")) {
                        p->lex = look;
                        sw_next(&p->lex);
                        SwVal key = sw_expr(p, 1);
                        sw_expect_sym(p, "]");
                        if (key.type < 0 || p->types[key.type].kind != SW_T_KEY_PATH ||
                            p->types[key.type].ref != v.type) sw_die(line, "key path root mismatch");
                        int type = p->types[key.type].inner;
                        SwVal out = {.type = type, .n = sw_type_nvals(p, type)};
                        int found = 0;
                        for (int i = 0; i < sd->nfields; i++) {
                            if (sd->fields[i].type != type) continue;
                            uint16_t match = sw_compare(CC_EQ, key.w[0], sw_const(i));
                            for (int j = 0; j < out.n; j++) {
                                uint16_t field = v.w[sd->field_off[i] + j];
                                out.w[j] = found ? sw_node(OP_MUX, FLAG_PURE, 0, field, out.w[j], match, 0) : field;
                            }
                            found = 1;
                        }
                        if (!found) sw_die(line, "no matching stored property for key path");
                        v = out;
                        continue;
                    }
                }
                if (!strcmp(sd->name, "SIMD16<UInt8>")) {
                    sw_expect_sym(p, "[");
                    SwVal index = sw_typed_expr(p, SW_TYPE_INT);
                    sw_expect_sym(p, "]");
                    uint16_t i = sw_value_array_index(p, (SwVal){.w = {0, sw_const(16)}}, index, line);
                    uint16_t low = sw_compare(CC_LO, i, sw_const(8));
                    uint16_t word = sw_node(OP_MUX, FLAG_PURE, 0, v.w[0], v.w[1], low, 0);
                    uint16_t off = sw_node(OP_AND, FLAG_PURE, 0, i, sw_const(7), WIRE_NONE, 0);
                    uint16_t shift = sw_node(OP_SHL, FLAG_PURE, 0, off, sw_const(3), WIRE_NONE, 0);
                    uint16_t bits = sw_node(OP_LSR, FLAG_PURE, 0, word, shift, WIRE_NONE, 0);
                    v = (SwVal){.type = sw_type_intern(p, SW_T_UINT8, 0, 0), .n = 1,
                                .w = {sw_node(OP_AND, FLAG_PURE, 0, bits, sw_const(255), WIRE_NONE, 0)}};
                    continue;
                }
                int mi = sw_struct_method_index(sd, "[]");
                if (mi < 0) sw_die(line, "struct '%s' has no subscript", sd->name);
                v = sw_value_call_method(p, v.type, sd->name, &sd->methods[mi], v, line);
                if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "="))
                    sw_die(line, "cannot assign to a read-only subscript");
                continue;
            }
            if (v.type >= 0 && p->types[v.type].kind == SW_T_DICT) {
                sw_next(&p->lex);
                SwVal key = sw_typed_expr(p, p->types[v.type].ref);
                if (sw_accept_sym(p, ",")) {
                    if (sw_default_append_follows(p->lex)) return sw_dict_default_modify(p, v, key, line);
                    sw_expect_word(p, "default");
                    sw_expect_sym(p, ":");
                    v = sw_coalesce(p, sw_dict_access(p, v, key, NULL, line), 0, line);
                    sw_expect_sym(p, "]");
                    continue;
                }
                sw_expect_sym(p, "]");
                if (p->types[p->types[v.type].inner].kind == SW_T_VALUE_ARRAY && !strcmp(p->lex.t.text, "?")) {
                    SwLexer look = p->lex;
                    sw_next(&look);
                    if (!strcmp(look.t.text, ".")) {
                        sw_next(&look);
                        const char *name = look.t.text;
                        if (!strcmp(name, "remove") || !strcmp(name, "popLast") || !strcmp(name, "removeFirst") ||
                            !strcmp(name, "removeLast") || !strcmp(name, "append") || !strcmp(name, "insert")) {
                            if (!chain_line) missing = cf_new_label(chain_line = line);
                            p->lex = look;
                            sw_next(&p->lex);
                            v = sw_dict_array_mutate(p, v, key, name, missing, line);
                            continue;
                        }
                    }
                }
                v = sw_dict_access(p, v, key, NULL, line);
                continue;
            }
            if (v.type >= 0 && (p->types[v.type].kind == SW_T_VALUE_ARRAY ||
                                p->types[v.type].kind == SW_T_VALUE_SLICE)) {
                sw_next(&p->lex);
                int elem = p->types[v.type].inner;
                uint16_t lower = v.n == 3 ? v.w[2] : sw_const(0);
                if (sw_accept_sym(p, "..<")) {
                    if (sw_managed_type(p, elem)) sw_die(line, "managed slice elements are unsupported");
                    uint16_t end = sw_int_wire(p, sw_expr(p, 1), "slice end", line);
                    sw_expect_sym(p, "]");
                    sw_index_check(sw_compare(CC_LS, lower, end), line);
                    sw_index_check(sw_compare(CC_LS, end, v.w[1]), line);
                    v = (SwVal){.type = sw_type_intern(p, SW_T_VALUE_SLICE, 0, elem), .n = 3,
                                .w = {v.w[0], end, lower}};
                    continue;
                }
                int full = sw_accept_sym(p, "...");
                SwVal index = full ? (SwVal){.type = SW_TYPE_INT, .n = 1, .w = {lower}} : sw_expr(p, 1);
                int suffix = full || sw_accept_sym(p, "...");
                sw_expect_sym(p, "]");
                if (suffix || sw_is_range(p, index.type)) {
                    if (sw_managed_type(p, elem)) sw_die(line, "managed slice elements are unsupported");
                    uint16_t start = index.w[0], end = v.w[1];
                    if (suffix) start = sw_int_wire(p, index, "slice start", line);
                    else {
                        if (p->types[index.type].ref != SW_TYPE_INT) sw_die(line, "expected integer slice bounds");
                        end = index.w[1];
                        if (p->types[index.type].inner) {
                            sw_index_check(sw_compare(CC_LO, end, v.w[1]), line);
                            end = sw_node(OP_ADD, FLAG_PURE, 0, end, sw_const(1), WIRE_NONE, 0);
                        }
                    }
                    sw_index_check(sw_compare(CC_LS, lower, start), line);
                    sw_index_check(sw_compare(CC_LS, start, end), line);
                    sw_index_check(sw_compare(CC_LS, end, v.w[1]), line);
                    v = (SwVal){.type = sw_type_intern(p, SW_T_VALUE_SLICE, 0, elem), .n = 3,
                                .w = {v.w[0], end, start}};
                    continue;
                }
                uint16_t i = sw_value_array_index(p, v, index, line);
                if (v.n == 3) sw_index_check(sw_compare(CC_LS, lower, i), line);
                SwVal out = {.type = elem, .n = sw_type_nvals(p, elem)};
                uint16_t pos = sw_node(OP_MUL, FLAG_PURE, 0, i, sw_const(out.n), WIRE_NONE, 0);
                uint16_t addr = sw_array_elem_addr(p, v.w[0], pos, line);
                for (int j = 0; j < out.n; j++)
                    out.w[j] = sw_node(OP_MEM_LD, FLAG_PURE, sw_mem_aux_i64(), addr, WIRE_NONE, WIRE_NONE, 8*j);
                if (sw_is_struct(p, elem) && v.n == 2 && !strcmp(p->lex.t.text, ".")) {
                    SwLexer look = p->lex;
                    sw_next(&look);
                    SwStruct *sd = &p->structs[p->types[elem].ref];
                    int fi = sw_struct_field_index(sd, look.t.text);
                    if (fi >= 0 && p->types[sd->fields[fi].type].kind == SW_T_VALUE_ARRAY) {
                        SwLexer member = look;
                        sw_next(&member);
                        if (!strcmp(member.t.text, ".")) {
                            sw_next(&member);
                            if (member.t.kind == SW_ID && !strcmp(member.t.text, "append")) {
                                if (sd->fields[fi].is_let || !sw_struct_setter_visible(p, sd, fi, line) || sd->did_set[fi])
                                    sw_die(line, "nested append requires a writable unobserved array field");
                                p->lex = member;
                                sw_next(&p->lex);
                                uint16_t off = sw_node(OP_ADD, FLAG_PURE, 0, pos, sw_const(sd->field_off[fi]), WIRE_NONE, 0);
                                v = sw_nested_array_append(p, v, sw_struct_field(p, out, fi), off, line);
                                continue;
                            }
                        }
                    }
                    int set_op = 0;
                    if (fi >= 0 && p->types[sd->fields[fi].type].kind == SW_T_SET) {
                        SwLexer member = look;
                        sw_next(&member);
                        if (!strcmp(member.t.text, ".")) {
                            sw_next(&member);
                            if (member.t.kind == SW_ID && (!strcmp(member.t.text, "insert") ||
                                                           !strcmp(member.t.text, "remove"))) {
                                if (sd->fields[fi].is_let || !sw_struct_setter_visible(p, sd, fi, line) || sd->did_set[fi])
                                    sw_die(line, "nested Set mutation requires a writable unobserved field");
                                set_op = !strcmp(member.t.text, "insert") ? 1 : -1;
                                look = member;
                            }
                        }
                    }
                    int mi = sw_struct_method_index(sd, look.t.text);
                    if (set_op || (mi >= 0 && sd->methods[mi].is_mutating)) {
                        /* Give the method ordinary self slots, then publish its
                         * writeback through the original array binding. */
                        p->lex = look;
                        sw_next(&p->lex);
                        SwVar local = {.type = elem, .n = out.n, .is_var = 1};
                        for (int j = 0; j < out.n; j++) {
                            local.slots[j] = sw_new_slot(p->core);
                            sw_write_slot(local.slots[j], out.w[j]);
                        }
                        out.lv_var = &local;
                        SwVal result;
                        if (set_op) {
                            sw_expect_sym(p, "(");
                            SwVal key = sw_typed_expr(p, p->types[sd->fields[fi].type].inner);
                            sw_expect_sym(p, ")");
                            result = sw_set_update(p, sw_struct_field(p, out, fi), key, set_op > 0, line);
                        } else {
                            result = sw_value_call_method(p, elem, sd->name, &sd->methods[mi], out, line);
                        }
                        sw_array_assign_lvalue(p, v, index, sw_read_var(p, &local), line);
                        v = result;
                        continue;
                    }
                }
                if (p->types[elem].kind == SW_T_VALUE_ARRAY && p->lex.t.kind == SW_SYM &&
                    !strcmp(p->lex.t.text, ".")) {
                    SwLexer look = p->lex;
                    sw_next(&look);
                    if (look.t.kind == SW_ID && !strcmp(look.t.text, "append")) {
                        p->lex = look;
                        sw_next(&p->lex);
                        v = sw_nested_array_append(p, v, out, pos, line);
                        continue;
                    }
                }
                v = out;
                continue;
            }
            if (!sw_is_array(p, v.type))
                sw_die(line, "subscript requires an array value");
            if (v.n != 2) sw_die(line, "malformed array value");
            int capacity = p->types[v.type].inner;
            sw_next(&p->lex);
            SwVal index = sw_expr(p, 1);
            sw_expect_sym(p, "]");
            if (sw_is_range(p, index.type)) {
                v = sw_array_slice(p, v, index, line);
                continue;
            }
            index = sw_convert(p, index, SW_TYPE_INT, line);
            uint16_t iw = sw_int_wire(p, index, "array subscript", line);
            /* AUDIT[BLACK] SWIFT-04 (source): [Int] subscript read has no runtime bounds check */
            sw_array_check_index(p, capacity, index, line);
            uint8_t aux = sw_mem_aux_i64();
            uint16_t addr = sw_array_elem_addr(p, v.w[0], iw, line);
            SwVal out;
            memset(&out, 0, sizeof(out));
            out.type = SW_TYPE_INT;
            out.n = 1;
            out.w[0] = sw_node(OP_MEM_LD, FLAG_PURE, aux, addr, WIRE_NONE,
                               WIRE_NONE, 0);
            v = out;
            continue;
        }
        if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "!")) {
            int line = p->lex.t.line;
            sw_next(&p->lex);
            if (!sw_is_optional(p, v.type))
                sw_die(line, "postfix '!' requires an optional value");
            v = sw_optional_payload(p, v, line);
            continue;
        }
        /* All ?. operations in one postfix expression share the nil edge.
         * Branch before evaluating any subsequent arguments or receivers. */
        if (sw_is_optional(p, v.type) && p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "?")) {
            SwLexer look = p->lex;
            sw_next(&look);
            if (look.t.kind == SW_SYM && (!strcmp(look.t.text, ".") || !strcmp(look.t.text, "["))) {
                if (!chain_line) {
                    chain_line = look.t.line;
                    missing = cf_new_label(chain_line);
                }
                sw_node(OP_BRZ, 0, 0, v.w[0], WIRE_NONE, WIRE_NONE, missing);
                v = sw_optional_payload(p, v, chain_line);
                p->lex = look;
                if (!strcmp(look.t.text, "[")) continue;
            }
        }
        if (!(p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "."))) break;
        int line = p->lex.t.line;
        sw_next(&p->lex);
        if (p->lex.t.kind != SW_ID && p->lex.t.kind != SW_INT)
            sw_die(line, "expected a field name after '.'");
        char field[48];
        cf_str_copy(field, sizeof(field), p->lex.t.text);
        sw_next(&p->lex);
        /* The native range overload can share its name with an extension. */
        if (v.type >= 0 && p->types[v.type].kind == SW_T_ATTRIBUTED_STRING && p->types[v.type].ref &&
            !strcmp(field, "removeAttribute") && !strcmp(p->lex.t.text, "(")) {
            SwLexer look = p->lex;
            sw_next(&look);
            char labels[2][48] = {"_", "range"};
            if (sw_call_matches(look, 2, labels, NULL, NULL)) {
                sw_next(&p->lex);
                int type = sw_type_intern(p, SW_T_ATTRIBUTE_KEY, 0, 0);
                SwVal key = sw_convert(p, sw_typed_expr(p, type), type, line);
                sw_expect_sym(p, ",");
                sw_foundation_label(p, "range");
                SwVal range = sw_nsrange_argument(p, line);
                sw_expect_sym(p, ")");
                key.type = SW_TYPE_STRING;
                uint16_t args[] = {sw_nsstring_object(p, key, line), range.w[0], range.w[1]};
                sw_objc_send(p, "NSMutableAttributedString", "removeAttribute:range:", v.w[0], args, 3);
                sw_objc_reference(p, args[0], 0);
                v = sw_void_value();
                continue;
            }
        }
        {
            SwFunc *method = sw_builtin_method(p, v.type, field, line);
            if (method && (method->is_getter || (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "(")))) {
                char owner[48];
                sw_type_display(p, v.type, owner, sizeof(owner));
                v = sw_value_call_method(p, v.type, owner, method, v, line);
                continue;
            }
        }
        if (v.type >= 0 && p->types[v.type].kind == SW_T_C_POINTER) {
            v = sw_pointer_member(p, v, field, line);
            continue;
        }
        if (v.type >= 0 && p->types[v.type].kind == SW_T_HASHER) {
            v = sw_hasher_member(p, v, field, line);
            continue;
        }
        if (v.type >= 0 && p->types[v.type].kind == SW_T_OBJC_BOOL && !strcmp(field, "boolValue")) {
            v = (SwVal){.type = SW_TYPE_BOOL, .n = 1, .w = {v.w[0]}};
            continue;
        }
        if (v.type >= 0 && p->types[v.type].kind == SW_T_ATTRIBUTE_NUMBER &&
            (!strcmp(field, "intValue") || !strcmp(field, "uint64Value"))) {
            v.type = field[0] == 'i' ? SW_TYPE_INT : sw_type_intern(p, SW_T_UINT64, 0, 0);
            continue;
        }
        if (v.type >= 0 && p->types[v.type].kind == SW_T_DIRECTORY_ENUMERATOR) {
            sw_expect_sym(p, "(");
            sw_expect_sym(p, ")");
            if (!strcmp(field, "skipDescendants")) {
                sw_objc_send(p, NULL, "skipDescendants", v.w[0], NULL, 0);
                v = sw_void_value();
            } else if (!strcmp(field, "nextObject")) {
                sw_expect_word(p, "as");
                sw_expect_sym(p, "?");
                sw_expect_word(p, "URL");
                v = sw_directory_next(p, v, line);
            } else sw_die(line, "unsupported directory enumerator member '%s'", field);
            continue;
        }
        if (v.type >= 0 && p->types[v.type].kind == SW_T_FILE_MANAGER) {
            v = sw_file_manager_member(p, v, field, line);
            continue;
        }
        if (v.type >= 0 && p->types[v.type].kind == SW_T_ATTRIBUTED_STRING) {
            if (!strcmp(field, "length")) {
                uint16_t n = sw_objc_send(p, NULL, "length", v.w[0], NULL, 0);
                v = (SwVal){.type = SW_TYPE_INT, .n = 1, .w = {n}};
            } else if (!strcmp(field, "string")) {
                uint16_t string = sw_objc_send(p, NULL, "string", v.w[0], NULL, 0);
                v = sw_nsstring_copy(p, string, SW_TYPE_STRING, line);
            } else if (!strcmp(field, "isEqual")) {
                sw_expect_sym(p, "(");
                sw_foundation_label(p, "to");
                SwVal other = sw_expr(p, 1);
                if (other.type < 0 || p->types[other.type].kind != SW_T_ATTRIBUTED_STRING)
                    sw_die(line, "expected NSAttributedString");
                sw_expect_sym(p, ")");
                uint16_t ok = sw_objc_send(p, "NSAttributedString", "isEqualToAttributedString:", v.w[0], other.w, 1);
                v = (SwVal){.type = SW_TYPE_BOOL, .n = 1, .w = {sw_actor_norm(ok, 1, true)}};
            } else sw_die(line, "unknown NSAttributedString member '%s'", field);
            continue;
        }
        if (v.type >= 0 && p->types[v.type].kind == SW_T_CA_LAYER) {
            v = sw_layer_property(p, v, field, 0, line);
            continue;
        }
        if (v.type >= 0 && p->types[v.type].kind == SW_T_NS_CODER) {
            v = sw_coder_member(p, v, field, line);
            continue;
        }
        if (v.type >= 0 && p->types[v.type].kind == SW_T_NS_OBJECT_PROTOCOL) {
            if (!strcmp(field, "hash")) {
                v = (SwVal){.type = SW_TYPE_INT, .n = 1,
                            .w = {sw_objc_send(p, NULL, "hash", v.w[0], NULL, 0)}};
            } else if (!strcmp(field, "isEqual")) {
                sw_expect_sym(p, "(");
                SwVal other = sw_convert(p, sw_expr(p, 1), v.type, line);
                sw_expect_sym(p, ")");
                uint16_t flag = sw_objc_send(p, NULL, "isEqual:", v.w[0], other.w, 1);
                v = (SwVal){.type = SW_TYPE_BOOL, .n = 1, .w = {sw_actor_norm(flag, 1, true)}};
            } else sw_die(line, "unsupported NSObjectProtocol member '%s'", field);
            continue;
        }
        if (v.type >= 0 && p->types[v.type].kind == SW_T_NS_DRAG_INFO) {
            if (!strcmp(field, "draggingPasteboard")) {
                uint16_t board = sw_objc_send(p, "NSDraggingInfo", field, v.w[0], NULL, 0);
                sw_objc_reference(p, board, 1);
                v = (SwVal){.type = sw_named_type(p, "NSPasteboard"), .n = 1, .w = {board}};
                sw_owned_result(p, v, line);
            } else if (!strcmp(field, "draggingSourceOperationMask")) {
                uint16_t mask = sw_objc_send(p, "NSDraggingInfo", field, v.w[0], NULL, 0);
                v = sw_option_value(p, sw_named_type(p, "NSDragOperation"), mask, line);
            } else sw_die(line, "unsupported NSDraggingInfo member '%s'", field);
            continue;
        }
        if (v.type >= 0 && p->types[v.type].kind == SW_T_NS_CONTEXT && !strcmp(field, "cgContext")) {
            uint16_t obj = sw_objc_send(p, "NSGraphicsContext", "CGContext", v.w[0], NULL, 0);
            sw_require_objc(obj, line);
            sw_objc_reference(p, obj, 1);
            v = (SwVal){.type = sw_named_type(p, "CGContext"), .n = 1, .w = {obj}};
            sw_owned_result(p, v, line);
            continue;
        }
        if (v.type >= 0 && p->types[v.type].kind == SW_T_CG_CONTEXT) {
            const char *name = !strcmp(field, "saveGState") ? "CGContextSaveGState" :
                               !strcmp(field, "restoreGState") ? "CGContextRestoreGState" :
                               !strcmp(field, "setShouldAntialias") ? "CGContextSetShouldAntialias" : NULL;
            if (!name) sw_die(line, "unsupported CGContext member '%s'", field);
            sw_expect_sym(p, "(");
            uint16_t args[2] = {v.w[0]};
            int flag = !strcmp(field, "setShouldAntialias");
            if (flag) args[1] = sw_convert(p, sw_expr(p, 1), SW_TYPE_BOOL, line).w[0];
            sw_expect_sym(p, ")");
            sw_framework_call(p, "/System/Library/Frameworks/CoreGraphics.framework/CoreGraphics", name, args, 1 + flag, line);
            v = sw_void_value();
            continue;
        }
        if (v.type >= 0 && p->types[v.type].kind == SW_T_NS_IMAGE &&
            (!strcmp(field, "lockFocus") || !strcmp(field, "unlockFocus"))) {
            sw_expect_sym(p, "(");
            sw_expect_sym(p, ")");
            sw_objc_send(p, "NSImage", field, v.w[0], NULL, 0);
            v = sw_void_value();
            continue;
        }
        if (v.type >= 0 && p->types[v.type].kind == SW_T_NS_PATH) {
            v = sw_path_member(p, v.w[0], field, line);
            continue;
        }
        if (v.type >= 0 && p->types[v.type].kind == SW_T_NS_IMAGE && !strcmp(field, "isTemplate")) {
            uint16_t raw = sw_objc_send(p, "NSImage", field, v.w[0], NULL, 0);
            v = (SwVal){.type = SW_TYPE_BOOL, .n = 1, .w = {sw_actor_norm(raw, 1, true)}};
            continue;
        }
        if (v.type >= 0 && p->types[v.type].kind == SW_T_NS_PASTEBOARD) {
            v = sw_pasteboard_member(p, v.w[0], field, line);
            continue;
        }
        if (v.type >= 0 && p->types[v.type].kind == SW_T_NS_ALERT) {
            sw_view_isolation(p, line);
            if (!strcmp(field, "runModal")) {
                sw_expect_sym(p, "(");
                sw_expect_sym(p, ")");
                uint16_t answer = sw_objc_send(p, "NSAlert", field, v.w[0], NULL, 0);
                v = (SwVal){.type = sw_named_type(p, "NSModalResponse"), .n = 1, .w = {answer}};
            } else {
                if (strcmp(field, "messageText") && strcmp(field, "informativeText"))
                    sw_die(line, "unsupported NSAlert member '%s'", field);
                uint16_t str = sw_objc_send(p, "NSAlert", field, v.w[0], NULL, 0);
                v = sw_nsstring_copy(p, str, SW_TYPE_STRING, line);
            }
            continue;
        }
        if (v.type >= 0 && p->types[v.type].kind == SW_T_NS_MENU_ITEM) {
            sw_view_isolation(p, line);
            if (strcmp(field, "tag")) sw_die(line, "unsupported NSMenuItem member '%s'", field);
            uint16_t tag = sw_objc_send(p, "NSMenuItem", field, v.w[0], NULL, 0);
            v = (SwVal){.type = SW_TYPE_INT, .n = 1, .w = {tag}};
            continue;
        }
        if (v.type >= 0 && p->types[v.type].kind == SW_T_NS_WINDOW) {
            sw_view_isolation(p, line);
            if (!strcmp(field, "level") || !strcmp(field, "styleMask")) {
                int type = sw_named_type(p, !strcmp(field, "level") ? "NSWindowLevel" : "NSWindowStyleMask");
                uint16_t bits = sw_objc_send(p, "NSWindow", field, v.w[0], NULL, 0);
                v = (SwVal){.type = type, .n = 1, .w = {bits}};
                continue;
            }
            int operation = sw_view_update_name(field);
            if ((operation >= SW_WINDOW_SEND && operation <= SW_WINDOW_FULLSCREEN) || operation == SW_VIEW_PERFORM_KEY_EQUIVALENT) {
                v = sw_view_update(p, v.w[0], field, 0, line);
                continue;
            }
            if (!strcmp(field, "constrainFrameRect")) {
                v = sw_window_constrain(p, v.w[0], 0, line);
                continue;
            }
            if (!strcmp(field, "canBecomeKey") || !strcmp(field, "canBecomeMain") || !strcmp(field, "isKeyWindow")) {
                v = sw_window_flag(p, v.w[0], field, line);
                continue;
            }
            if (!strcmp(field, "invalidateCursorRects")) {
                sw_expect_sym(p, "(");
                sw_foundation_label(p, "for");
                SwVal view = sw_convert(p, sw_expr(p, 1), sw_named_type(p, "NSView"), line);
                sw_expect_sym(p, ")");
                sw_objc_send(p, "NSWindow", "invalidateCursorRectsForView:", v.w[0], view.w, 1);
                v = sw_void_value();
                continue;
            }
            if (strcmp(field, "windowNumber")) sw_die(line, "unsupported NSWindow member '%s'", field);
            uint16_t number = sw_objc_send(p, "NSWindow", field, v.w[0], NULL, 0);
            v = (SwVal){.type = SW_TYPE_INT, .n = 1, .w = {number}};
            continue;
        }
        if (v.type >= 0 && p->types[v.type].kind == SW_T_NS_EVENT) {
            v = sw_event_member(p, v, field, line);
            continue;
        }
        if (v.type >= 0 && p->types[v.type].kind == SW_T_NS_VIEW) {
            if (p->types[v.type].ref == 2 && !strcmp(field, "scrollerStyle"))
                v = sw_scroller_style(p, v.w[0], line);
            else if (!strcmp(field, "isHidden") || (p->types[v.type].ref == 4 && !strcmp(field, "isEnabled")))
                v = sw_view_bool(p, v.w[0], !strcmp(field, "isHidden"), line);
            else v = sw_view_member(p, v.w[0], v.type, field, line);
            continue;
        }
        if (v.type >= 0 && p->types[v.type].kind == SW_T_HASH_TABLE) {
            v = sw_hash_table_member(p, v, field, line);
            continue;
        }
        if (v.type >= 0 && p->types[v.type].kind == SW_T_MAP_TABLE) {
            v = sw_map_table_member(p, v, field, line);
            continue;
        }
        if (v.type >= 0 && p->types[v.type].kind == SW_T_LOGGER) {
            v = sw_logger_method(p, v, field, line);
            continue;
        }
        if (v.type >= 0 && (p->types[v.type].kind == SW_T_MTL_BUFFER ||
                            p->types[v.type].kind == SW_T_MTK_LOADER || p->types[v.type].kind == SW_T_MTL_DEVICE || p->types[v.type].kind == SW_T_MTL_TEXTURE)) {
            v = sw_metal_member(p, v, field, line);
            continue;
        }
        if (v.type >= 0 && (p->types[v.type].kind == SW_T_NS_COLOR || p->types[v.type].kind == SW_T_NS_FONT)) {
            v = sw_appkit_property(p, v, field, line);
            continue;
        }
        if (v.type >= 0 && p->types[v.type].kind == SW_T_UT_TYPE) {
            if (!strcmp(field, "identifier")) v.type = SW_TYPE_STRING;
            else if (!strcmp(field, "preferredMIMEType")) v = sw_uniform_type(p, v, 0, 1, line);
            else sw_die(line, "unsupported UTType member '%s'", field);
            continue;
        }
        if (v.type >= 0 && (p->types[v.type].kind == SW_T_NS_APPLICATION ||
                            p->types[v.type].kind == SW_T_USER_DEFAULTS ||
                            p->types[v.type].kind == SW_T_NOTIFICATION_SETTINGS ||
                            p->types[v.type].kind == SW_T_NOTIFICATION_CENTER)) {
            v = sw_system_member(p, v, field, line);
            continue;
        }
        if (v.type >= 0 && (p->types[v.type].kind == SW_T_STREAM ||
                            p->types[v.type].kind == SW_T_STREAM_ITERATOR ||
                            p->types[v.type].kind == SW_T_STREAM_WRITER)) {
            v = sw_stream_member(p, v, field, line);
            continue;
        }
        if ((v.type == SW_TYPE_INT || sw_fixed_integer(p, v.type)) &&
            (!strcmp(field, "leadingZeroBitCount") || !strcmp(field, "trailingZeroBitCount") ||
             !strcmp(field, "nonzeroBitCount") || !strcmp(field, "bitWidth"))) {
            SwTKind kind = p->types[v.type].kind;
            int width = kind == SW_T_UINT8 || kind == SW_T_C_CHAR ? 8 : kind == SW_T_UINT16 ? 16 : kind == SW_T_INT32 || kind == SW_T_UINT32 ? 32 : 64;
            uint16_t bits = v.w[0], count;
            if (kind == SW_T_C_CHAR)
                bits = sw_node(OP_AND, FLAG_PURE, 0, bits, sw_const(UINT8_MAX), WIRE_NONE, 0);
            if (kind == SW_T_INT32)
                bits = sw_node(OP_AND, FLAG_PURE, 0, bits, sw_const(UINT32_MAX), WIRE_NONE, 0);
            if (!strcmp(field, "bitWidth")) count = sw_const(width);
            else {
                int op = field[0] == 'l' ? OP_CLZ : field[0] == 't' ? OP_CTZ : OP_POPCNT;
                if (width < 64 && op == OP_CTZ)
                    bits = sw_node(OP_OR, FLAG_PURE, 0, bits, sw_const(INT64_C(1) << width), WIRE_NONE, 0);
                count = sw_node(op, FLAG_PURE | FLAG_NONNEG, 0, bits, WIRE_NONE, WIRE_NONE, 0);
                if (width < 64 && op == OP_CLZ)
                    count = sw_node(OP_SUB, FLAG_PURE, 0, count, sw_const(64 - width), WIRE_NONE, 0);
            }
            v = (SwVal){.type = SW_TYPE_INT, .n = 1, .w = {count}};
            continue;
        }
        if ((v.type == SW_TYPE_INT || sw_fixed_integer(p, v.type)) &&
            (!strcmp(field, "bigEndian") || !strcmp(field, "littleEndian") || !strcmp(field, "byteSwapped"))) {
            v = sw_endian(p, v, strcmp(field, "littleEndian") != 0);
            continue;
        }
        if (v.type >= 0 && p->types[v.type].kind == SW_T_TASK_GROUP) {
            v = sw_task_group_member(p, v, field, line);
            continue;
        }
        if (v.type >= 0 && p->types[v.type].kind == SW_T_TASK) {
            v = sw_task_member(p, v, field, line);
            continue;
        }
        if (v.type >= 0 && !strcmp(field, "span") &&
            (p->types[v.type].kind == SW_T_VALUE_ARRAY || p->types[v.type].kind == SW_T_VALUE_SLICE)) {
            int elem = p->types[v.type].inner;
            if (sw_managed_type(p, elem)) sw_die(line, "Span requires immutable value array storage");
            if (p->types[v.type].kind == SW_T_VALUE_SLICE) v = sw_rebase_slice(p, v, line);
            /* Span indices always start at zero, even on a subsequence. */
            v = (SwVal){.type = sw_type_intern(p, SW_T_VALUE_SLICE, 1, elem), .n = 3,
                        .w = {v.w[0], v.w[1], sw_const(0)}};
            continue;
        }
        if (v.type >= 0 && p->types[v.type].kind == SW_T_VALUE_SLICE &&
            (!strcmp(field, "first") || !strcmp(field, "last")))
            v = sw_rebase_slice(p, v, line);
        if (v.type >= 0 && p->types[v.type].kind == SW_T_VALUE_ARRAY && !strcmp(field, "reserveCapacity")) {
            if (!sw_mutable_receiver(p, v)) sw_die(line, "reserveCapacity requires a mutable array");
            sw_expect_sym(p, "(");
            uint16_t n = sw_int_wire(p, sw_expr(p, 1), "reserveCapacity", line);
            sw_expect_sym(p, ")");
            /* Immutable snapshots allocate their backing storage on mutation. */
            sw_index_check(sw_compare(CC_GE, n, sw_const(0)), line);
            v = sw_void_value();
            continue;
        }
        if (v.type >= 0 && !strcmp(field, "elementsEqual") &&
            (p->types[v.type].kind == SW_T_VALUE_ARRAY || p->types[v.type].kind == SW_T_VALUE_SLICE) &&
            sw_fixed_integer(p, p->types[v.type].inner)) {
            if (p->types[v.type].kind == SW_T_VALUE_SLICE) v = sw_rebase_slice(p, v, line);
            sw_expect_sym(p, "(");
            SwVal other = sw_typed_expr(p, v.type);
            sw_expect_sym(p, ")");
            if (other.type >= 0 && p->types[other.type].kind == SW_T_VALUE_SLICE)
                other = sw_rebase_slice(p, other, line);
            other = sw_convert(p, other, v.type, line);
            v = (SwVal){.type = SW_TYPE_BOOL, .n = 1, .w = {sw_array_equal_wire(p, v, other, line)}};
            continue;
        }
        if (v.type >= 0 && (p->types[v.type].kind == SW_T_VALUE_ARRAY || p->types[v.type].kind == SW_T_VALUE_SLICE ||
                            p->types[v.type].kind == SW_T_REVERSED_ARRAY) &&
            (p->types[v.type].inner == SW_TYPE_STRING || p->types[p->types[v.type].inner].kind == SW_T_SUBSTRING) &&
            !strcmp(field, "joined")) {
            if (v.n == 3) v = sw_rebase_slice(p, v, line);
            sw_expect_sym(p, "(");
            SwVal sep = {.type = SW_TYPE_STRING, .n = 2, .w = {sw_const(0), sw_const(0)}};
            if (!sw_accept_sym(p, ")")) {
                if (p->lex.t.kind != SW_ID || strcmp(p->lex.t.text, "separator"))
                    sw_die(line, "joined expects separator:");
                sw_next(&p->lex);
                sw_expect_sym(p, ":");
                sep = sw_expr(p, 1);
                if (sep.type != SW_TYPE_STRING) sw_die(line, "joined separator must be String");
                sw_expect_sym(p, ")");
            }
            v = sw_string_join(p, v, sep, line);
            continue;
        }
        if (v.type >= 0 && (p->types[v.type].kind == SW_T_DATA || sw_is_array(p, v.type) || p->types[v.type].kind == SW_T_VALUE_ARRAY ||
                            p->types[v.type].kind == SW_T_VALUE_SLICE ||
                            (sw_is_range(p, v.type) && !p->types[v.type].inner && p->types[v.type].ref == SW_TYPE_INT)) &&
            (!strcmp(field, "dropFirst") || !strcmp(field, "dropLast") ||
             !strcmp(field, "prefix") || !strcmp(field, "suffix") ||
             (!strcmp(field, "drop") && !sw_is_range(p, v.type) && p->types[v.type].kind != SW_T_DATA))) {
            v = sw_array_window(p, v, field, line);
            continue;
        }
        if (v.type >= 0 && (p->types[v.type].kind == SW_T_VALUE_ARRAY ||
                           p->types[v.type].kind == SW_T_VALUE_SLICE)) {
            int slice = v.n == 3;
            if (!strcmp(field, "startIndex") || !strcmp(field, "endIndex")) {
                uint16_t pos = field[0] == 'e' ? v.w[1] : slice ? v.w[2] : sw_const(0);
                v = (SwVal){.type = SW_TYPE_INT, .n = 1, .w = {pos}};
                continue;
            }
            if (slice && (!strcmp(field, "count") || !strcmp(field, "isEmpty"))) {
                int empty = field[0] == 'i';
                uint16_t value = empty ? sw_compare(CC_EQ, v.w[1], v.w[2]) :
                    sw_node(OP_SUB, FLAG_PURE, 0, v.w[1], v.w[2], WIRE_NONE, 0);
                v = (SwVal){.type = empty ? SW_TYPE_BOOL : SW_TYPE_INT, .n = 1, .w = {value}};
                continue;
            }
        }
        if (v.type >= 0 && (p->types[v.type].kind == SW_T_LAZY_COMPACT ||
            (!strcmp(field, "lazy") && (sw_is_array(p, v.type) || p->types[v.type].kind == SW_T_VALUE_ARRAY ||
                                        p->types[v.type].kind == SW_T_REVERSED_ARRAY)))) {
            v = sw_lazy_member(p, v, field, line);
            continue;
        }
        if (sw_is_optional(p, v.type) && (!strcmp(field, "map") || !strcmp(field, "flatMap"))) {
            v = sw_optional_transform(p, v, field[0] == 'f', line);
            continue;
        }
        if (v.type >= 0 && (sw_is_array(p, v.type) || p->types[v.type].kind == SW_T_VALUE_ARRAY ||
                            p->types[v.type].kind == SW_T_VALUE_SLICE || p->types[v.type].kind == SW_T_KEYS ||
                            p->types[v.type].kind == SW_T_VALUES || p->types[v.type].kind == SW_T_DICT ||
                            p->types[v.type].kind == SW_T_SET) &&
            !strcmp(field, "contains")) {
            SwLexer look = p->lex;
            if (!strcmp(look.t.text, "(")) sw_next(&look);
            if (!strcmp(p->lex.t.text, "{") || (look.t.kind == SW_ID && !strcmp(look.t.text, "where"))) {
                if (p->types[v.type].kind == SW_T_VALUE_SLICE) v = sw_rebase_slice(p, v, line);
                SwVal index = sw_array_transform(p, v, SW_FIRST_INDEX, line);
                v = (SwVal){.type = SW_TYPE_BOOL, .n = 1, .w = {index.w[0]}};
                continue;
            }
        }
        if (v.type >= 0 && (p->types[v.type].kind == SW_T_VALUE_ARRAY || p->types[v.type].kind == SW_T_SET ||
                            p->types[v.type].kind == SW_T_DATA) && !strcmp(field, "removeAll")) {
            v = sw_collection_clear(p, v, line);
            continue;
        }
        if (v.type >= 0 && p->types[v.type].kind == SW_T_DATA &&
            (!strcmp(field, "first") || !strcmp(field, "last") ||
             !strcmp(field, "firstIndex") || !strcmp(field, "lastIndex")))
            v.type = sw_array_type(p, sw_type_intern(p, SW_T_UINT8, 0, 0), line);
        if (v.type >= 0 && (sw_is_array(p, v.type) || p->types[v.type].kind == SW_T_VALUE_ARRAY ||
                            p->types[v.type].kind == SW_T_KEYS || p->types[v.type].kind == SW_T_VALUES ||
                            ((p->types[v.type].kind == SW_T_DICT || p->types[v.type].kind == SW_T_SET) &&
                             !strcmp(field, "first"))) &&
            (!strcmp(field, "first") || !strcmp(field, "last"))) {
            int last = field[0] == 'l';
            int predicate = sw_trailing_predicate(p);
            if (!strcmp(p->lex.t.text, "(")) {
                SwLexer look = p->lex;
                sw_next(&look);
                if (strcmp(look.t.text, "where"))
                    sw_die(line, "array '%s' is a property, not a method", field);
                predicate = 1;
            }
            v = sw_array_first_last(p, v, last, predicate, line);
            continue;
        }
        if (v.type == SW_TYPE_BOOL && !strcmp(field, "toggle")) {
            if (!sw_mutable_receiver(p, v))
                sw_die(line, "toggle requires a mutable Bool");
            sw_expect_sym(p, "(");
            sw_expect_sym(p, ")");
            SwVal flipped = {.type = SW_TYPE_BOOL, .n = 1, .w = {sw_compare(CC_EQ, v.w[0], sw_const(0))}};
            sw_lv_store_value(p, v, flipped, line);
            v = sw_void_value();
            continue;
        }
        if (v.type >= 0 && (sw_is_array(p, v.type) || p->types[v.type].kind == SW_T_VALUE_ARRAY) &&
            !strcmp(field, "sort")) {
            if (!sw_mutable_receiver(p, v))
                sw_die(line, "sort requires a mutable array");
            SwVal sorted = sw_array_sorted(p, v, line);
            sw_lv_store_value(p, v, sorted, line);
            v = sw_void_value();
            continue;
        }
        if (v.type >= 0 && (sw_is_array(p, v.type) || p->types[v.type].kind == SW_T_VALUE_ARRAY ||
                            p->types[v.type].kind == SW_T_KEYS || p->types[v.type].kind == SW_T_VALUES ||
                            p->types[v.type].kind == SW_T_SET || sw_is_range(p, v.type)) && !strcmp(field, "sorted")) {
            v = sw_array_sorted(p, v, line);
            continue;
        }
        if (v.type >= 0 && (sw_is_array(p, v.type) || p->types[v.type].kind == SW_T_VALUE_ARRAY ||
                            p->types[v.type].kind == SW_T_VALUE_SLICE) && !strcmp(field, "enumerated")) {
            sw_expect_sym(p, "(");
            sw_expect_sym(p, ")");
            int elem = sw_is_array(p, v.type) ? SW_TYPE_INT : p->types[v.type].inner;
            if (v.n == 3) v = sw_rebase_slice(p, v, line);
            v = (SwVal){.type = sw_type_intern(p, SW_T_ENUMERATED, v.type, elem),
                        .n = 2, .w = {v.w[0], v.w[1]}};
            continue;
        }
        if (v.type >= 0 && (sw_is_array(p, v.type) || p->types[v.type].kind == SW_T_VALUE_ARRAY ||
                            p->types[v.type].kind == SW_T_VALUE_SLICE) && !strcmp(field, "indices")) {
            v = (SwVal){.type = sw_type_intern(p, SW_T_RANGE, SW_TYPE_INT, 0), .n = 2,
                        .w = {v.n == 3 ? v.w[2] : sw_const(0), v.w[1]}};
            continue;
        }
        if (sw_is_range(p, v.type) && (!strcmp(field, "first") || !strcmp(field, "last"))) {
            int last = field[0] == 'l';
            if (!strcmp(p->lex.t.text, "(") || sw_trailing_predicate(p)) {
                v = sw_array_transform(p, v, last ? SW_LAST_INDEX : SW_FIRST_INDEX, line);
            } else {
                SwType range = p->types[v.type];
                if (range.ref != SW_TYPE_INT) sw_die(line, "expected an integer range");
                uint16_t present = sw_compare(range.inner ? CC_LE : CC_LT, v.w[0], v.w[1]);
                uint16_t bound = last ? v.w[1] : v.w[0];
                if (last && !range.inner) bound = sw_node(OP_SUB, FLAG_PURE, 0, bound, present, WIRE_NONE, 0);
                v = (SwVal){.type = sw_type_intern(p, SW_T_OPTIONAL, 0, SW_TYPE_INT), .n = 2,
                            .w = {present, bound}};
            }
            continue;
        }
        if (v.type >= 0 && (sw_is_array(p, v.type) || p->types[v.type].kind == SW_T_VALUE_ARRAY ||
                            p->types[v.type].kind == SW_T_VALUE_SLICE || p->types[v.type].kind == SW_T_ENUMERATED) && !strcmp(field, "reversed")) {
            sw_expect_sym(p, "(");
            sw_expect_sym(p, ")");
            if (v.n == 3) v = sw_rebase_slice(p, v, line);
            if (sw_is_array(p, v.type)) v = sw_copy_aggregate_field(p, v, v.type, line);
            int elem = sw_is_array(p, v.type) ? SW_TYPE_INT : p->types[v.type].inner;
            v = (SwVal){.type = sw_type_intern(p, SW_T_REVERSED_ARRAY, v.type, elem),
                        .n = 2, .w = {v.w[0], v.w[1]}};
            continue;
        }
        if (sw_is_range(p, v.type) && !strcmp(field, "reversed")) {
            sw_expect_sym(p, "(");
            sw_expect_sym(p, ")");
            SwType range = p->types[v.type];
            v = (SwVal){.type = sw_type_intern(p, SW_T_REVERSED_RANGE, range.ref, range.inner),
                        .n = 2, .w = {v.w[0], v.w[1]}};
            continue;
        }
        if (!strcmp(field, "reduce") && v.type >= 0 &&
            (sw_is_string(p, v.type) || p->types[v.type].kind == SW_T_SUBSTRING)) {
            v = sw_array_transform(p, v, SW_REDUCE, line);
            continue;
        }
        SwTransform op;
        if (v.type >= 0 && (sw_is_array(p, v.type) || p->types[v.type].kind == SW_T_VALUE_ARRAY ||
                            p->types[v.type].kind == SW_T_KEYS || p->types[v.type].kind == SW_T_VALUES || p->types[v.type].kind == SW_T_ENUMERATED ||
                            sw_is_range(p, v.type) || p->types[v.type].kind == SW_T_VALUE_SLICE ||
                            p->types[v.type].kind == SW_T_SET) &&
            sw_array_operation(field, &op) &&
            (p->types[v.type].kind != SW_T_SET || (op != SW_FIRST_INDEX && op != SW_LAST_INDEX))) {
            uint16_t start = WIRE_NONE;
            if (p->types[v.type].kind == SW_T_VALUE_SLICE) {
                if (op == SW_FIRST_INDEX || op == SW_LAST_INDEX) start = v.w[2];
                v = sw_rebase_slice(p, v, line);
            }
            v = sw_array_transform(p, v, op, line);
            if (start != WIRE_NONE) {
                uint16_t index = sw_node(OP_ADD, FLAG_PURE, 0, start, v.w[1], WIRE_NONE, 0);
                v.w[1] = sw_node(OP_MUX, FLAG_PURE, 0, index, sw_const(0), v.w[0], 0);
            }
            continue;
        }
        if (v.type >= 0 && (p->types[v.type].kind == SW_T_VALUE_ARRAY || p->types[v.type].kind == SW_T_KEYS ||
            p->types[v.type].kind == SW_T_VALUES) && !strcmp(field, "contains")) {
            v = sw_array_contains(p, v, line);
            continue;
        }
        if (v.type >= 0 && ((p->types[v.type].kind == SW_T_VALUE_ARRAY &&
            (!strcmp(field, "remove") || !strcmp(field, "removeFirst") || !strcmp(field, "removeLast") ||
             !strcmp(field, "popLast"))) || (p->types[v.type].kind == SW_T_DATA &&
             (!strcmp(field, "popLast") || !strcmp(field, "removeLast"))))) {
            v = sw_value_array_remove(p, v, field, line);
            continue;
        }
        if (v.type >= 0 && p->types[v.type].kind == SW_T_VALUE_ARRAY &&
            (!strcmp(field, "append") || !strcmp(field, "insert"))) {
            v = sw_value_array_insert(p, v, !strcmp(field, "insert"), line);
            continue;
        }
        if (v.type >= 0 && p->types[v.type].kind == SW_T_SET &&
            (!strcmp(field, "intersection") || !strcmp(field, "subtracting") || !strcmp(field, "subtract") ||
             !strcmp(field, "isSubset") || !strcmp(field, "isSuperset") || !strcmp(field, "formUnion"))) {
            v = sw_set_operation(p, v, field, line);
            continue;
        }
        if (v.type >= 0 && p->types[v.type].kind == SW_T_SET && !strcmp(field, "isDisjoint")) {
            sw_expect_sym(p, "(");
            sw_expect_word(p, "with");
            sw_expect_sym(p, ":");
            SwVal other = sw_expr(p, 1);
            sw_expect_sym(p, ")");
            v = sw_set_disjoint(p, v, other, line);
            continue;
        }
        if (v.type >= 0 && p->types[v.type].kind == SW_T_SET && !strcmp(field, "union")) {
            sw_expect_sym(p, "(");
            SwVal other = sw_expr(p, 1);
            sw_expect_sym(p, ")");
            v = sw_set_union(p, v, other, line);
            continue;
        }
        if (v.type >= 0 && p->types[v.type].kind == SW_T_SET &&
            (!strcmp(field, "insert") || !strcmp(field, "remove"))) {
            sw_expect_sym(p, "(");
            SwVal key = sw_typed_expr(p, p->types[v.type].inner);
            sw_expect_sym(p, ")");
            v = sw_set_update(p, v, key, !strcmp(field, "insert"), line);
            continue;
        }
        if (v.type >= 0 && p->types[v.type].kind == SW_T_SET && !strcmp(field, "contains")) {
            sw_expect_sym(p, "(");
            SwVal key = sw_typed_expr(p, p->types[v.type].inner);
            sw_expect_sym(p, ")");
            v = sw_dict_access(p, v, key, NULL, line);
            continue;
        }
        if (v.type >= 0 && p->types[v.type].kind == SW_T_DATA &&
            (!strcmp(field, "startIndex") || !strcmp(field, "endIndex"))) {
            v = (SwVal){.type = SW_TYPE_INT, .n = 1, .w = {field[0] == 's' ? sw_const(0) : v.w[1]}};
            continue;
        }
        if (v.type >= 0 && p->types[v.type].kind == SW_T_DATA && !strcmp(field, "base64EncodedString")) {
            sw_expect_sym(p, "(");
            sw_expect_sym(p, ")");
            v = sw_base64_string(p, v, line);
            continue;
        }
        if (v.type >= 0 && p->types[v.type].kind == SW_T_DATA && !strcmp(field, "write")) {
            v = sw_data_file(p, &v, 0, line);
            continue;
        }
        if (v.type >= 0 && p->types[v.type].kind == SW_T_DATA && !strcmp(field, "starts")) {
            sw_expect_sym(p, "(");
            sw_expect_word(p, "with");
            sw_expect_sym(p, ":");
            SwVal prefix = sw_convert(p, sw_expr(p, 1), v.type, line);
            sw_expect_sym(p, ")");
            v = sw_string_has_affix(p, v, prefix, 0, line);
            continue;
        }
        if (v.type >= 0 && p->types[v.type].kind == SW_T_DATA && !strcmp(field, "range")) {
            v = sw_data_range(p, v, line);
            continue;
        }
        if (v.type >= 0 && p->types[v.type].kind == SW_T_UNMANAGED) {
            v = sw_unmanaged_member(p, v, field, line);
            continue;
        }
        if (v.type >= 0 && p->types[v.type].kind == SW_T_DATA && !strcmp(field, "withUnsafeBytes")) {
            v = sw_with_data_bytes(p, v, line);
            continue;
        }
        if (v.type >= 0 && p->types[v.type].kind == SW_T_RAW_BUFFER) {
            if (!strcmp(field, "baseAddress")) {
                int pointer = sw_type_intern(p, SW_T_RAW_POINTER, p->types[v.type].ref, 0);
                v = (SwVal){.type = sw_type_intern(p, SW_T_OPTIONAL, 0, pointer), .n = 2,
                            .w = {sw_compare(CC_NE, v.w[0], sw_const(0)), v.w[0]}};
            } else if (!strcmp(field, "count"))
                v = (SwVal){.type = SW_TYPE_INT, .n = 1, .w = {v.w[1]}};
            else if (!strcmp(field, "isEmpty"))
                v = (SwVal){.type = SW_TYPE_BOOL, .n = 1, .w = {sw_compare(CC_EQ, v.w[1], sw_const(0))}};
            else sw_die(line, "unknown raw buffer property '%s'", field);
            continue;
        }
        if (v.type >= 0 && p->types[v.type].kind == SW_T_DATA && !strcmp(field, "removeSubrange")) {
            if (!sw_mutable_receiver(p, v)) sw_die(line, "removeSubrange requires mutable Data");
            sw_expect_sym(p, "(");
            uint16_t end = sw_data_prefix_end(p, v, line);
            sw_expect_sym(p, ")");
            /* Advance the view without copying the unconsumed bytes or
             * invalidating earlier snapshots of the same buffer. */
            uint16_t base = sw_array_elem_addr(p, v.w[0], end, line);
            uint16_t size = sw_node(OP_SUB, FLAG_PURE, 0, v.w[1], end, WIRE_NONE, 0);
            sw_lv_store_wires(p, v, (SwVal){.type = v.type, .n = 2, .w = {base, size}}, line);
            v = sw_void_value();
            continue;
        }
        if (v.type >= 0 && p->types[v.type].kind == SW_T_DATA && !strcmp(field, "append")) {
            v = sw_data_append(p, v, line);
            continue;
        }
        if (v.type >= 0 && (p->types[v.type].kind == SW_T_VALUE_ARRAY ||
                            p->types[v.type].kind == SW_T_DATA ||
                            p->types[v.type].kind == SW_T_SET) && !strcmp(field, "isEmpty")) {
            uint16_t empty = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, v.w[1], sw_const(0), WIRE_NONE, 0);
            v = (SwVal){.type = SW_TYPE_BOOL, .n = 1, .w = {empty}};
            continue;
        }
        if (v.type >= 0 && p->types[v.type].kind == SW_T_VALUE_ARRAY &&
            (!strcmp(field, "min") || !strcmp(field, "max"))) {
            int elem = p->types[v.type].inner;
            if (elem == SW_TYPE_DOUBLE || elem == SW_TYPE_FLOAT || p->types[elem].kind == SW_T_DATE) {
                v = sw_array_method_call(p, v, field, line);
                continue;
            }
        }
        if (v.type >= 0 && p->types[v.type].kind == SW_T_UTF8) {
            if (!strcmp(field, "elementsEqual")) {
                sw_expect_sym(p, "(");
                SwVal other = sw_expr(p, 1);
                sw_expect_sym(p, ")");
                if (other.type < 0 || p->types[other.type].kind != SW_T_UTF8)
                    sw_die(line, "expected a UTF-8 view");
                v = (SwVal){.type = SW_TYPE_BOOL, .n = 1, .w = {sw_array_equal_wire(p, v, other, line)}};
                continue;
            }
            if (!strcmp(field, "prefix") || !strcmp(field, "suffix")) {
                int suffix = !strcmp(field, "suffix");
                uint16_t count = sw_slice_count(p, 0, line);
                uint16_t less = sw_compare(CC_LO, count, v.w[1]);
                uint16_t n = sw_node(OP_MUX, FLAG_PURE, 0, count, v.w[1], less, 0);
                if (suffix) {
                    uint16_t start = sw_node(OP_SUB, FLAG_PURE, 0, v.w[1], n, WIRE_NONE, 0);
                    v.w[0] = sw_array_elem_addr(p, v.w[0], start, line);
                }
                v.w[1] = n;
                v = sw_materialize_field_payload(p, v, v.type, line);
                continue;
            }
            if (!strcmp(field, "contains") || !strcmp(field, "allSatisfy")) {
                v.type = sw_array_type(p, sw_type_intern(p, SW_T_UINT8, 0, 0), line);
                v = !strcmp(field, "contains") ? sw_array_contains(p, v, line)
                                               : sw_array_transform(p, v, SW_ALL_SATISFY, line);
                continue;
            }
        }
        if (v.type >= 0 && (sw_is_array(p, v.type) || p->types[v.type].kind == SW_T_VALUE_ARRAY) &&
            !strcmp(field, "count") && p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "(")) {
            SwLexer look = p->lex;
            sw_next(&look);
            if (!strcmp(look.t.text, "where")) {
                v = sw_array_transform(p, v, SW_COUNT_WHERE, line);
                continue;
            }
        }
        if (v.type >= 0 && (p->types[v.type].kind == SW_T_DATA || p->types[v.type].kind == SW_T_UTF8 ||
                            p->types[v.type].kind == SW_T_SET ||
                            p->types[v.type].kind == SW_T_VALUE_ARRAY) && !strcmp(field, "count")) {
            v = (SwVal){.type = SW_TYPE_INT, .n = 1, .w = {v.w[1]}};
            continue;
        }
        if (v.type >= 0 && p->types[v.type].kind == SW_T_ENCODER) {
            if (strcmp(field, "singleValueContainer")) sw_die(line, "unsupported Encoder member '%s'", field);
            sw_expect_sym(p, "(");
            sw_expect_sym(p, ")");
            v.type = sw_type_intern(p, SW_T_SINGLE_ENCODING, 0, 0);
            v.lv_var = NULL;
            continue;
        }
        if (v.type >= 0 && p->types[v.type].kind == SW_T_SINGLE_ENCODING) {
            v = sw_single_encode(p, v, field, line);
            continue;
        }
        if (v.type >= 0 && p->types[v.type].kind == SW_T_UNKEYED_DECODING) {
            v = json_unkeyed_member(p, v, field, line);
            continue;
        }
        if (v.type >= 0 && (p->types[v.type].kind == SW_T_KEYED_DECODING ||
            (p->types[v.type].kind == SW_T_DECODER && !strcmp(field, "container")))) {
            v = json_keyed_member(p, v, field, line);
            continue;
        }
        if (p->json_user_info && v.type >= 0 && !strcmp(field, "userInfo") &&
            (p->types[v.type].kind == SW_T_DECODER || p->types[v.type].kind == SW_T_JSON_DECODER)) {
            v = sw_decoder_info(p, v, line);
            continue;
        }
        if (v.type >= 0 && p->types[v.type].kind == SW_T_DECODER) {
            if (strcmp(field, "singleValueContainer")) sw_die(line, "unsupported Decoder member '%s'", field);
            if (!p->try_mode) sw_die(line, "singleValueContainer requires try");
            sw_expect_sym(p, "(");
            sw_expect_sym(p, ")");
            v.type = sw_type_intern(p, SW_T_SINGLE_DECODING, 0, 0);
            v.n = sw_type_nvals(p, v.type);
            continue;
        }
        if (v.type >= 0 && p->types[v.type].kind == SW_T_SINGLE_DECODING && !strcmp(field, "decodeNil")) {
            sw_expect_sym(p, "(");
            sw_expect_sym(p, ")");
            if (cf_target_darwin() && !(g_cf.cli_flags & CLI_VERILOG)) {
                v = (SwVal){.type = SW_TYPE_BOOL, .n = 1, .w = {json_is_kind(p, v.w[0], "NSNull")}};
            } else {
                v.type = sw_type_intern(p, SW_T_DATA, 0, 0);
                SwVal text = sw_trim_view(p, v, 1, 1, 1, line);
                v = sw_string_compare(p, text, sw_string_value(p, "null", 4, line), "==", line);
            }
            continue;
        }
        if (v.type >= 0 && (p->types[v.type].kind == SW_T_JSON_DECODER ||
                            p->types[v.type].kind == SW_T_SINGLE_DECODING)) {
            if (strcmp(field, "decode")) sw_die(line, "unsupported JSONDecoder member '%s'", field);
            v = sw_json_decode(p, v, line);
            continue;
        }
        if (v.type >= 0 && p->types[v.type].kind == SW_T_JSON_ENCODER) {
            if (strcmp(field, "encode")) sw_die(line, "unsupported JSONEncoder member '%s'", field);
            v = sw_json_encode(p, v, line);
            continue;
        }
        if (v.type >= 0 && p->types[v.type].kind == SW_T_INPUT_STREAM) {
            if (!strcmp(field, "read")) v = sw_input_read(p, v, line);
            else if (!strcmp(field, "streamError")) v = sw_stream_error(p, v, line);
            else if (!strcmp(field, "hasBytesAvailable")) {
                uint16_t ready = sw_objc_send(p, NULL, field, v.w[0], NULL, 0);
                v = (SwVal){.type = SW_TYPE_BOOL, .n = 1, .w = {ready}};
            } else {
                if (strcmp(field, "open") && strcmp(field, "close")) sw_die(line, "unsupported InputStream member '%s'", field);
                sw_expect_sym(p, "(");
                sw_expect_sym(p, ")");
                sw_objc_send(p, NULL, field, v.w[0], NULL, 0);
                v = sw_void_value();
            }
            continue;
        }
        if (v.type >= 0 && (p->types[v.type].kind == SW_T_PIPE || p->types[v.type].kind == SW_T_FILE_HANDLE)) {
            v = sw_pipe_member(p, v, field, line);
            continue;
        }
        if (v.type >= 0 && p->types[v.type].kind == SW_T_TIMER) {
            v = sw_timer_member(p, v, field, line);
            continue;
        }
        if (v.type >= 0 && p->types[v.type].kind == SW_T_WORK_ITEM) {
            v = sw_dispatch_item_member(p, v, field, line);
            continue;
        }
        if (v.type >= 0 && p->types[v.type].kind == SW_T_QUEUE && !strcmp(field, "async")) {
            v = sw_dispatch_async(p, v, line);
            continue;
        }
        if (v.type >= 0 && p->types[v.type].kind == SW_T_QUEUE && !strcmp(field, "label")) {
            v = sw_queue_label(p, v, line);
            continue;
        }
        if (v.type >= 0 && !strcmp(field, "delegate") && (p->types[v.type].kind == SW_T_URL_SESSION ||
            p->types[v.type].kind == SW_T_URL_TASK || p->types[v.type].kind == SW_T_URL_DATA_TASK)) {
            int session = p->types[v.type].kind == SW_T_URL_SESSION;
            SwProtocol *pr = sw_protocol_requirement(p, session ? "URLSessionDelegate" : "URLSessionTaskDelegate", line);
            if (!pr) sw_die(line, "URL session delegates require Foundation");
            uint16_t obj = sw_objc_send(p, NULL, "delegate", v.w[0], NULL, 0);
            v = (SwVal){.type = sw_type_intern(p, SW_T_OPTIONAL, 0, pr->type_id), .n = 3,
                        .w = {sw_compare(CC_NE, obj, sw_const(0)), sw_const(0), obj}};
            continue;
        }
        if (v.type >= 0 && p->types[v.type].kind == SW_T_SESSION_CONFIGURATION) {
            int cookies = !strcmp(field, "httpShouldSetCookies");
            if (!cookies && strcmp(field, "timeoutIntervalForRequest") && strcmp(field, "timeoutIntervalForResource"))
                sw_die(line, "unsupported URLSessionConfiguration member '%s'", field);
            uint16_t raw = sw_objc_send(p, NULL, cookies ? "HTTPShouldSetCookies" : field, v.w[0], NULL, 0);
            v = (SwVal){.type = cookies ? SW_TYPE_BOOL : SW_TYPE_DOUBLE, .n = 1,
                        .w = {cookies ? sw_actor_norm(raw, 1, true) : sw_double_bits(p, raw, 0)}};
            continue;
        }
        if (v.type >= 0 && p->types[v.type].kind == SW_T_URL_SESSION &&
            (!strcmp(field, "data") || !strcmp(field, "bytes"))) {
            v = sw_session_load(p, v, !strcmp(field, "bytes"), line);
            continue;
        }
        if (v.type >= 0 && p->types[v.type].kind == SW_T_SESSION_BYTES && !strcmp(field, "task")) {
            v = (SwVal){.type = sw_type_intern(p, SW_T_URL_TASK, 0, 0), .n = 1, .w = {v.w[0]}};
            continue;
        }
        if (v.type >= 0 && p->types[v.type].kind == SW_T_URL_SESSION && !strcmp(field, "configuration")) {
            v = (SwVal){.type = sw_type_intern(p, SW_T_SESSION_CONFIGURATION, 0, 0), .n = 1,
                        .w = {sw_objc_send(p, NULL, field, v.w[0], NULL, 0)}};
            continue;
        }
        if (v.type >= 0 && p->types[v.type].kind == SW_T_URL_SESSION &&
            (!strcmp(field, "invalidateAndCancel") || !strcmp(field, "finishTasksAndInvalidate"))) {
            sw_expect_sym(p, "(");
            sw_expect_sym(p, ")");
            sw_objc_send(p, NULL, field, v.w[0], NULL, 0);
            v = sw_void_value();
            continue;
        }
        if (v.type >= 0 && p->types[v.type].kind == SW_T_URL_SESSION && !strcmp(field, "dataTask")) {
            v = sw_session_task(p, v, line);
            continue;
        }
        if (v.type >= 0 && (p->types[v.type].kind == SW_T_URL_TASK || p->types[v.type].kind == SW_T_URL_DATA_TASK)) {
            v = sw_session_task_member(p, v, field, line);
            continue;
        }
        if (p->checking_result && v.type == p->checking_result) {
            if (!strcmp(field, "numberOfRanges")) {
                v = (SwVal){.type = SW_TYPE_INT, .n = 1, .w = {v.w[1]}};
                continue;
            }
            if (strcmp(field, "range")) sw_die(line, "unsupported match result member '%s'", field);
            uint16_t group = sw_const(0);
            if (sw_accept_sym(p, "(")) {
                sw_foundation_label(p, "at");
                group = sw_int_wire(p, sw_expr(p, 1), "range index", line);
                sw_expect_sym(p, ")");
            }
            sw_index_check(sw_compare(CC_LO, group, v.w[1]), line);
            uint16_t offset = sw_node(OP_MUL, FLAG_PURE, 0, group, sw_const(2), WIRE_NONE, 0);
            uint16_t addr = sw_array_elem_addr(p, v.w[0], offset, line);
            v = (SwVal){.type = sw_struct_find(p, "NSRange")->type_id, .n = 2};
            for (int j = 0; j < 2; j++)
                v.w[j] = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), addr, WIRE_NONE, WIRE_NONE, 8*j);
            continue;
        }
        if (v.type >= 0 && p->types[v.type].kind == SW_T_NS_REGEX) {
            if (p->checking_result && !strcmp(field, "matches")) v = sw_regex_matches(p, v, line);
            else if (!strcmp(field, "firstMatch")) v = sw_regex_first_match(p, v, line);
            else if (!strcmp(field, "numberOfCaptureGroups"))
                v = (SwVal){.type = SW_TYPE_INT, .n = 1,
                            .w = {sw_objc_send(p, NULL, field, v.w[0], NULL, 0)}};
            else if (!strcmp(field, "pattern"))
                v = sw_nsstring_copy(p, sw_objc_send(p, NULL, field, v.w[0], NULL, 0), SW_TYPE_STRING, line);
            else sw_die(line, "unsupported NSRegularExpression member '%s'", field);
            continue;
        }
        if (v.type >= 0 && p->types[v.type].kind == SW_T_PROCESS) {
            v = sw_process_member(p, v, field, line);
            continue;
        }
        if ((v.type == SW_TYPE_DOUBLE || v.type == SW_TYPE_FLOAT) && !strcmp(field, "rounded") &&
            !(g_cf.cli_flags & CLI_VERILOG)) {
            v = sw_rounded(p, v, line);
            continue;
        }
        if (sw_float_property(&v, field, &v)) continue;
        if (v.type >= 0 && p->types[v.type].kind == SW_T_DATE_INTERVAL) {
            SwVal start = {.type = SW_TYPE_DOUBLE, .n = 1, .w = {v.w[0]}};
            SwVal duration = {.type = SW_TYPE_DOUBLE, .n = 1, .w = {v.w[1]}};
            if (!strcmp(field, "duration")) v = duration;
            else {
                SwVal end = sw_binary(p, start, "+", duration, line);
                start.type = end.type = sw_type_intern(p, SW_T_DATE, 0, 0);
                if (!strcmp(field, "start")) v = start;
                else if (!strcmp(field, "end")) v = end;
                else if (!strcmp(field, "contains")) {
                    sw_expect_sym(p, "(");
                    SwVal date = sw_convert(p, sw_expr(p, 1), start.type, line);
                    sw_expect_sym(p, ")");
                    SwVal lower = sw_binary(p, start, "<=", date, line);
                    SwVal upper = sw_binary(p, date, "<=", end, line);
                    v = (SwVal){.type = SW_TYPE_BOOL, .n = 1, .w = {
                        sw_node(OP_AND, FLAG_PURE | FLAG_BOOL, 0, lower.w[0], upper.w[0], WIRE_NONE, 0)}};
                } else sw_die(line, "unsupported DateInterval member '%s'", field);
            }
            continue;
        }
        if (v.type >= 0 && p->types[v.type].kind == SW_T_ISO_STYLE) {
            v = sw_iso_style_member(p, v, field, line);
            continue;
        }
        if (v.type == SW_TYPE_INT && p->imports_foundation && cf_target_darwin() && !strcmp(field, "formatted")) {
            v = sw_formatted_integer(p, v, line);
            continue;
        }
        if (v.type >= 0 && p->types[v.type].kind == SW_T_DATE_FORMATTER) {
            v = sw_format_date(p, v, field, line);
            continue;
        }
        if (v.type >= 0 && p->types[v.type].kind == SW_T_DATE_COMPONENTS && !strcmp(field, "isValidDate")) {
            sw_expect_sym(p, "(");
            sw_foundation_label(p, "in");
            SwVal cal = sw_convert(p, sw_expr(p, 1), sw_type_intern(p, SW_T_CALENDAR, 0, 0), line);
            sw_expect_sym(p, ")");
            uint16_t valid = sw_objc_send(p, NULL, "isValidDateInCalendar:", v.w[0], cal.w, 1);
            v = (SwVal){.type = SW_TYPE_BOOL, .n = 1, .w = {valid}};
            continue;
        }
        if (v.type >= 0 && p->types[v.type].kind == SW_T_CALENDAR) {
            v = sw_calendar_member(p, v, field, line);
            continue;
        }
        if (v.type >= 0 && p->types[v.type].kind == SW_T_DATE) {
            if (cf_target_darwin() && !strcmp(field, "formatted")) v = sw_localized_date(p, v, line);
            else v = sw_date_member(p, v, field, line);
            continue;
        }
        if (v.type >= 0 && (p->types[v.type].kind == SW_T_CAUGHT_ERROR || sw_is_error(p, v.type)) &&
            !strcmp(field, "localizedDescription")) {
            v = sw_error_text(p, v, 1, line);
            continue;
        }
        if (v.type >= 0 && p->types[v.type].kind == SW_T_COCOA_ERROR && !strcmp(field, "code")) {
            v = (SwVal){.type = sw_type_intern(p, SW_T_COCOA_CODE, 0, 0), .n = 1, .w = {v.w[0]}};
            continue;
        }
        if (v.type >= 0 && (p->types[v.type].kind == SW_T_URL_ERROR || p->types[v.type].kind == SW_T_NS_ERROR) &&
            !strcmp(field, "localizedDescription")) {
            v = (SwVal){.type = SW_TYPE_STRING, .n = 2, .w = {v.w[1], v.w[2]}};
            continue;
        }
        if (v.type >= 0 && p->types[v.type].kind == SW_T_NS_ERROR) {
            if (!strcmp(field, "domain")) v = (SwVal){.type = SW_TYPE_STRING, .n = 2, .w = {v.w[3], v.w[4]}};
            else if (!strcmp(field, "code")) v = (SwVal){.type = SW_TYPE_INT, .n = 1, .w = {v.w[0]}};
            else sw_die(line, "unsupported NSError property '%s'", field);
            continue;
        }
        if (v.type >= 0 && p->types[v.type].kind == SW_T_URL_ERROR && !strcmp(field, "code")) {
            v = (SwVal){.type = sw_type_intern(p, SW_T_URL_ERROR_CODE, 0, 0), .n = 1, .w = {v.w[0]}};
            continue;
        }
        if (v.type >= 0 && (p->types[v.type].kind == SW_T_URL_ERROR_CODE || p->types[v.type].kind == SW_T_COCOA_CODE) && !strcmp(field, "rawValue")) {
            v.type = SW_TYPE_INT;
            continue;
        }
        if (v.type >= 0 && p->types[v.type].kind == SW_T_HTTP_RESPONSE && !strcmp(field, "value")) {
            v = sw_response_header(p, v, line);
            continue;
        }
        if (v.type >= 0 && p->types[v.type].kind == SW_T_HTTP_RESPONSE && !strcmp(field, "statusCode")) {
            v = (SwVal){.type = SW_TYPE_INT, .n = 1, .w = {sw_objc_send(p, NULL, "statusCode", v.w[0], NULL, 0)}};
            continue;
        }
        if (v.type >= 0 && (p->types[v.type].kind == SW_T_URL_RESPONSE || p->types[v.type].kind == SW_T_HTTP_RESPONSE)) {
            v = sw_objc_kind(SW_T_URL_RESPONSE) ? sw_native_response_member(p, v, field, line) : sw_response_member(p, v, field, line);
            continue;
        }
        if (v.type >= 0 && p->types[v.type].kind == SW_T_URL_REQUEST && sw_objc_kind(SW_T_URL_REQUEST)) {
            v = sw_request_member(p, v, field, line);
            continue;
        }
        if (v.type >= 0 && p->types[v.type].kind == SW_T_URL_REQUEST && !strcmp(field, "url")) {
            v.type = sw_type_intern(p, SW_T_URL, 0, 0);
            v = sw_convert(p, v, sw_type_intern(p, SW_T_OPTIONAL, 0, v.type), line);
            continue;
        }
        if (v.type >= 0 && p->types[v.type].kind == SW_T_URL_COMPONENTS) {
            v = sw_components_get(p, v, field, line);
            continue;
        }
        if (sw_is_string(p, v.type) && cf_target_darwin() && !strcmp(field, "withCString")) {
            v = sw_with_c_string(p, v, line);
            continue;
        }
        if (v.type >= 0 && p->types[v.type].kind == SW_T_URL && !strcmp(field, "withUnsafeFileSystemRepresentation")) {
            int wrapped = sw_accept_sym(p, "(");
            sw_expect_sym(p, "{");
            unsigned saved = p->var_count;
            char name[48] = "$0";
            SwLexer look = p->lex;
            sw_next(&look);
            if (p->lex.t.kind == SW_ID && !strcmp(look.t.text, "in")) {
                cf_str_copy(name, sizeof(name), p->lex.t.text);
                sw_next(&p->lex);
                sw_next(&p->lex);
            }
            int path = sw_type_intern(p, SW_T_FS_PATH, 0, 0);
            SwVal bytes = {.type = sw_type_intern(p, SW_T_OPTIONAL, 0, path), .n = 3,
                           .w = {sw_compare(CC_LO, v.w[2], sw_const(2)), v.w[0], v.w[1]}};
            sw_add_local(p, name, bytes.type, bytes, line);
            v = sw_transform_body(p, p->expression_type, path, 0, line);
            sw_expect_sym(p, "}");
            if (wrapped) sw_expect_sym(p, ")");
            sw_release_locals(p, saved, line);
            p->var_count = saved;
            if (v.type == path || v.type == bytes.type) sw_die(line, "file system pointer escapes closure");
            continue;
        }
        if (v.type >= 0 && p->types[v.type].kind == SW_T_URL) {
            if (!strcmp(field, "appendPathComponent") || !strcmp(field, "deleteLastPathComponent")) {
                if (!sw_mutable_receiver(p, v)) sw_die(line, "%s requires a mutable URL", field);
                const char *method = field[0] == 'a' ? "appendingPathComponent" : "deletingLastPathComponent";
                SwVal updated = sw_url_member(p, v, method, line);
                sw_lv_store_value(p, v, updated, line);
                v = sw_void_value();
            } else if (cf_target_darwin() && !strcmp(field, "resourceValues"))
                v = sw_resource_values(p, v, line);
            else if (cf_target_darwin() && !strcmp(field, "standardizedFileURL"))
                v = sw_url_path_operation(p, v, "URLByStandardizingPath", line);
            else if (cf_target_darwin() && !strcmp(field, "appendingPathExtension"))
                v = sw_url_path_operation(p, v, "URLByAppendingPathExtension:", line);
            else if (cf_target_darwin() && !strcmp(field, "pathExtension"))
                v = sw_url_path_operation(p, v, "pathExtension", line);
            else if (cf_target_darwin() && (!strcmp(field, "resolvingSymlinksInPath") ||
                                            !strcmp(field, "deletingPathExtension"))) {
                sw_expect_sym(p, "(");
                sw_expect_sym(p, ")");
                v = sw_url_path_operation(p, v, !strcmp(field, "deletingPathExtension") ?
                                          "URLByDeletingPathExtension" : "URLByResolvingSymlinksInPath", line);
            } else if (!strcmp(field, "pathComponents")) v = sw_string_split(p, v, 0, line);
            else v = sw_url_member(p, v, field, line);
            continue;
        }
        if (v.type >= 0 && (p->types[v.type].kind == SW_T_USER_INFO_KEY || p->types[v.type].kind == SW_T_ATTRIBUTE_KEY || p->types[v.type].kind == SW_T_PASTEBOARD_TYPE) && !strcmp(field, "rawValue")) {
            v = (SwVal){.type = SW_TYPE_STRING, .n = 2, .w = {v.w[0], v.w[1]}};
            continue;
        }
        if (v.type >= 0 && p->types[v.type].kind == SW_T_UUID && !strcmp(field, "uuidString")) {
            v = sw_uuid_string(p, v, line);
            continue;
        }
        if (v.type >= 0 && p->types[v.type].kind == SW_T_CONTINUATION && !strcmp(field, "resume")) {
            v = sw_resume(p, v, line);
            continue;
        }
        if (v.type >= 0 && p->types[v.type].kind == SW_T_INSTANT && !strcmp(field, "advanced")) {
            sw_expect_sym(p, "(");
            if (p->lex.t.kind != SW_ID || strcmp(p->lex.t.text, "by")) sw_die(line, "expected by:");
            sw_next(&p->lex);
            sw_expect_sym(p, ":");
            int type = sw_type_intern(p, SW_T_DURATION, 0, 0);
            SwVal delta = sw_convert(p, sw_typed_expr(p, type), type, line);
            sw_expect_sym(p, ")");
            v = sw_binary(p, v, "+", delta, line);
            continue;
        }
        if (v.type == SW_TYPE_INT && (!strcmp(field, "addingReportingOverflow") ||
                                      !strcmp(field, "subtractingReportingOverflow"))) {
            sw_expect_sym(p, "(");
            uint16_t rhs = sw_int_wire(p, sw_expr(p, 1), field, line);
            sw_expect_sym(p, ")");
            int add = field[0] == 'a';
            uint16_t lhs = v.w[0];
            uint16_t result = sw_node(add ? OP_ADD : OP_SUB, FLAG_PURE, 0, lhs, rhs, WIRE_NONE, 0);
            /* Overflow flips the sign of lhs. For addition the result
             * differs from both inputs, for subtraction the inputs differ. */
            uint16_t a = sw_node(OP_XOR, FLAG_PURE, 0, lhs, result, WIRE_NONE, 0);
            uint16_t b = sw_node(OP_XOR, FLAG_PURE, 0, rhs, add ? result : lhs, WIRE_NONE, 0);
            uint16_t bits = sw_node(OP_AND, FLAG_PURE, 0, a, b, WIRE_NONE, 0);
            int types[] = {SW_TYPE_INT, SW_TYPE_BOOL};
            char labels[][48] = {"partialValue", "overflow"};
            v = (SwVal){.type = sw_tuple_type(p, types, labels, 2, line), .n = 2,
                        .w = {result, sw_compare(CC_LT, bits, sw_const(0))}};
            continue;
        }
        if (v.type >= 0 && p->types[v.type].kind == SW_T_CLOCK && !strcmp(field, "sleep")) {
            v = sw_clock_sleep(p, line);
            continue;
        }
        if (v.type >= 0 && p->types[v.type].kind == SW_T_CLOCK && !strcmp(field, "now")) {
            v = sw_clock_now(p, line);
            continue;
        }
        if (v.type >= 0 && p->types[v.type].kind == SW_T_DICT) {
            if (!strcmp(field, "sorted")) {
                int types[] = {p->types[v.type].ref, p->types[v.type].inner};
                char labels[][48] = {"key", "value"};
                int elem = sw_tuple_type(p, types, labels, 2, line);
                v.type = sw_array_type(p, elem, line);
                v = sw_array_sorted(p, v, line);
                continue;
            }
            v = sw_dict_member(p, v, field, line);
            continue;
        }
        if (v.type >= 0 && p->types[v.type].kind == SW_T_MUTABLE_STRING) {
            if (!strcmp(field, "replaceCharacters")) {
                sw_expect_sym(p, "(");
                sw_foundation_label(p, "in");
                SwVal range = sw_nsrange_argument(p, line);
                sw_expect_sym(p, ",");
                sw_foundation_label(p, "with");
                SwVal replacement = sw_convert(p, sw_expr(p, 1), SW_TYPE_STRING, line);
                sw_expect_sym(p, ")");
                uint16_t args[] = {range.w[0], range.w[1], sw_nsstring_object(p, replacement, line)};
                sw_objc_send(p, NULL, "replaceCharactersInRange:withString:", v.w[0], args, 3);
                sw_objc_reference(p, args[2], 0);
                v = sw_void_value();
            } else {
                v = sw_nsstring_member(p, sw_foundation_text(p, v.w[0], line), field, line);
            }
            continue;
        }
        if (v.type >= 0 && p->types[v.type].kind == SW_T_NSSTRING) {
            v = sw_nsstring_member(p, v, field, line);
            continue;
        }
        if (v.type >= 0 && p->types[v.type].kind == SW_T_LOCK) {
            v = sw_lock_method(p, v, field, line);
            continue;
        }
        if (v.type >= 0 && p->types[v.type].kind == SW_T_TEXT_RANGE) {
            SwType range = p->types[v.type];
            SwVal lo = {.type = range.ref, .n = 2, .w = {v.w[0], v.w[1]}};
            SwVal hi = {.type = range.ref, .n = 2, .w = {v.w[2], v.w[3]}};
            if (!strcmp(field, "lowerBound")) v = lo;
            else if (!strcmp(field, "upperBound")) v = hi;
            else if (!strcmp(field, "contains")) {
                sw_expect_sym(p, "(");
                SwVal key = sw_expr(p, 1);
                sw_expect_sym(p, ")");
                if (key.type < 0 || (key.type != range.ref && !(range.ref == SW_TYPE_STRING &&
                    (p->types[key.type].kind == SW_T_SCALAR || p->types[key.type].kind == SW_T_CHARACTER))))
                    sw_die(line, "range element type mismatch");
                uint16_t a = sw_string_compare(p, lo, key, "<=", line).w[0];
                uint16_t b = sw_string_compare(p, key, hi, range.inner ? "<=" : "<", line).w[0];
                v = (SwVal){.type = SW_TYPE_BOOL, .n = 1,
                            .w = {sw_node(OP_AND, FLAG_PURE | FLAG_BOOL, 0, a, b, WIRE_NONE, 0)}};
            } else sw_die(line, "unsupported text range member '%s'", field);
            continue;
        }
        if (sw_is_range(p, v.type) && (!strcmp(field, "count") || !strcmp(field, "isEmpty"))) {
            SwType range = p->types[v.type];
            if (range.ref == SW_TYPE_DOUBLE || range.ref == SW_TYPE_FLOAT) {
                if (strcmp(field, "isEmpty")) sw_die(line, "count requires an integer range");
                SwVal lo = {.type = range.ref, .n = 1, .w = {v.w[0]}};
                SwVal hi = {.type = range.ref, .n = 1, .w = {v.w[1]}};
                v = range.inner ? (SwVal){.type = SW_TYPE_BOOL, .n = 1, .w = {sw_const(0)}} :
                                  sw_binary(p, lo, "==", hi, line);
                continue;
            }
            sw_index_check(sw_compare(CC_LE, v.w[0], v.w[1]), line);
            if (!strcmp(field, "isEmpty")) {
                uint16_t empty = range.inner ? sw_const(0) : sw_compare(CC_EQ, v.w[0], v.w[1]);
                v = (SwVal){.type = SW_TYPE_BOOL, .n = 1, .w = {empty}};
            } else {
                if (range.ref != SW_TYPE_INT && p->types[range.ref].kind != SW_T_UINT32)
                    sw_die(line, "count requires an integer range");
                uint16_t distance = sw_node(OP_SUB, FLAG_PURE, 0, v.w[1], v.w[0], WIRE_NONE, 0);
                sw_index_check(sw_compare(CC_LS, distance, sw_const(INT64_MAX - range.inner)), line);
                if (range.inner) distance = sw_node(OP_ADD, FLAG_PURE, 0, distance, sw_const(1), WIRE_NONE, 0);
                v = (SwVal){.type = SW_TYPE_INT, .n = 1, .w = {distance}};
            }
            continue;
        }
        if (sw_is_range(p, v.type) && (!strcmp(field, "lowerBound") || !strcmp(field, "upperBound"))) {
            v = (SwVal){.type = p->types[v.type].ref, .n = 1, .w = {v.w[!strcmp(field, "upperBound")]}};
            continue;
        }
        if (sw_is_range(p, v.type) && !strcmp(field, "contains")) {
            sw_expect_sym(p, "(");
            SwVal key = sw_expr(p, 1);
            sw_expect_sym(p, ")");
            v = sw_binary(p, v, "~=", key, line);
            continue;
        }
        if (v.type >= 0 && p->types[v.type].kind == SW_T_CHARACTER && !strcmp(field, "unicodeScalars")) {
            v.type = sw_type_intern(p, SW_T_SCALAR_VIEW, 0, 0);
            continue;
        }
        if (v.type >= 0 && p->types[v.type].kind == SW_T_SCALAR && !strcmp(field, "properties")) {
            v = sw_scalar_property(p, v, line);
            continue;
        }
        if (v.type >= 0 && !strcmp(field, "utf8") &&
            (sw_is_string(p, v.type) || p->types[v.type].kind == SW_T_SUBSTRING ||
             p->types[v.type].kind == SW_T_SCALAR || p->types[v.type].kind == SW_T_CHARACTER)) {
            int type = sw_type_intern(p, SW_T_UTF8, 0, 0);
            if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, ".")) v.type = type;
            else v = sw_materialize_field_payload(p, v, type, line);
            continue;
        }
        if (v.type >= 0 && p->types[v.type].kind == SW_T_SCALAR && !strcmp(field, "value")) {
            v = (SwVal){.type = sw_type_intern(p, SW_T_UINT32, 0, 0), .n = 1,
                        .w = {sw_scalar_code(p, v, line)}};
            continue;
        }
        if (v.type >= 0 && (sw_is_string(p, v.type) || p->types[v.type].kind == SW_T_SUBSTRING) &&
            !strcmp(field, "filter")) {
            v.type = SW_TYPE_STRING;
            v = sw_scalar_member(p, v, field, line);
            continue;
        }
        if (v.type >= 0 && (p->types[v.type].kind == SW_T_SCALAR_SLICE ||
                            p->types[v.type].kind == SW_T_SCALAR_VIEW ||
                            p->types[v.type].kind == SW_T_SCALAR_ARRAY)) {
            v = sw_scalar_member(p, v, field, line);
            continue;
        }
        if (sw_is_string(p, v.type) && (!strcmp(field, "unicodeScalars") || !strcmp(field, "append"))) {
            int scalar = !strcmp(field, "unicodeScalars");
            int append = !scalar;
            if (scalar && p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, ".")) {
                SwLexer look = p->lex;
                sw_next(&look);
                if (look.t.kind == SW_ID && !strcmp(look.t.text, "append")) {
                    p->lex = look;
                    sw_next(&p->lex);
                    append = 1;
                }
            }
            if (append) {
                int mutable_self = v.lv_var && p->in_mutating_method && !strcmp(v.lv_var->name, "self");
                if (!v.lv_mem && (!v.lv_var || (!v.lv_var->is_var && !mutable_self)))
                    sw_die(line, "append requires a mutable String");
                sw_expect_sym(p, "(");
                SwVal item = sw_expr(p, 1);
                sw_expect_sym(p, ")");
                if (scalar) item = sw_convert(p, item, sw_type_intern(p, SW_T_SCALAR, 0, 0), line);
                else if (item.type < 0 || p->types[item.type].kind != SW_T_CHARACTER)
                    item = sw_convert(p, item, SW_TYPE_STRING, line);
                item.type = SW_TYPE_STRING;
                sw_lv_store_value(p, v, sw_string_concat(p, v, item, line), line);
                v = sw_void_value();
                continue;
            }
            v = sw_materialize_field_payload(p, v, sw_type_intern(p, SW_T_SCALAR_VIEW, 0, 0), line);
            continue;
        }
        if ((sw_is_string(p, v.type) || (v.type >= 0 && p->types[v.type].kind == SW_T_SUBSTRING)) &&
            (!strcmp(field, "drop") || !strcmp(field, "dropFirst") || !strcmp(field, "dropLast") ||
             !strcmp(field, "prefix") || !strcmp(field, "suffix"))) {
            v = sw_string_window(p, v, field, line);
            continue;
        }
        if ((sw_is_string(p, v.type) || (v.type >= 0 && p->types[v.type].kind == SW_T_SUBSTRING)) &&
            (!strcmp(field, "split") || (p->imports_foundation && !strcmp(field, "components")))) {
            v = sw_string_split(p, v, !strcmp(field, "components"), line);
            continue;
        }
        if (v.type >= 0 && p->types[v.type].kind == SW_T_CHARACTER && !strcmp(field, "wholeNumberValue")) {
            v = sw_whole_number(p, v, line);
            continue;
        }
        if (v.type >= 0 && p->types[v.type].kind == SW_T_CHARACTER &&
            (!strcmp(field, "isLetter") || !strcmp(field, "isNumber") ||
             !strcmp(field, "isUppercase") || !strcmp(field, "isLowercase"))) {
            v = (SwVal){.type = SW_TYPE_BOOL, .n = 1, .w = {sw_character_class(p, v, field, line)}};
            continue;
        }
        if (v.type >= 0 && p->types[v.type].kind == SW_T_CHARACTER &&
            (!strcmp(field, "isWhitespace") || !strcmp(field, "isNewline"))) {
            uint16_t hit = sw_whitespace(sw_scalar_code(p, v, line), !strcmp(field, "isWhitespace"), 1, 0);
            v = (SwVal){.type = SW_TYPE_BOOL, .n = 1, .w = {hit}};
            continue;
        }
        if ((!strcmp(field, "first") || !strcmp(field, "last")) &&
            (sw_is_string(p, v.type) || (v.type >= 0 && p->types[v.type].kind == SW_T_SUBSTRING)) &&
            p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "(")) {
            v = sw_character_search(p, v, field[0] == 'l', 1, line);
            continue;
        }
        if ((!strcmp(field, "firstIndex") || !strcmp(field, "lastIndex")) &&
            (sw_is_string(p, v.type) || (v.type >= 0 && p->types[v.type].kind == SW_T_SUBSTRING))) {
            v = sw_character_search(p, v, field[0] == 'l', 0, line);
            continue;
        }
        if ((!strcmp(field, "map") || !strcmp(field, "compactMap")) &&
            (sw_is_string(p, v.type) || (v.type >= 0 && p->types[v.type].kind == SW_T_SUBSTRING))) {
            v = sw_array_transform(p, v, field[0] == 'm' ? SW_MAP : SW_COMPACT_MAP, line);
            continue;
        }
        if (!strcmp(field, "allSatisfy") && (sw_is_string(p, v.type) ||
            (v.type >= 0 && p->types[v.type].kind == SW_T_SUBSTRING))) {
            SwLexer look = p->lex;
            if (!strcmp(look.t.text, "(")) sw_next(&look);
            if (look.t.kind == SW_SYM && !strcmp(look.t.text, "{")) {
                v.type = SW_TYPE_STRING;
                v = sw_scalar_member(p, v, field, line);
            } else v = sw_string_all_satisfy(p, v, line);
            continue;
        }
        if (!strcmp(field, "indices") && (sw_is_string(p, v.type) ||
            (v.type >= 0 && p->types[v.type].kind == SW_T_SUBSTRING))) {
            v = (SwVal){.type = sw_type_intern(p, SW_T_STRING_INDICES, 0, 0), .n = 3,
                        .w = {v.w[0], v.w[1], sw_const(0)}};
            continue;
        }
        if (v.type >= 0 && p->types[v.type].kind == SW_T_STRING_INDICES &&
            (!strcmp(field, "dropFirst") || !strcmp(field, "dropLast") || !strcmp(field, "first"))) {
            v = sw_string_window(p, v, field, line);
            continue;
        }
        if ((sw_is_string(p, v.type) || (v.type >= 0 && p->types[v.type].kind == SW_T_SUBSTRING)) &&
            (!strcmp(field, "removeFirst") || !strcmp(field, "removeLast") || !strcmp(field, "removeSubrange"))) {
            if (!sw_mutable_receiver(p, v)) sw_die(line, "removing a character requires a mutable String");
            sw_expect_sym(p, "(");
            int prefix = !strcmp(field, "removeSubrange");
            int one = !prefix && sw_accept_sym(p, ")"), back = !strcmp(field, "removeLast");
            uint16_t zero = sw_const(0), end = v.w[1], cut;
            SwVal removed = sw_void_value();
            if (prefix) {
                int through = sw_accept_sym(p, "...");
                if (!through) sw_expect_sym(p, "..<");
                SwVal bound = sw_expr(p, 1);
                sw_expect_sym(p, ")");
                if (bound.type < 0 || p->types[bound.type].kind != SW_T_STRING_INDEX)
                    sw_die(line, "String prefix removal requires String.Index");
                sw_index_boundary(p, v, bound.w[0], line);
                cut = through ? sw_index_step(p, v, bound.w[0], 0, line) : bound.w[0];
            } else if (one) {
                cut = sw_index_step(p, v, back ? end : zero, back, line);
                removed = sw_string_view(p, v, back ? cut : zero, back ? end : cut, SW_T_CHARACTER, line);
            } else {
                uint16_t count = sw_int_wire(p, sw_expr(p, 1), field, line);
                sw_expect_sym(p, ")");
                cut = sw_string_cut(p, v, zero, count, back, 1, line);
            }
            SwVal rest = sw_string_view(p, v, back ? zero : cut, back ? cut : end, p->types[v.type].kind, line);
            sw_lv_store_value(p, v, rest, line);
            v = removed;
            continue;
        }
        if (v.type >= 0 && p->types[v.type].kind == SW_T_SUBSTRING &&
            (!strcmp(field, "replacingOccurrences") || !strcmp(field, "trimmingCharacters") ||
             !strcmp(field, "range") || !strcmp(field, "contains") || !strcmp(field, "isEmpty") ||
             !strcmp(field, "count") || !strcmp(field, "uppercased") ||
             !strcmp(field, "lowercased") || !strcmp(field, "hasPrefix") || !strcmp(field, "hasSuffix") ||
             !strcmp(field, "first") || !strcmp(field, "last") || !strcmp(field, "index") ||
             !strcmp(field, "startIndex") || !strcmp(field, "endIndex") || !strcmp(field, "distance") ||
             !strcmp(field, "dropFirst") || !strcmp(field, "dropLast"))) v.type = SW_TYPE_STRING;
        if (sw_is_string(p, v.type)) {
            if (p->imports_foundation && !strcmp(field, "folding")) {
                v = sw_foundation_fold(p, v, line);
                continue;
            }
            if (p->imports_foundation && !strcmp(field, "write")) {
                v = sw_data_file(p, &v, 1, line);
                continue;
            }
            if (!strcmp(field, "insert")) {
                if (!v.lv_mem && (!v.lv_var || (!v.lv_var->is_var &&
                    !(p->in_mutating_method && !strcmp(v.lv_var->name, "self")))))
                    sw_die(line, "insert requires a mutable String");
                sw_expect_sym(p, "(");
                sw_expect_word(p, "contentsOf");
                sw_expect_sym(p, ":");
                SwVal content = sw_convert(p, sw_expr(p, 1), SW_TYPE_STRING, line);
                sw_expect_sym(p, ",");
                sw_expect_word(p, "at");
                sw_expect_sym(p, ":");
                SwVal index = sw_expr(p, 1);
                sw_expect_sym(p, ")");
                if (index.type < 0 || p->types[index.type].kind != SW_T_STRING_INDEX)
                    sw_die(line, "expected String.Index");
                sw_index_check(sw_compare(CC_LS, index.w[0], v.w[1]), line);
                SwVal left = sw_string_view(p, v, sw_const(0), index.w[0], SW_T_STRING, line);
                SwVal right = sw_string_view(p, v, index.w[0], v.w[1], SW_T_STRING, line);
                SwVal prefix = sw_string_concat(p, left, content, line);
                sw_lv_store_value(p, v, sw_string_concat(p, prefix, right, line), line);
                v = sw_void_value();
                continue;
            }
            if (!strcmp(field, "startIndex") || !strcmp(field, "endIndex")) {
                int type = sw_type_intern(p, SW_T_STRING_INDEX, 0, 0);
                v = (SwVal){.type = type, .n = 1, .w = {field[0] == 's' ? sw_const(0) : v.w[1]}};
                continue;
            }
            if (p->imports_foundation && (!strcmp(field, "range") || !strcmp(field, "lineRange"))) {
                v = sw_foundation_range(p, v, !strcmp(field, "lineRange"), line);
                continue;
            }
            if (!strcmp(field, "distance")) {
                sw_expect_sym(p, "(");
                v = sw_string_walk(p, v, 1, line);
                continue;
            }
            if (!strcmp(field, "index") || !strcmp(field, "formIndex")) {
                int mutate = !strcmp(field, "formIndex");
                sw_expect_sym(p, "(");
                if (!mutate && strcmp(p->lex.t.text, "before") && strcmp(p->lex.t.text, "after")) {
                    v = sw_string_walk(p, v, 0, line);
                    continue;
                }
                int back = !strcmp(p->lex.t.text, "before");
                if (!back && strcmp(p->lex.t.text, "after")) sw_die(line, "expected before: or after:");
                sw_next(&p->lex);
                sw_expect_sym(p, ":");
                SwVal pos;
                if (mutate) {
                    sw_expect_sym(p, "&");
                    if (p->lex.t.kind != SW_ID) sw_die(line, "expected a mutable String.Index variable");
                    SwVar *cursor = sw_var(p, p->lex.t.text, line);
                    if (!cursor->is_var || cursor->is_pending) sw_die(line, "expected a mutable String.Index variable");
                    sw_next(&p->lex);
                    pos = sw_read_var(p, cursor);
                } else pos = sw_expr(p, 1);
                sw_expect_sym(p, ")");
                if (pos.type < 0 || p->types[pos.type].kind != SW_T_STRING_INDEX)
                    sw_die(line, "expected String.Index");
                v = (SwVal){.type = pos.type, .n = 1, .w = {sw_index_step(p, v, pos.w[0], back, line)}};
                if (mutate) {
                    sw_lv_store_value(p, pos, v, line);
                    v = sw_void_value();
                }
                continue;
            }
            if (!strcmp(field, "last")) {
                unsigned start = sw_new_slot(p->core);
                uint32_t done = cf_new_label(line);
                sw_write_slot(start, sw_const(0));
                sw_node(OP_BRZ, 0, 0, v.w[1], WIRE_NONE, WIRE_NONE, done);
                sw_write_slot(start, sw_index_step(p, v, v.w[1], 1, line));
                sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
                SwVal tail = sw_string_view(p, v, sw_read_slot(start), v.w[1], SW_T_CHARACTER, line);
                int opt = sw_type_intern(p, SW_T_OPTIONAL, 0, tail.type);
                v = (SwVal){.type = opt, .n = 3,
                            .w = {sw_compare(CC_NE, v.w[1], sw_const(0)), tail.w[0], tail.w[1]}};
                continue;
            }
            if (!strcmp(field, "first")) {
                v = sw_string_first(p, v, line);
                continue;
            }
            int is_call = p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "(");
            if (!strcmp(field, "count")) {
                if (is_call)
                    sw_die(line, "String count is a property, not a method");
                SwVal out;
                memset(&out, 0, sizeof(out));
                out.type = SW_TYPE_INT;
                out.n = 1;
                out.w[0] = sw_utf8_length(p, v, 0, line);
                v = out;
                continue;
            }
            if (p->imports_foundation && !strcmp(field, "data")) {
                sw_expect_sym(p, "(");
                sw_expect_word(p, "using");
                sw_expect_sym(p, ":");
                sw_expect_sym(p, ".");
                sw_expect_word(p, "utf8");
                sw_expect_sym(p, ")");
                int data = sw_type_intern(p, SW_T_DATA, 0, 0);
                v.type = sw_type_intern(p, SW_T_UTF8, 0, 0);
                SwVal bytes = sw_materialize_field_payload(p, v, data, line);
                v = sw_convert(p, bytes, sw_type_intern(p, SW_T_OPTIONAL, 0, data), line);
                continue;
            }
            if (!strcmp(field, "isEmpty")) {
                if (is_call)
                    sw_die(line, "String 'isEmpty' is a property, not a method");
                SwVal out;
                memset(&out, 0, sizeof(out));
                out.type = SW_TYPE_BOOL;
                out.n = 1;
                out.w[0] = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ,
                                   v.w[1], sw_const(0), WIRE_NONE, 0);
                v = out;
                continue;
            }
            if (!strcmp(field, "hasPrefix") || !strcmp(field, "hasSuffix")) {
                if (!is_call)
                    sw_die(line, "String method '%s' must be called", field);
                SwVal args[64];
                unsigned nargs = 0;
                sw_parse_call_args(p, args, &nargs, line);
                if (nargs != 1)
                    sw_die(line, "'%s' expects 1 argument, got %u",
                           field, nargs);
                if (args[0].type >= 0 && p->types[args[0].type].kind == SW_T_SUBSTRING)
                    args[0].type = SW_TYPE_STRING;
                SwVal affix = sw_convert(p, args[0], SW_TYPE_STRING, line);
                v = sw_string_has_affix(p, v, affix,
                                        !strcmp(field, "hasSuffix"), line);
                continue;
            }
            if (!strcmp(field, "contains")) {
                SwLexer look = p->lex;
                if (is_call) sw_next(&look);
                if (!strcmp(p->lex.t.text, "{") || (look.t.kind == SW_ID && !strcmp(look.t.text, "where"))) {
                    v = sw_string_window(p, v, field, line);
                    continue;
                }
            }
            if (!strcmp(field, "contains") || !strcmp(field, "starts") ||
                !strcmp(field, "firstMatch") || !strcmp(field, "wholeMatch")) {
                if (!is_call)
                    sw_die(line, "String method '%s' must be called", field);
                SwVal args[64];
                unsigned nargs = 0;
                sw_parse_call_args(p, args, &nargs, line);
                if (nargs != 1)
                    sw_die(line, "'%s' expects 1 argument, got %u", field, nargs);
                if (args[0].type >= 0 && p->types[args[0].type].kind == SW_T_REGEX) {
                    v = sw_string_regex(p, v, args[0].type, field, line);
                    continue;
                }
                if (strcmp(field, "contains")) sw_die(line, "'%s' requires a regex literal", field);
                if (args[0].type >= 0 && p->types[args[0].type].kind == SW_T_CHARACTER) args[0].type = SW_TYPE_STRING;
                SwVal needle = sw_convert(p, args[0], SW_TYPE_STRING, line);
                v = sw_string_contains(p, v, needle, line);
                continue;
            }
            if (p->imports_foundation && (!strcmp(field, "capitalized") ||
                !strcmp(field, "localizedCaseInsensitiveContains") || !strcmp(field, "caseInsensitiveCompare") ||
                !strcmp(field, "localizedCaseInsensitiveCompare") || !strcmp(field, "localizedStandardCompare"))) {
                v = sw_nsstring_member(p, v, field, line);
                continue;
            }
            if (p->imports_foundation && !strcmp(field, "trimmingCharacters")) {
                sw_expect_sym(p, "(");
                if (p->lex.t.kind != SW_ID || strcmp(p->lex.t.text, "in"))
                    sw_die(line, "expected in: for trimmingCharacters");
                sw_next(&p->lex);
                sw_expect_sym(p, ":");
                if (p->lex.t.kind == SW_ID) {
                    v = sw_foundation_trim_set(p, v, line);
                    continue;
                }
                sw_expect_sym(p, ".");
                if (p->lex.t.kind != SW_ID) sw_die(line, "expected a character set");
                const char *set = p->lex.t.text;
                int both = !strcmp(set, "whitespacesAndNewlines");
                int spaces = both || !strcmp(set, "whitespaces");
                int newlines = both || !strcmp(set, "newlines");
                if (!spaces && !newlines) sw_die(line, "unsupported character set '%s'", set);
                sw_next(&p->lex);
                sw_expect_sym(p, ")");
                v = sw_string_trim(p, v, spaces, newlines, line);
                continue;
            }
            if (!strcmp(field, "uppercased") || !strcmp(field, "lowercased")) {
                if (!is_call)
                    sw_die(line, "String method '%s' must be called", field);
                SwVal args[64];
                unsigned nargs = 0;
                sw_parse_call_args(p, args, &nargs, line);
                if (nargs != 0)
                    sw_die(line, "'%s' expects no arguments, got %u",
                           field, nargs);
                v = sw_string_case(p, v, field[0] == 'u', line);
                continue;
            }
            if (!strcmp(field, "replacingOccurrences")) {
                if (!is_call)
                    sw_die(line,
                           "String method 'replacingOccurrences' must be called");
                if (p->imports_foundation && cf_target_darwin()) {
                    v = sw_foundation_replace(p, v, line);
                    continue;
                }
                SwVal args[64];
                unsigned nargs = 0;
                sw_parse_call_args(p, args, &nargs, line);
                if (nargs != 2)
                    sw_die(line,
                           "'replacingOccurrences' expects 2 arguments, got %u",
                           nargs);
                SwVal from = sw_convert(p, args[0], SW_TYPE_STRING, line);
                SwVal to = sw_convert(p, args[1], SW_TYPE_STRING, line);
                v = sw_string_replace(p, v, from, to, line);
                continue;
            }
            if (is_call)
                sw_die(line, "String method '%s' is not in the S7e subset",
                       field);
            if (v.type == SW_TYPE_STRING) {
                int i = 0;
                for (; i < p->string_getter_count; i++) {
                    int file = p->string_getter_file[i];
                    if ((!file || file == sw_source_file(line)) &&
                        !strcmp(field, p->string_getters[i].name)) break;
                }
                if (i < p->string_getter_count) {
                    v = sw_value_call_method(p, v.type, "String", &p->string_getters[i], v, line);
                    continue;
                }
            }
            sw_die(line, "String has no member '%s'", field);
        }
        if (sw_is_array(p, v.type)) {
            int is_call = p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "(");
            if (!strcmp(field, "count")) {
                if (is_call)
                    sw_die(line, "array count is a property, not a method");
                SwVal out;
                memset(&out, 0, sizeof(out));
                out.type = SW_TYPE_INT;
                out.n = 1;
                out.w[0] = v.w[1];
                v = out;
                continue;
            }
            if (!strcmp(field, "isEmpty")) {
                if (is_call)
                    sw_die(line, "array 'isEmpty' is a property, not a method");
                v = sw_array_is_empty(p, v, line);
                continue;
            }
            if (is_call) {
                v = sw_array_method_call(p, v, field, line);
                continue;
            }
            if (!strcmp(field, "append") || !strcmp(field, "removeLast") ||
                !strcmp(field, "insert") || !strcmp(field, "remove") ||
                !strcmp(field, "removeAll") || !strcmp(field, "contains"))
                sw_die(line, "array method '%s' must be called", field);
            sw_die(line, "array has no member '%s'", field);
        }
        if (sw_is_actor(p, v.type)) {
            SwActor *ac = &p->actors[p->types[v.type].ref];
            int fi = sw_actor_field_index(ac, field);
            if (fi >= 0 && !(p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "("))) {
                if (ac->nonisolated[fi]) {
                    int self = p->in_actor_method && v.lv_var && !strcmp(v.lv_var->name, "self");
                    if (!self && v.n != 1) sw_die(line, "malformed actor handle");
                    uint16_t id = self ? sw_const(p->actor_self_id) : v.w[0];
                    v = sw_actor_shared_value(p, ac, fi, id, line);
                    continue;
                }
                if (!p->in_actor_method)
                    sw_die(line, "actor '%s' field '%s' is isolated; call a method instead",
                           ac->name, field);
                v = sw_actor_isolated_field(p, v.lv_var, fi, line);
                continue;
            }
            int mi = sw_actor_method_index(ac, field);
            if (mi >= 0 && (ac->methods[mi].is_getter ||
                            (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "(")))) {
                if (p->in_actor_method && v.lv_var == &p->vars[0]) {
                    v = sw_isolated_method(p, ac, mi, line);
                    continue;
                }
                if (p->in_actor_method)
                    sw_die(line, "cross-actor calls from actor methods are unsupported");
                v = sw_actor_call_method(p, ac, mi, v, line);
                continue;
            }
            if (fi >= 0)
                sw_die(line, "actor field '%s.%s' is not callable", ac->name, field);
            if (mi >= 0)
                sw_die(line, "actor method '%s.%s' must be called", ac->name, field);
            sw_die(line, "actor '%s' has no method '%s'", ac->name, field);
        }
        /* A concrete property takes precedence over an extension getter. */
        if (sw_is_struct(p, v.type) || sw_is_enum(p, v.type) || sw_is_class(p, v.type)) {
            int ref = p->types[v.type].ref;
            int present = sw_is_struct(p, v.type) ?
                sw_struct_field_index(&p->structs[ref], field) >= 0 ||
                sw_struct_member_index(&p->structs[ref], field, 1) >= 0 :
                sw_is_class(p, v.type) ? sw_class_field_index(&p->classes[ref], field) >= 0 ||
                sw_class_method_index(&p->classes[ref], field) >= 0 :
                sw_enum_method_index(&p->enums[ref], field) >= 0;
            int matched = 0;
            for (int i = 0; !present && i < p->protocol_count; i++) {
                SwProtocol *pr = &p->protocols[i];
                int pi = sw_protocol_prop_index(pr, field);
                if (pi < 0) continue;
                SwProtoProp *prop = &pr->props[pi];
                if ((!prop->default_core && !prop->default_nil) || !sw_type_conforms(p, v.type, i)) continue;
                if (prop->default_core) {
                    SwVal receiver = sw_convert(p, v, pr->type_id, line);
                    v = sw_proto_get_property(p, pr, prop, receiver, line);
                } else v = sw_optional_none(p, prop->type, line);
                matched = 1;
                break;
            }
            if (matched) continue;
        }
        if (sw_is_protocol(p, v.type)) {
            SwProtocol *pr = &p->protocols[p->types[v.type].ref];
            if (sw_delegate_protocol(pr->name) && !strcmp(field, "urlSession")) {
                v = sw_delegate_method(p, v, field, line);
                continue;
            }
            int pi = sw_protocol_prop_index(pr, field);
            if (pi >= 0 && !(p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "("))) {
                v = sw_proto_get_property(p, pr, &pr->props[pi], v, line);
                continue;
            }
            if (!strcmp(pr->name, "URLProtocolClient") &&
                (!strcmp(field, "urlProtocol") || !strcmp(field, "urlProtocolDidFinishLoading"))) {
                v = sw_url_client_call(p, v, field, line);
                continue;
            }
            int mi = sw_protocol_method_index(pr, field);
            if (mi < 0) {
                if (pi >= 0)
                    sw_die(line, "protocol property '%s.%s' is not callable",
                           pr->name, field);
                sw_die(line, "protocol '%s' has no member '%s'", pr->name, field);
            }
            if (!(p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "(")))
                sw_die(line, "protocol method '%s.%s' must be called", pr->name, field);
            SwVal args[64];
            unsigned nargs = 0;
            SwFunc *selected = sw_protocol_args(p, pr, &pr->methods[mi], args, &nargs, line);
            v = sw_proto_call(p, pr, selected, v, args, nargs, line);
            continue;
        }
        if (sw_is_class(p, v.type)) {
            SwClass *cd = &p->classes[p->types[v.type].ref];
            if (cd->url_protocol && (!strcmp(field, "request") || !strcmp(field, "client"))) {
                v = sw_url_protocol_property(p, v.w[0], field, line);
                continue;
            }
            int fi = sw_class_field_index(cd, field);
            if (fi >= 0 && (sw_callable_field(p, cd->fields[fi].type) || !(p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "(")))) {
                if (v.n != 1) sw_die(line, "malformed class value");
                uint16_t obj = v.w[0];
                v = sw_class_load_field(p, cd, fi, obj, line);
                v.lv_mem = !cd->fields[fi].is_let && sw_class_setter_visible(p, cd, fi, line);
                v.lv_base = obj;
                v.lv_byte_off = cd->field_off[fi] * 8;
                continue;
            }
            int mi = sw_class_method_index(cd, field);
            if (mi >= 0 && cd->methods[mi].is_getter && p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "(")) {
                int method = sw_class_member_index(cd, field, 0);
                if (method >= 0) mi = method;
            }
            if (mi < 0 && (cd->nsobject || cd->view_dealloc) && (!strcmp(field, "responds") || !strcmp(field, "performSelector"))) {
                uint16_t receiver = v.w[0];
                if (cd->view_dealloc) {
                    sw_view_isolation(p, line);
                    receiver = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), receiver, WIRE_NONE, WIRE_NONE, 0);
                }
                int responds = !strcmp(field, "responds");
                sw_expect_sym(p, "(");
                sw_foundation_label(p, responds ? "to" : "onMainThread");
                uint16_t args[3] = {sw_parse_selector(p, cd, line)};
                if (responds) {
                    sw_expect_sym(p, ")");
                    uint16_t ok = sw_objc_send(p, NULL, "respondsToSelector:", receiver, args, 1);
                    v = (SwVal){.type = SW_TYPE_BOOL, .n = 1, .w = {sw_actor_norm(ok, 1, true)}};
                } else {
                    sw_expect_sym(p, ",");
                    sw_foundation_label(p, "with");
                    SwVal sender = sw_expr(p, 1);
                    if (sender.type == SW_TYPE_NIL) args[1] = sw_const(0);
                    else if (sw_is_class(p, sender.type) && p->classes[p->types[sender.type].ref].nsobject)
                        args[1] = sender.w[0];
                    else if (sw_is_class(p, sender.type) && p->classes[p->types[sender.type].ref].view_dealloc)
                        args[1] = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), sender.w[0], WIRE_NONE, WIRE_NONE, 0);
                    else sw_die(line, "expected NSObject action sender");
                    sw_expect_sym(p, ",");
                    sw_foundation_label(p, "waitUntilDone");
                    sw_expect_word(p, "true");
                    sw_expect_sym(p, ")");
                    args[2] = sw_const(1);
                    sw_objc_send(p, NULL, "performSelectorOnMainThread:withObject:waitUntilDone:", receiver, args, 3);
                    v = sw_void_value();
                }
                continue;
            }
            if (mi < 0 && cd->appkit_controller == SW_VIEW_CONTROLLER && !strcmp(field, "view")) {
                sw_view_isolation(p, line);
                uint16_t obj = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), v.w[0], WIRE_NONE, WIRE_NONE, 0);
                uint16_t view = sw_objc_send(p, "NSViewController", "view", obj, NULL, 0);
                sw_objc_reference(p, view, 1);
                v = (SwVal){.type = sw_named_type(p, "NSView"), .n = 1, .w = {view}};
                sw_owned_result(p, v, line);
                continue;
            }
            if (mi < 0 && cd->view_dealloc && (!cd->appkit_controller ||
                (cd->appkit_controller == SW_WINDOW_CONTROLLER && !strcmp(field, "window")))) {
                uint16_t receiver = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), v.w[0], WIRE_NONE, WIRE_NONE, 0);
                if (!strcmp(field, "isHidden") || (p->types[cd->view_base].ref == 4 && !strcmp(field, "isEnabled")))
                    v = sw_view_bool(p, receiver, !strcmp(field, "isHidden"), line);
                else if (p->types[cd->view_base].ref == 2 && !strcmp(field, "scrollerStyle"))
                    v = sw_scroller_style(p, receiver, line);
                else v = sw_view_member(p, receiver, cd->view_base, field, line);
                continue;
            }
            if (mi < 0 && cd->nsobject && !strcmp(field, "conforms")) {
                sw_expect_sym(p, "(");
                if (p->lex.t.kind != SW_ID || strcmp(p->lex.t.text, "to"))
                    sw_die(line, "conforms requires to:");
                sw_next(&p->lex);
                sw_expect_sym(p, ":");
                const char *proto = sw_delegate_protocol(p->lex.t.text);
                if (!proto) sw_die(line, "expected a URLSession delegate protocol");
                sw_next(&p->lex);
                sw_expect_sym(p, ".");
                if (p->lex.t.kind != SW_ID || strcmp(p->lex.t.text, "self"))
                    sw_die(line, "expected protocol.self");
                sw_next(&p->lex);
                sw_expect_sym(p, ")");
                uint16_t ref = sw_objc_lookup(p, "objc_getProtocol", proto);
                v = (SwVal){.type = SW_TYPE_BOOL, .n = 1,
                            .w = {sw_objc_send(p, NULL, "conformsToProtocol:", v.w[0], &ref, 1)}};
                continue;
            }
            if (mi < 0 && cd->nsobject && !strcmp(field, "hash")) {
                v = (SwVal){.type = SW_TYPE_INT, .n = 1,
                            .w = {sw_objc_send(p, NULL, "hash", v.w[0], NULL, 0)}};
                continue;
            }
            if (mi < 0 && cd->nsobject && !strcmp(field, "isEqual")) {
                sw_expect_sym(p, "(");
                SwVal other = sw_expr(p, 1);
                sw_expect_sym(p, ")");
                if (!sw_is_class(p, other.type) || !p->classes[p->types[other.type].ref].nsobject)
                    sw_die(line, "isEqual requires an NSObject subclass");
                v = (SwVal){.type = SW_TYPE_BOOL, .n = 1,
                            .w = {sw_objc_send(p, NULL, "isEqual:", v.w[0], other.w, 1)}};
                continue;
            }
            if (mi >= 0 && cd->methods[mi].is_getter) {
                if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "("))
                    sw_die(line, "computed property '%s' is not callable", field);
                v = sw_class_call_method(p, cd, &cd->methods[mi], v.w[0], line);
                continue;
            }
            if (mi >= 0 && p->lex.t.kind == SW_SYM &&
                !strcmp(p->lex.t.text, "<") && cd->methods[mi].is_generic)
                sw_die(line, "explicit generic arguments are not in the S8b subset");
            if (mi >= 0 && p->lex.t.kind == SW_SYM && (!strcmp(p->lex.t.text, "(") || !strcmp(p->lex.t.text, "{"))) {
                if (v.n != 1) sw_die(line, "malformed class value");
                v = sw_class_call_method(p, cd, &cd->methods[mi], v.w[0], line);
                continue;
            }
            if (mi < 0 && p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "(")) {
                SwFunc *dreq = NULL;
                SwProtocol *dpr = sw_proto_default_for_type(p, v.type, field, &dreq);
                if (dpr) {
                    v = sw_concrete_proto_call(p, dpr, dreq, v, line);
                    continue;
                }
            }
            if (fi >= 0)
                sw_die(line, "class field '%s.%s' is not callable", cd->name, field);
            sw_die(line, "class '%s' has no member '%s'", cd->name, field);
        }
        if (sw_is_enum(p, v.type)) {
            SwEnum *en = &p->enums[p->types[v.type].ref];
            if ((en->double_raw || en->integer_raw) && !strcmp(field, "rawValue")) {
                v = sw_enum_raw_number(en, v);
                continue;
            }
            if (en->string_raw && (!strcmp(field, "rawValue") ||
                (en->coding_key && !strcmp(field, "stringValue")))) {
                v = sw_enum_raw_string(p, v, line);
                continue;
            }
            if (en->coding_key && !strcmp(field, "intValue")) {
                v = sw_optional_none(p, sw_type_intern(p, SW_T_OPTIONAL, 0, SW_TYPE_INT), line);
                continue;
            }
            int mi = sw_enum_method_index(en, field);
            if (mi >= 0 && en->methods[mi].is_getter) {
                if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "("))
                    sw_die(line, "computed property '%s' is not callable", field);
                v = sw_value_call_method(p, v.type, en->name, &en->methods[mi], v, line);
                continue;
            }
            if (mi >= 0 && p->lex.t.kind == SW_SYM &&
                !strcmp(p->lex.t.text, "<") && en->methods[mi].is_generic)
                sw_die(line, "explicit generic arguments are not in the S8b subset");
            if (mi >= 0 && p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "(")) {
                v = sw_value_call_method(p, v.type, en->name, &en->methods[mi], v, line);
                continue;
            }
            if (mi < 0 && p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "(")) {
                SwFunc *dreq = NULL;
                SwProtocol *dpr = sw_proto_default_for_type(p, v.type, field, &dreq);
                if (dpr) {
                    v = sw_concrete_proto_call(p, dpr, dreq, v, line);
                    continue;
                }
            }
            if (mi >= 0)
                sw_die(line, "method '%s.%s' must be called", en->name, field);
            sw_die(line, "enum '%s' has no member '%s'", en->name, field);
        }
        if (!sw_is_struct(p, v.type))
            sw_die(line, "member access on a non-struct value");
        SwStruct *sd = &p->structs[p->types[v.type].ref];
        int fi = sw_struct_field_index(sd, field);
        if (fi >= 0 && (sw_callable_field(p, sd->fields[fi].type) || !(p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "(")))) {
            v = sw_struct_field(p, v, fi);
            if (sd->fields[fi].is_let) { v.lv_var = NULL; v.lv_mem = 0; }
            continue;
        }
        int calling = p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "(");
        int mi = sw_struct_member_index(sd, field, !calling);
        if (mi < 0) mi = sw_struct_method_index(sd, field);
        if (mi < 0 && sd->option_set && !strcmp(field, "isEmpty")) {
            uint16_t empty = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, v.w[0], sw_const(0), WIRE_NONE, 0);
            v = (SwVal){.type = SW_TYPE_BOOL, .n = 1, .w = {empty}};
            continue;
        }
        if (mi < 0 && sd->option_set && !strcmp(field, "insert")) {
            if (!v.lv_mem && (!v.lv_var || !v.lv_var->is_var))
                sw_die(line, "OptionSet.insert requires mutable storage");
            sw_expect_sym(p, "(");
            SwVal member = sw_convert(p, sw_typed_expr(p, v.type), v.type, line);
            sw_expect_sym(p, ")");
            uint16_t bits = sw_node(OP_OR, FLAG_PURE, 0, v.w[0], member.w[0], WIRE_NONE, 0);
            uint16_t inserted = sw_compare(CC_NE, bits, v.w[0]);
            sw_store_binding(p, v, sw_option_value(p, v.type, bits, line), line);
            int types[] = {SW_TYPE_BOOL, v.type};
            char labels[][48] = {"inserted", "memberAfterInsert"};
            int tuple = sw_tuple_type(p, types, labels, 2, line);
            v = (SwVal){.type = tuple, .n = 2, .w = {inserted, member.w[0]}};
            continue;
        }
        int subset = !strcmp(field, "isSubset"), superset = !strcmp(field, "isSuperset");
        if (mi < 0 && sd->option_set && (subset || superset || !strcmp(field, "contains") ||
            !strcmp(field, "union") || !strcmp(field, "intersection") || !strcmp(field, "subtracting"))) {
            sw_expect_sym(p, "(");
            if (subset || superset) {
                sw_expect_word(p, "of");
                sw_expect_sym(p, ":");
            }
            SwVal other = sw_convert(p, sw_typed_expr(p, v.type), v.type, line);
            sw_expect_sym(p, ")");
            uint16_t mask = other.w[0];
            if (!strcmp(field, "subtracting"))
                mask = sw_node(OP_XOR, FLAG_PURE, 0, mask, sw_const(-1), WIRE_NONE, 0);
            uint16_t bits = sw_node(!strcmp(field, "union") ? OP_OR : OP_AND, FLAG_PURE, 0,
                                    v.w[0], mask, WIRE_NONE, 0);
            if (subset || superset || !strcmp(field, "contains")) {
                uint16_t has = sw_compare(CC_EQ, bits, subset ? v.w[0] : mask);
                v = (SwVal){.type = SW_TYPE_BOOL, .n = 1, .w = {has}};
            } else v = sw_option_value(p, v.type, bits, line);
            continue;
        }
        if (mi >= 0 && sd->methods[mi].is_getter) {
            if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "("))
                sw_die(line, "computed property '%s' is not callable", field);
            v = sw_value_call_method(p, v.type, sd->name, &sd->methods[mi], v, line);
            continue;
        }
        if (mi >= 0 && p->lex.t.kind == SW_SYM &&
            !strcmp(p->lex.t.text, "<") && sd->methods[mi].is_generic)
            sw_die(line, "explicit generic arguments are not in the S8b subset");
        if (mi >= 0 && p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "(")) {
            v = sw_value_call_method(p, v.type, sd->name, &sd->methods[mi], v, line);
            continue;
        }
        if (mi < 0 && p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "(")) {
            SwFunc *dreq = NULL;
            SwProtocol *dpr = sw_proto_default_for_type(p, v.type, field, &dreq);
            if (dpr) {
                v = sw_concrete_proto_call(p, dpr, dreq, v, line);
                continue;
            }
        }
        if (fi >= 0)
            sw_die(line, "struct field '%s.%s' is not callable", sd->name, field);
        if (mi >= 0)
            sw_die(line, "method '%s.%s' must be called", sd->name, field);
        if (sd->dynamic_base[0] && !calling) {
            int base = sw_struct_field_index(sd, sd->dynamic_base);
            if (base >= 0) v = sw_struct_field(p, v, base);
            else {
                int getter = sw_struct_member_index(sd, sd->dynamic_base, 1);
                v = sw_value_call_method(p, v.type, sd->name, &sd->methods[getter], v, line);
            }
            SwStruct *root = &p->structs[p->types[sd->dynamic_root].ref];
            int member = sw_struct_field_index(root, field);
            int getter = sw_struct_member_index(root, field, 1);
            if (member >= 0) v = sw_struct_field(p, v, member);
            else if (getter >= 0 && !root->methods[getter].is_mutating)
                v = sw_value_call_method(p, v.type, root->name, &root->methods[getter], v, line);
            else sw_die(line, "unknown dynamic member '%s'", field);
            v.lv_var = NULL;
            v.lv_mem = 0;
            continue;
        }
        sw_die(line, "struct '%s' has no member '%s'", sd->name, field);
    }
    if (chain_line) {
        if (v.type == SW_TYPE_VOID) {
            sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, missing);
            return sw_void_value();
        }
        if (v.type < 0) sw_die(chain_line, "expected a value after optional chaining");
        if (!sw_is_optional(p, v.type))
            v = sw_convert(p, v, sw_type_intern(p, SW_T_OPTIONAL, 0, v.type), chain_line);
        uint32_t end = cf_new_label(chain_line);
        unsigned slots[SW_MAX_WIRES];
        for (int i = 0; i < v.n; i++) {
            slots[i] = sw_new_slot(p->core);
            sw_write_slot(slots[i], v.w[i]);
        }
        sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, end);
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, missing);
        for (int i = 0; i < v.n; i++) sw_write_slot(slots[i], sw_const(0));
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, end);
        SwVal result = {.type = v.type, .n = v.n};
        for (int i = 0; i < v.n; i++) result.w[i] = sw_read_slot(slots[i]);
        return result;
    }
    return v;
}



SwVal sw_unary(SwiftParser *p) {
    int nest_line = p->lex.t.line;
    sw_nest_enter(p, nest_line);
    SwVal r;
    if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "try")) {
        int suffix = p->lex.src[p->lex.pos];
        sw_next(&p->lex);
        int mode = suffix == '?' && sw_accept_sym(p, "?") ? 1 :
                   suffix == '!' && sw_accept_sym(p, "!") ? 2 : 3;
        int saved = p->try_mode;
        p->try_mode = mode;
        r = sw_unary(p);
        p->try_mode = saved;
        sw_nest_leave(p);
        return r;
    }
    if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "await")) {
        int await_line = p->lex.t.line;
        sw_next(&p->lex);
        if (p->lex.t.kind == SW_ID) {
            if (!strcmp(p->lex.t.text, "withCheckedContinuation") ||
                !strcmp(p->lex.t.text, "withCheckedThrowingContinuation") ||
                !strcmp(p->lex.t.text, "withTaskCancellationHandler")) {
                int mode = p->try_mode;
                p->try_mode = 0;
                r = sw_with_continuation(p, mode, await_line);
                p->try_mode = mode;
                sw_nest_leave(p);
                return r;
            }
            SwVar *pv = sw_find_var(p, p->lex.t.text);
            if (pv && pv->is_pending > 0) {
                sw_next(&p->lex);
                r = sw_actor_await_pending(p, pv, await_line);
                sw_nest_leave(p);
                return r;
            }
        }
        p->awaiting++;
        r = sw_unary(p);
        p->awaiting--;
        sw_nest_leave(p);
        return r;
    }
    if (sw_accept_sym(p, "~")) {
        SwVal value = sw_unary(p);
        if (value.integer_literal && sw_fixed_integer(p, p->expression_type))
            value = sw_convert(p, value, p->expression_type, nest_line);
        if (value.type != SW_TYPE_INT && !sw_fixed_integer(p, value.type))
            sw_die(nest_line, "bitwise complement requires an integer");
        SwTKind kind = p->types[value.type].kind;
        int64_t mask = kind == SW_T_UINT8 ? UINT8_MAX : kind == SW_T_UINT16 ? UINT16_MAX : kind == SW_T_UINT32 ? (int64_t)UINT32_MAX : -1;
        uint16_t bits = sw_node(OP_XOR, FLAG_PURE, 0, value.w[0], sw_const(mask), WIRE_NONE, 0);
        sw_nest_leave(p);
        return (SwVal){.type = value.type, .n = 1, .w = {bits}};
    }
    if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "-")) {
        int line = p->lex.t.line;
        sw_next(&p->lex);
        SwVal value = sw_unary(p);
        if (value.type == SW_TYPE_DOUBLE || value.type == SW_TYPE_FLOAT) {
            value.w[0] = sw_node(OP_XOR, FLAG_PURE, 0, value.w[0], sw_const(INT64_MIN), WIRE_NONE, 0);
            sw_nest_leave(p);
            return value;
        }
        uint16_t w = sw_int_wire(p, value, "unary '-'", line);
        uint16_t zero = sw_const(0);
        memset(&r, 0, sizeof(r));
        r.type = SW_TYPE_INT;
        r.n = 1;
        r.integer_literal = -value.integer_literal;
        r.w[0] = sw_node(OP_SUB, FLAG_PURE, 0, zero, w, WIRE_NONE, 0);
        if (value.type >= 0 && p->types[value.type].kind == SW_T_INT64) r.type = value.type;
        if (value.type >= 0 && (p->types[value.type].kind == SW_T_INT32 || p->types[value.type].kind == SW_T_C_CHAR))
            r = sw_checked_integer(p, r, p->types[value.type].kind, line);
        sw_nest_leave(p);
        return r;
    }
    if (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "!")) {
        int line = p->lex.t.line;
        sw_next(&p->lex);
        SwVal value = sw_unary(p);
        if (sw_is_optional(p, value.type)) {
            int inner = p->types[value.type].inner;
            int n = sw_type_nvals(p, inner);
            memset(&r, 0, sizeof(r));
            r.type = inner;
            r.n = n;
            for (int i = 0; i < n; i++) r.w[i] = value.w[1 + i];
            sw_nest_leave(p);
            return r;
        }
        uint16_t w = sw_bool_wire(p, value, "unary '!'", line);
        uint16_t zero = sw_const(0);
        memset(&r, 0, sizeof(r));
        r.type = SW_TYPE_BOOL;
        r.n = 1;
        r.w[0] = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, w, zero,
                         WIRE_NONE, 0);
        sw_nest_leave(p);
        return r;
    }
    r = sw_postfix(p, -1);
    sw_nest_leave(p);
    return r;
}



/* Swift reverses direction for negative counts and saturates oversized
 * shifts. Mask the hardware count even when the result will be discarded. */
static SwVal sw_shift(SwiftParser *p, SwVal value, SwVal count, int left, int line) {
    SwTKind kind = value.type >= 0 ? p->types[value.type].kind : SW_T_INT;
    SwTKind rhs = count.type >= 0 ? p->types[count.type].kind : SW_T_INT;
    int uns = kind == SW_T_UINT64 || kind == SW_T_UINT32 || kind == SW_T_UINT16 || kind == SW_T_UINT8;
    int count_uns = rhs == SW_T_UINT64 || rhs == SW_T_UINT32 || rhs == SW_T_UINT16 || rhs == SW_T_UINT8;
    int width = kind == SW_T_UINT32 ? 32 : kind == SW_T_UINT16 ? 16 : kind == SW_T_UINT8 ? 8 : 64;
    if ((!uns && value.type != SW_TYPE_INT) || (!count_uns && count.type != SW_TYPE_INT))
        sw_die(line, "shift requires integer operands");
    uint16_t x = value.w[0], n = count.w[0], zero = sw_const(0);
    uint16_t neg = count_uns ? zero :
        sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, n, zero, WIRE_NONE, 0);
    uint16_t opposite = sw_node(OP_SUB, FLAG_PURE, 0, zero, n, WIRE_NONE, 0);
    uint16_t mag = sw_node(OP_MUX, FLAG_PURE, 0, opposite, n, neg, 0);
    uint16_t large = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_HS, mag, sw_const(width), WIRE_NONE, 0);
    uint16_t amount = sw_node(OP_AND, FLAG_PURE, 0, mag, sw_const(width - 1), WIRE_NONE, 0);
    uint16_t l = sw_node(OP_SHL, FLAG_PURE, 0, x, amount, WIRE_NONE, 0);
    if (width < 64)
        l = sw_node(OP_AND, FLAG_PURE, 0, l, sw_const(width == 8 ? UINT8_MAX : width == 16 ? UINT16_MAX : UINT32_MAX), WIRE_NONE, 0);
    uint16_t r = sw_node(uns ? OP_LSR : OP_ASR, FLAG_PURE, 0, x, amount, WIRE_NONE, 0);
    uint16_t sign = uns ? zero : sw_node(OP_ASR_IMM, FLAG_PURE, 63, x, WIRE_NONE, WIRE_NONE, 0);
    l = sw_node(OP_MUX, FLAG_PURE, 0, zero, l, large, 0);
    r = sw_node(OP_MUX, FLAG_PURE, 0, sign, r, large, 0);
    uint16_t result = sw_node(OP_MUX, FLAG_PURE, 0, left ? r : l, left ? l : r, neg, 0);
    return (SwVal){.type = value.type, .n = 1, .w = {result},
                   .shifted_literal = value.integer_literal > 0};
}

static uint16_t sw_identity_reference(SwiftParser *p, SwVal value, int line) {
    if (value.type == SW_TYPE_NIL) return sw_const(0);
    int optional = sw_is_optional(p, value.type);
    int type = optional ? p->types[value.type].inner : value.type;
    int boxed = sw_is_protocol(p, type) && p->protocols[p->types[type].ref].class_only;
    if (type < 0 || p->types[type].kind == SW_T_URL_REQUEST || (!boxed && !sw_is_class(p, type) && p->types[type].kind != SW_T_URL_RESPONSE &&
        p->types[type].kind != SW_T_HTTP_RESPONSE && p->types[type].kind != SW_T_FILE_MANAGER &&
        !sw_objc_kind(p->types[type].kind)))
        sw_die(line, "identity comparison requires two values of the same class type");
    if (value.n != 1 + boxed + optional) sw_die(line, "malformed class value");
    uint16_t obj = value.w[value.n - 1];
    return optional ? sw_node(OP_MUX, FLAG_PURE, 0, obj, sw_const(0), value.w[0], 0) : obj;
}

SwVal sw_binary(SwiftParser *p, SwVal left, const char *op, SwVal right,
                       int line) {
    if (left.type >= 0 && left.type == right.type &&
        (p->types[left.type].kind == SW_T_OBJECT_ID || p->types[left.type].kind == SW_T_SELECTOR) &&
        (!strcmp(op, "==") || !strcmp(op, "!=")))
        return (SwVal){.type = SW_TYPE_BOOL, .n = 1,
                       .w = {sw_compare(*op == '=' ? CC_EQ : CC_NE, left.w[0], right.w[0])}};
    unsigned custom = 0;
    if (!strcmp(op, "~=") && sw_is_array(p, left.type) && sw_is_struct(p, right.type))
        custom = p->structs[p->types[right.type].ref].array_pattern_core;
    if (!strcmp(op, "==") && sw_is_struct(p, left.type) && sw_is_array(p, right.type))
        custom = p->structs[p->types[left.type].ref].array_equality_core;
    if (custom) {
        uint16_t args[MAX_CALL_ARGS];
        if (sw_value_arg_count(left.n) + sw_value_arg_count(right.n) > MAX_CALL_ARGS)
            sw_die(line, "too many flattened comparison operands");
        unsigned count = sw_value_args(p, &left, args, line);
        count += sw_value_args(p, &right, args + count, line);
        return sw_call_flat(p, custom, args, count, SW_TYPE_BOOL, NULL, 0, line);
    }
    if (!strcmp(op, "~=")) {
        if (!sw_is_range(p, left.type)) return sw_binary(p, left, "==", right, line);
        SwVal v = left, key = right;
        int bound = p->types[v.type].ref;
        if (bound == SW_TYPE_DOUBLE || bound == SW_TYPE_FLOAT || (v.literal_range && key.type == SW_TYPE_DOUBLE)) {
            if (bound != SW_TYPE_INT) key = sw_convert(p, key, bound, line);
            SwVal lo = {.type = bound, .n = 1, .integer_literal = v.literal_range, .w = {v.w[0]}};
            SwVal hi = lo;
            hi.w[0] = v.w[1];
            SwVal lower = sw_binary(p, key, ">=", lo, line);
            SwVal upper = sw_binary(p, key, p->types[v.type].inner ? "<=" : "<", hi, line);
            return (SwVal){.type = SW_TYPE_BOOL, .n = 1, .w = {
                sw_node(OP_AND, FLAG_PURE | FLAG_BOOL, 0, lower.w[0], upper.w[0], WIRE_NONE, 0)}};
        }
        if (key.integer_literal) key = sw_convert(p, key, p->types[v.type].ref, line);
        if (v.literal_range && key.type >= 0 && (p->types[key.type].kind == SW_T_UINT8 ||
            p->types[key.type].kind == SW_T_UINT32)) {
            int byte = p->types[key.type].kind == SW_T_UINT8;
            for (int j = 0; j < 2; j++) {
                long long n;
                if (!sw_const_eval(v.w[j], &n, 0) || n < 0 || n > (byte ? UINT8_MAX : UINT32_MAX))
                    sw_die(line, "range bound overflows %s", byte ? "UInt8" : "UInt32");
            }
        } else if (key.type != p->types[v.type].ref) sw_die(line, "range element type mismatch");
        uint16_t x = key.w[0];
        uint16_t lo = sw_compare(CC_GE, x, v.w[0]);
        uint16_t hi = sw_compare(p->types[v.type].inner ? CC_LE : CC_LT, x, v.w[1]);
        v = (SwVal){.type = SW_TYPE_BOOL, .n = 1};
        v.w[0] = sw_node(OP_AND, FLAG_PURE | FLAG_BOOL, 0, lo, hi, WIRE_NONE, 0);
        return v;
    }
    if (!strcmp(op, "+") && left.type >= 0 && p->types[left.type].kind == SW_T_VALUE_ARRAY) {
        right = sw_convert(p, right, left.type, line);
        uint16_t stride = sw_const(sw_type_nvals(p, p->types[left.type].inner));
        uint16_t count = sw_node(OP_ADD, FLAG_PURE, 0, left.w[1], right.w[1], WIRE_NONE, 0);
        uint16_t words = sw_node(OP_MUL, FLAG_PURE, 0, count, stride, WIRE_NONE, 0);
        words = sw_node(OP_MUX, FLAG_PURE, 0, words, sw_const(1), count, 0);
        uint16_t base = sw_field_arena_alloc_words(p, words, line);
        uint16_t prefix = sw_node(OP_MUL, FLAG_PURE, 0, left.w[1], stride, WIRE_NONE, 0);
        uint16_t suffix = sw_node(OP_MUL, FLAG_PURE, 0, right.w[1], stride, WIRE_NONE, 0);
        sw_array_copy_dynamic(p, base, left.w[0], prefix, line);
        sw_array_copy_dynamic(p, sw_array_elem_addr(p, base, prefix, line), right.w[0], suffix, line);
        return (SwVal){.type = left.type, .n = 2, .w = {base, count}};
    }
    if (!strcmp(op, "<<") || !strcmp(op, ">>"))
        return sw_shift(p, left, right, op[0] == '<', line);
    if (!strcmp(op, "&*") || !strcmp(op, "&+") || !strcmp(op, "&-")) {
        int type = left.integer_literal ? right.type : left.type;
        if (type != SW_TYPE_INT && (type < 0 || p->types[type].kind != SW_T_UINT64))
            sw_die(line, "wrapping operation requires Int or UInt64");
        left = sw_convert(p, left, type, line);
        right = sw_convert(p, right, type, line);
        int opcode = op[1] == '*' ? OP_MUL : op[1] == '+' ? OP_ADD : OP_SUB;
        uint16_t bits = sw_node(opcode, FLAG_PURE, 0, left.w[0], right.w[0], WIRE_NONE, 0);
        return (SwVal){.type = type, .n = 1, .w = {bits}};
    }
    if (!strcmp(op, "&") || !strcmp(op, "|") || !strcmp(op, "^")) {
        int type = left.integer_literal ? right.type : left.type;
        if (type < 0) sw_die(line, "bitwise operation requires integers");
        SwTKind kind = p->types[type].kind;
        if (kind != SW_T_INT && kind != SW_T_UINT64 && kind != SW_T_INT64 &&
            kind != SW_T_INT32 && kind != SW_T_UINT16 && kind != SW_T_UINT32 && kind != SW_T_UINT8)
            sw_die(line, "bitwise operation requires integers");
        left = sw_convert(p, left, type, line);
        right = sw_convert(p, right, type, line);
        int opcode = op[0] == '&' ? OP_AND : op[0] == '|' ? OP_OR : OP_XOR;
        uint16_t bits = sw_node(opcode, FLAG_PURE, 0, left.w[0], right.w[0], WIRE_NONE, 0);
        return (SwVal){.type = type, .n = 1, .w = {bits}};
    }
    int has_opt_operand = sw_is_optional(p, left.type) ||
                          sw_is_optional(p, right.type) ||
                          left.type == -1 || right.type == -1;
    if (!has_opt_operand && left.type >= 0 && right.type >= 0 &&
        (!strcmp(op, "...") || !strcmp(op, "..<")) &&
        (left.type == SW_TYPE_STRING || p->types[left.type].kind == SW_T_SCALAR ||
         p->types[left.type].kind == SW_T_CHARACTER)) {
        int bound = left.type == SW_TYPE_STRING ? right.type : left.type;
        left = sw_convert(p, left, bound, line);
        right = sw_convert(p, right, bound, line);
        if (bound != SW_TYPE_STRING && p->types[bound].kind != SW_T_SCALAR &&
            p->types[bound].kind != SW_T_CHARACTER) sw_die(line, "invalid text range bounds");
        sw_index_check(sw_string_compare(p, left, right, "<=", line).w[0], line);
        int range = sw_type_intern(p, SW_T_TEXT_RANGE, bound, !strcmp(op, "..."));
        return (SwVal){.type = range, .n = 4, .w = {left.w[0], left.w[1], right.w[0], right.w[1]}};
    }
    if (!has_opt_operand && left.type >= 0 && right.type >= 0 &&
        (p->types[left.type].kind == SW_T_SCALAR || p->types[right.type].kind == SW_T_SCALAR)) {
        int type = sw_type_intern(p, SW_T_SCALAR, 0, 0);
        left = sw_convert(p, left, type, line);
        right = sw_convert(p, right, type, line);
        return sw_string_compare(p, left, right, op, line);
    }
    if (!has_opt_operand && left.type >= 0 && right.type >= 0 &&
        (p->types[left.type].kind == SW_T_CHARACTER || p->types[right.type].kind == SW_T_CHARACTER)) {
        int type = sw_type_intern(p, SW_T_CHARACTER, 0, 0);
        left = sw_convert(p, left, type, line);
        right = sw_convert(p, right, type, line);
        return sw_string_compare(p, left, right, op, line);
    }
    if (left.type >= 0 && left.type == right.type && p->types[left.type].kind == SW_T_DATA && !strcmp(op, "+"))
        return sw_data_concat(p, left, right, line);
    /* Both views carry a UTF-8 address and byte count. Concatenation
     * materializes its own String, comparisons borrow the original views. */
    if (!has_opt_operand && left.type >= 0 && right.type >= 0) {
        if (p->types[left.type].kind == SW_T_SUBSTRING) left.type = SW_TYPE_STRING;
        if (p->types[right.type].kind == SW_T_SUBSTRING) right.type = SW_TYPE_STRING;
    }
    if (!has_opt_operand &&
        (sw_is_string(p, left.type) || sw_is_string(p, right.type))) {
        if (!sw_is_string(p, left.type) || !sw_is_string(p, right.type))
            sw_die(line, "string operators require two String values");
        if (left.n != 2 || right.n != 2)
            sw_die(line, "malformed String value");
        if (!strcmp(op, "+"))
            return sw_string_concat(p, left, right, line);
        return sw_string_compare(p, left, right, op, line);
    }
    if (!has_opt_operand && ((left.type >= 0 && p->types[left.type].kind == SW_T_STRING_INDEX) ||
                             (right.type >= 0 && p->types[right.type].kind == SW_T_STRING_INDEX))) {
        if (left.type != right.type) sw_die(line, "String.Index requires matching operands");
        if (!strcmp(op, "..<") || !strcmp(op, "...")) {
            int type = sw_type_intern(p, SW_T_RANGE, left.type, !strcmp(op, "..."));
            sw_index_check(sw_compare(CC_LS, left.w[0], right.w[0]), line);
            return (SwVal){.type = type, .n = 2, .w = {left.w[0], right.w[0]}};
        }
        if (strcmp(op, "==") && strcmp(op, "!=") && strcmp(op, "<") && strcmp(op, ">") &&
            strcmp(op, "<=") && strcmp(op, ">=")) sw_die(line, "unsupported String.Index operation");
    }
    if (!strcmp(op, "..<") || !strcmp(op, "...")) {
        int bound = SW_TYPE_INT;
        if (left.type == SW_TYPE_DOUBLE || left.type == SW_TYPE_FLOAT ||
            right.type == SW_TYPE_DOUBLE || right.type == SW_TYPE_FLOAT) {
            bound = left.type == SW_TYPE_FLOAT || right.type == SW_TYPE_FLOAT ? SW_TYPE_FLOAT : SW_TYPE_DOUBLE;
            left = sw_convert(p, left, bound, line);
            right = sw_convert(p, right, bound, line);
            sw_index_check(sw_binary(p, left, "<=", right, line).w[0], line);
            return (SwVal){.type = sw_type_intern(p, SW_T_RANGE, bound, !strcmp(op, "...")),
                           .n = 2, .w = {left.w[0], right.w[0]}};
        }
        if ((left.type >= 0 && p->types[left.type].kind == SW_T_UINT32) ||
            (right.type >= 0 && p->types[right.type].kind == SW_T_UINT32)) {
            bound = sw_type_intern(p, SW_T_UINT32, 0, 0);
            left = sw_convert(p, left, bound, line);
            right = sw_convert(p, right, bound, line);
        }
        uint16_t lo = sw_int_wire(p, left, "range start", line);
        uint16_t hi = sw_int_wire(p, right, "range end", line);
        int type = sw_type_intern(p, SW_T_RANGE, bound,
                                  !strcmp(op, "...") ? 1 : 0);
        SwVal r;
        memset(&r, 0, sizeof(r));
        r.literal_range = bound == SW_TYPE_INT && left.integer_literal && right.integer_literal;
        r.type = type;
        r.n = 2;
        r.w[0] = lo;
        r.w[1] = hi;
        return r;
    }
    if (!strcmp(op, "===") || !strcmp(op, "!==")) {
        uint16_t lhs = sw_identity_reference(p, left, line);
        uint16_t rhs = sw_identity_reference(p, right, line);
        uint8_t cc = !strcmp(op, "===") ? CC_EQ : CC_NE;
        SwVal r = {.type = SW_TYPE_BOOL, .n = 1, .w = {sw_compare(cc, lhs, rhs)}};
        return r;
    }
    int is_eq = !strcmp(op, "==") || !strcmp(op, "!=");
    int is_order = !strcmp(op, "<") || !strcmp(op, "<=") ||
                   !strcmp(op, ">") || !strcmp(op, ">=");
    if (is_eq || is_order) {
        if (left.integer_literal && sw_is_struct(p, right.type))
            left = sw_convert(p, left, right.type, line);
        if (right.integer_literal && sw_is_struct(p, left.type))
            right = sw_convert(p, right, left.type, line);
    }
    if (is_order && left.type == right.type && sw_is_struct(p, left.type)) {
        SwStruct *sd = &p->structs[p->types[left.type].ref];
        if (sd->is_tuple && sd->nfields >= 2 && sd->nfields <= 6) {
            unsigned result = sw_new_slot(p->core);
            uint32_t done = cf_new_label(line);
            for (int i = 0; i < sd->nfields; i++) {
                SwVal a = sw_struct_field(p, left, i);
                SwVal b = sw_struct_field(p, right, i);
                if (i + 1 < sd->nfields) {
                    uint32_t next = cf_new_label(line);
                    uint16_t same = sw_binary(p, a, "==", b, line).w[0];
                    sw_node(OP_BRNZ, 0, 0, same, WIRE_NONE, WIRE_NONE, next);
                    sw_write_slot(result, sw_binary(p, a, op, b, line).w[0]);
                    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
                    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, next);
                } else sw_write_slot(result, sw_binary(p, a, op, b, line).w[0]);
            }
            sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
            return (SwVal){.type = SW_TYPE_BOOL, .n = 1, .w = {sw_read_slot(result)}};
        }
        if (!sd->less_core) sw_die(line, "ordering requires static func <");
        int reverse = !strcmp(op, ">") || !strcmp(op, "<=");
        SwVal args[] = {reverse ? right : left, reverse ? left : right};
        uint16_t flat[MAX_CALL_ARGS];
        if (2 * sw_value_arg_count(left.n) > MAX_CALL_ARGS) sw_die(line, "too many comparison arguments");
        unsigned count = sw_value_args(p, &args[0], flat, line);
        count += sw_value_args(p, &args[1], flat + count, line);
        SwVal result = sw_call_flat(p, sd->less_core, flat, count, SW_TYPE_BOOL, NULL, 0, line);
        if (op[1] == '=') result.w[0] = sw_node(OP_LNOT, FLAG_PURE | FLAG_BOOL, 0,
                                               result.w[0], WIRE_NONE, WIRE_NONE, 0);
        return result;
    }
    if (is_eq && left.type == SW_TYPE_EMPTY_DICT && right.type >= 0)
        left = sw_convert(p, left, right.type, line);
    if (is_eq && right.type == SW_TYPE_EMPTY_DICT && left.type >= 0)
        right = sw_convert(p, right, left.type, line);
    if (is_eq && left.array_literal && right.type >= 0 && p->types[right.type].kind == SW_T_SET)
        left = sw_convert(p, left, right.type, line);
    if (is_eq && right.array_literal && left.type >= 0 && p->types[left.type].kind == SW_T_SET)
        right = sw_convert(p, right, left.type, line);
    if (is_eq && left.type == SW_TYPE_EMPTY_ARRAY && right.type >= 0)
        left = sw_convert(p, left, right.type, line);
    if (is_eq && right.type == SW_TYPE_EMPTY_ARRAY && left.type >= 0)
        right = sw_convert(p, right, left.type, line);
    if (is_eq && left.type >= 0 && right.type >= 0 && p->types[left.type].kind == SW_T_VALUE_ARRAY &&
        p->types[right.type].kind == SW_T_VALUE_ARRAY) {
        int a = p->types[left.type].inner, b = p->types[right.type].inner;
        if (left.array_literal && a == SW_TYPE_STRING && p->types[b].kind == SW_T_SUBSTRING) left.type = right.type;
        if (right.array_literal && b == SW_TYPE_STRING && p->types[a].kind == SW_T_SUBSTRING) right.type = left.type;
    }
    if (is_eq && sw_is_array(p, left.type) && sw_is_array(p, right.type)) {
        uint16_t same = sw_array_equal_wire(p, left, right, line);
        if (!strcmp(op, "!="))
            same = sw_node(OP_LNOT, FLAG_PURE | FLAG_BOOL, 0, same, WIRE_NONE, WIRE_NONE, 0);
        return (SwVal){.type = SW_TYPE_BOOL, .n = 1, .w = {same}};
    }
    int has_opt = sw_is_optional(p, left.type) || sw_is_optional(p, right.type) ||
                  left.type == -1 || right.type == -1;
    if (has_opt) {
        if (!is_eq) sw_die(line, "optional values only support == and != comparison");
        SwVal r;
        memset(&r, 0, sizeof(r));
        r.type = SW_TYPE_BOOL;
        r.n = 1;
        if (left.type == -1 && right.type == -1) {
            r.w[0] = sw_const(!strcmp(op, "==") ? 1 : 0);
            return r;
        }
        if ((left.type == -1 && sw_is_optional(p, right.type)) ||
            (right.type == -1 && sw_is_optional(p, left.type))) {
            SwVal opt = left.type == -1 ? right : left;
            if (opt.n < 1) sw_die(line, "malformed optional");
            uint8_t cc = !strcmp(op, "==") ? CC_EQ : CC_NE;
            r.w[0] = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, cc, opt.w[0],
                             sw_const(0), WIRE_NONE, 0);
            return r;
        }
        if (left.type != -1 && right.type != -1 &&
            !sw_is_optional(p, left.type) && sw_is_optional(p, right.type))
            left = sw_convert(p, left, right.type, line);
        else if (left.type != -1 && right.type != -1 &&
                 sw_is_optional(p, left.type) && !sw_is_optional(p, right.type))
            right = sw_convert(p, right, left.type, line);
        if (sw_is_optional(p, left.type) && sw_is_optional(p, right.type)) {
            if (p->types[left.type].inner != p->types[right.type].inner)
                sw_die(line, "comparing optionals of different types");
            int n = sw_type_nvals(p, left.type);
            if (left.n != n || right.n != n)
                sw_die(line, "malformed optional comparison");
            uint16_t eq = sw_equal_value_wire(p, left.type, left, right, line);
            if (!strcmp(op, "==")) r.w[0] = eq;
            else r.w[0] = sw_node(OP_LNOT, FLAG_PURE | FLAG_BOOL, 0, eq,
                                  WIRE_NONE, WIRE_NONE, 0);
            return r;
        }
        sw_die(line, "invalid comparison between optional and non-optional");
    }
    if (is_eq && left.type >= 0 && left.type == right.type &&
        (sw_is_range(p, left.type) || p->types[left.type].kind == SW_T_OPAQUE_POINTER ||
         p->types[left.type].kind == SW_T_DATA || p->types[left.type].kind == SW_T_USER_INFO_KEY || p->types[left.type].kind == SW_T_ATTRIBUTE_KEY || p->types[left.type].kind == SW_T_PASTEBOARD_TYPE ||
         p->types[left.type].kind == SW_T_URL || p->types[left.type].kind == SW_T_UUID ||
         p->types[left.type].kind == SW_T_DICT || p->types[left.type].kind == SW_T_SET ||
         p->types[left.type].kind == SW_T_VALUE_ARRAY ||
         (sw_is_class(p, left.type) && p->classes[p->types[left.type].ref].equality_core) ||
         (sw_is_enum(p, left.type) && p->enums[p->types[left.type].ref].equatable) ||
         (sw_is_struct(p, left.type) && p->structs[p->types[left.type].ref].equatable))) {
        SwVal result = {.type = SW_TYPE_BOOL, .n = 1};
        uint16_t eq = sw_equal_value_wire(p, left.type, left, right, line);
        result.w[0] = !strcmp(op, "==") ? eq :
            sw_node(OP_LNOT, FLAG_PURE | FLAG_BOOL, 0, eq, WIRE_NONE, WIRE_NONE, 0);
        return result;
    }
    int is_arith = !strcmp(op, "+") || !strcmp(op, "-") || !strcmp(op, "*") ||
                   !strcmp(op, "/") || !strcmp(op, "%");
    if ((left.type >= 0 && p->types[left.type].kind == SW_T_DATE) ||
        (right.type >= 0 && p->types[right.type].kind == SW_T_DATE)) {
        if (left.type != right.type || (!is_order && !is_eq))
            sw_die(line, "expected a comparison between Dates");
        left.type = right.type = SW_TYPE_DOUBLE;
    }
    int left_time = left.type >= 0 && p->types[left.type].kind == SW_T_INSTANT;
    int right_time = right.type >= 0 && p->types[right.type].kind == SW_T_INSTANT;
    if (left_time || right_time) {
        if (left_time && right.type >= 0 && p->types[right.type].kind == SW_T_DURATION &&
            (!strcmp(op, "+") || !strcmp(op, "-"))) {
            SwVal out = {.type = left.type, .n = 1};
            out.w[0] = sw_node(*op == '+' ? OP_ADD : OP_SUB, FLAG_PURE, 0,
                               left.w[0], right.w[0], WIRE_NONE, 0);
            return out;
        }
        if (!left_time || !right_time || (!is_order && !is_eq))
            sw_die(line, "unsupported ContinuousClock.Instant operation");
    }
    if ((left.type >= 0 && p->types[left.type].kind == SW_T_DURATION) ||
        (right.type >= 0 && p->types[right.type].kind == SW_T_DURATION)) {
        if (left.type != right.type) sw_die(line, "expected two Duration values");
        if (!strcmp(op, "+") || !strcmp(op, "-")) {
            uint16_t sum = sw_node(*op == '+' ? OP_ADD : OP_SUB, FLAG_PURE, 0,
                                   left.w[0], right.w[0], WIRE_NONE, 0);
            return (SwVal){.type = left.type, .n = 1, .w = {sum}};
        }
        if (!is_order && !is_eq) sw_die(line, "unsupported Duration operation");
    }
    int single = left.type == SW_TYPE_FLOAT || right.type == SW_TYPE_FLOAT;
    int fp = single || left.type == SW_TYPE_DOUBLE || right.type == SW_TYPE_DOUBLE;
    if (fp) {
        left = sw_convert(p, left, single ? SW_TYPE_FLOAT : SW_TYPE_DOUBLE, line);
        right = sw_convert(p, right, single ? SW_TYPE_FLOAT : SW_TYPE_DOUBLE, line);
    }
    /* BinaryInteger comparisons don't narrow either operand. All supported
     * widths except UInt64 fit the sign-extended Int representation. */
    int mixed = !is_arith && left.type != right.type &&
        (left.type == SW_TYPE_INT || sw_fixed_integer(p, left.type)) &&
        (right.type == SW_TYPE_INT || sw_fixed_integer(p, right.type));
    int wide_left = mixed && p->types[left.type].kind == SW_T_UINT64;
    int wide_right = mixed && p->types[right.type].kind == SW_T_UINT64;
    int signed8 = (left.type >= 0 && p->types[left.type].kind == SW_T_C_CHAR) ||
                  (right.type >= 0 && p->types[right.type].kind == SW_T_C_CHAR);
    int signed32 = (left.type >= 0 && p->types[left.type].kind == SW_T_INT32) ||
                   (right.type >= 0 && p->types[right.type].kind == SW_T_INT32);
    int signed64 = (left.type >= 0 && p->types[left.type].kind == SW_T_INT64) ||
                   (right.type >= 0 && p->types[right.type].kind == SW_T_INT64);
    if (!mixed && (signed8 || signed32 || signed64)) {
        int type = sw_type_intern(p, signed8 ? SW_T_C_CHAR : signed32 ? SW_T_INT32 : SW_T_INT64, 0, 0);
        left = sw_convert(p, left, type, line);
        right = sw_convert(p, right, type, line);
    }
    int unsigned_type = -1;
    if (left.type >= 0 && (p->types[left.type].kind == SW_T_UINT64 || p->types[left.type].kind == SW_T_UINT8 ||
                           p->types[left.type].kind == SW_T_UINT16 || p->types[left.type].kind == SW_T_UINT32)) unsigned_type = left.type;
    if (right.type >= 0 && (p->types[right.type].kind == SW_T_UINT64 || p->types[right.type].kind == SW_T_UINT8 ||
                           p->types[right.type].kind == SW_T_UINT16 || p->types[right.type].kind == SW_T_UINT32)) unsigned_type = right.type;
    if (mixed) {
        if (!wide_left && !wide_right) unsigned_type = -1;
    } else if (unsigned_type >= 0) {
        left = sw_convert(p, left, unsigned_type, line);
        right = sw_convert(p, right, unsigned_type, line);
    }
    uint16_t lw, rw;
    if (fp) {
        lw = sw_double_bits(p, left.w[0], 1);
        rw = sw_double_bits(p, right.w[0], 1);
        if (is_arith) {
            if (*op == '%') sw_die(line, "Double does not support remainder with %%");
            int code = *op == '+' ? OP_FADD : *op == '-' ? OP_FSUB : *op == '*' ? OP_FMUL : OP_FDIV;
            if (single) {
                lw = sw_single(lw);
                rw = sw_single(rw);
            }
            int flags = FLAG_PURE | FLAG_FLOAT | (single ? FLAG_F32 : 0);
            uint16_t result = sw_node(code, flags, 0, lw, rw, WIRE_NONE, 0);
            return sw_fp_result(p, left.type, result);
        }
    } else if (is_arith) {
        lw = sw_int_wire(p, left, op, line);
        rw = sw_int_wire(p, right, op, line);
    } else {
        if (is_eq && sw_is_bool(p, left.type) != sw_is_bool(p, right.type))
            sw_die(line, "cannot compare a Bool with an Int");
        lw = sw_scalar(p, left, op, line);
        rw = sw_scalar(p, right, op, line);
        if (is_order && (sw_is_bool(p, left.type) || sw_is_bool(p, right.type)))
            sw_die(line, "ordering comparison requires Int values");
    }
    SwVal r;
    memset(&r, 0, sizeof(r));
    r.type = is_arith ? (unsigned_type >= 0 ? unsigned_type : SW_TYPE_INT) : SW_TYPE_BOOL;
    r.n = 1;
    /* AUDIT[BLACK] SWIFT-06 (source): 64-bit Int +/-/*///% unchecked (wraps & 10/0==0 on ARM64) */
    if (!strcmp(op, "+")) r.w[0] = sw_node(OP_ADD, FLAG_PURE, 0, lw, rw, WIRE_NONE, 0);
    else if (!strcmp(op, "-")) r.w[0] = sw_node(OP_SUB, FLAG_PURE, 0, lw, rw, WIRE_NONE, 0);
    else if (!strcmp(op, "*")) r.w[0] = sw_node(OP_MUL, FLAG_PURE, 0, lw, rw, WIRE_NONE, 0);
    else if (!strcmp(op, "/")) r.w[0] = sw_node(unsigned_type >= 0 ? OP_UDIV : OP_SDIV, FLAG_PURE, 0, lw, rw, WIRE_NONE, 0);
    else if (!strcmp(op, "%")) r.w[0] = sw_node(unsigned_type >= 0 ? OP_UMOD : OP_SMOD, FLAG_PURE, 0, lw, rw, WIRE_NONE, 0);
    else {
        uint8_t cc = CC_EQ;
        if (!strcmp(op, "<")) cc = CC_LT;
        else if (!strcmp(op, "<=")) cc = CC_LE;
        else if (!strcmp(op, ">")) cc = CC_GT;
        else if (!strcmp(op, ">=")) cc = CC_GE;
        else if (!strcmp(op, "==")) cc = CC_EQ;
        else if (!strcmp(op, "!=")) cc = CC_NE;
        else sw_die(line, "unsupported operator '%s'", op);
        if (unsigned_type >= 0 && is_order) {
            if (cc == CC_LT) cc = CC_LO;
            else if (cc == CC_LE) cc = CC_LS;
            else if (cc == CC_GT) cc = CC_HI;
            else cc = CC_HS;
        }
        r.w[0] = sw_node(fp ? OP_FCMP : OP_CMP, FLAG_PURE | FLAG_BOOL, cc, lw, rw, WIRE_NONE, 0);
        if (wide_left || wide_right) {
            uint16_t negative = sw_compare(CC_LT, wide_left ? rw : lw, sw_const(0));
            int ordered = wide_left ? (cc == CC_HI || cc == CC_HS) : (cc == CC_LO || cc == CC_LS);
            r.w[0] = sw_node(OP_MUX, FLAG_PURE | FLAG_BOOL, 0, sw_const(ordered || cc == CC_NE),
                             r.w[0], negative, 0);
        }
    }
    if (is_arith && signed64) r.type = left.type;
    if (is_arith && signed8) return sw_checked_integer(p, r, SW_T_C_CHAR, line);
    if (is_arith && signed32) return sw_checked_integer(p, r, SW_T_INT32, line);
    if (is_arith && unsigned_type >= 0 && p->types[unsigned_type].kind != SW_T_UINT64) {
        r.type = SW_TYPE_INT;
        return sw_checked_integer(p, r, p->types[unsigned_type].kind, line);
    }
    return r;
}



SwVal sw_short_circuit(SwiftParser *p, SwVal left, const char *op,
                              int prec, int line) {
    int is_and = !strcmp(op, "&&");
    uint16_t lw = sw_bool_wire(p, left, is_and ? "left operand of '&&'"
                                               : "left operand of '||'", line);
    uint16_t result_slot = sw_new_slot(p->core);
    sw_write_slot(result_slot, sw_const(is_and ? 0 : 1));
    uint32_t end = cf_new_label(line);
    sw_node(is_and ? OP_BRZ : OP_BRNZ, 0, 0, lw, WIRE_NONE, WIRE_NONE,
            (int32_t)end);
    SwVal right = sw_expr(p, prec + 1);
    uint16_t rw = sw_bool_wire(p, right, is_and ? "right operand of '&&'"
                                                : "right operand of '||'", line);
    uint16_t truth = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE, rw,
                             sw_const(0), WIRE_NONE, 0);
    sw_write_slot(result_slot, truth);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)end);
    SwVal out;
    memset(&out, 0, sizeof(out));
    out.type = SW_TYPE_BOOL;
    out.n = 1;
    out.w[0] = sw_read_slot(result_slot);
    return out;
}



/* A shorthand constructor in the first arm can borrow the type of a
 * bare binding in the second arm without evaluating either expression. */
static int sw_ternary_binding_type(SwiftParser *p) {
    SwLexer look = p->lex;
    if (look.t.kind != SW_SYM || strcmp(look.t.text, ".")) return SW_TYPE_INVALID;
    int depth = 0;
    for (;;) {
        sw_next(&look);
        if (look.t.kind == SW_EOF) return SW_TYPE_INVALID;
        if (look.t.kind != SW_SYM) continue;
        if (!depth && !strcmp(look.t.text, ":")) break;
        if (!strcmp(look.t.text, "(") || !strcmp(look.t.text, "[") || !strcmp(look.t.text, "{")) depth++;
        if (!strcmp(look.t.text, ")") || !strcmp(look.t.text, "]") || !strcmp(look.t.text, "}")) depth--;
        if (depth < 0 || (!depth && !strcmp(look.t.text, "?"))) return SW_TYPE_INVALID;
    }
    sw_next(&look);
    if (look.t.kind != SW_ID) return SW_TYPE_INVALID;
    SwVar *binding = sw_find_var(p, look.t.text);
    if (!binding) return SW_TYPE_INVALID;
    sw_next(&look);
    if (look.t.kind == SW_SYM && strcmp(look.t.text, "}") && strcmp(look.t.text, ")") &&
        strcmp(look.t.text, "]") && strcmp(look.t.text, ",") && strcmp(look.t.text, ";"))
        return SW_TYPE_INVALID;
    return binding->type;
}

static SwVal sw_ternary_arm(SwiftParser *p, int expected, int line) {
    if (expected < 0) return sw_expr(p, 1);
    SwVal value = sw_typed_expr(p, expected);
    int target = sw_is_optional(p, expected) ? p->types[expected].inner : expected;
    if (target >= 0 && p->types[target].kind == SW_T_SET &&
        (value.array_literal || value.type == SW_TYPE_EMPTY_ARRAY))
        return sw_convert(p, value, target, line);
    if (value.integer_literal && (sw_fixed_integer(p, target) || target == SW_TYPE_DOUBLE))
        return sw_convert(p, value, target, line);
    return value;
}

static SwVal sw_ternary(SwiftParser *p, SwVal condition, int expected, int line) {
    int block = condition.type == SW_TYPE_INVALID;
    unsigned saved = p->var_count;
    uint32_t otherwise = cf_new_label(line), end = cf_new_label(line);
    unsigned slots[SW_MAX_WIRES];
    unsigned present = sw_new_slot(p->core);
    if (block) {
        sw_condition_clauses(p, otherwise);
        sw_expect_sym(p, "{");
    } else {
        uint16_t test = sw_bool_wire(p, condition, "ternary condition", line);
        sw_node(OP_BRZ, 0, 0, test, WIRE_NONE, WIRE_NONE, otherwise);
    }
    if (!block && expected < 0) expected = sw_ternary_binding_type(p);
    SwVal yes = sw_ternary_arm(p, expected, line);
    if (expected >= 0 && (yes.type == SW_TYPE_EMPTY_ARRAY || yes.type == SW_TYPE_EMPTY_DICT))
        yes = sw_convert(p, yes, expected, line);
    int nested = 0;
    if (block) {
        sw_expect_sym(p, "}");
        sw_expect_word(p, "else");
        nested = p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "if");
        if (!nested) sw_expect_sym(p, "{");
    } else sw_expect_sym(p, ":");
    int missing = yes.type == SW_TYPE_NIL;
    int empty = yes.type == SW_TYPE_EMPTY_ARRAY || yes.type == SW_TYPE_EMPTY_DICT;
    int deferred = missing || empty;
    if (!deferred && yes.type < 0) sw_die(line, "expected a value in ternary expression");
    uint32_t fallback = deferred ? cf_new_label(line) : end;
    sw_write_slot(present, sw_const(!missing));
    for (int i = 0; i < yes.n && !deferred; i++) {
        slots[i] = sw_new_slot(p->core);
        sw_write_slot(slots[i], yes.w[i]);
    }
    if (block) {
        if (!deferred && sw_managed_type(p, yes.type)) {
            sw_retain_value(p, yes, line);
            sw_owned_result(p, yes, line);
        }
        sw_release_locals(p, saved, line);
        p->var_count = saved;
    }
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, fallback);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, otherwise);
    SwVal no = sw_ternary_arm(p, expected, line);
    if (block && !nested) sw_expect_sym(p, "}");
    /* The literal's word is already stored on the true edge. Validate
     * it against a fixed-width integer inferred from the false branch. */
    if (yes.type == SW_TYPE_INT && yes.integer_literal && sw_fixed_integer(p, no.type))
        yes = sw_convert(p, yes, no.type, line);
    int type = deferred ? no.type : yes.type;
    if (type < 0) sw_die(line, "cannot infer ternary result type");
    int optional = missing || no.type == SW_TYPE_NIL;
    int wrap_yes = !deferred && sw_is_optional(p, no.type) && p->types[no.type].inner == type;
    int promote = wrap_yes || (optional && !sw_is_optional(p, type));
    int n = sw_type_nvals(p, type);
    if (n + promote > SW_MAX_WIRES) sw_die(line, "ternary result exceeds wire limit");
    if (deferred) {
        for (int i = 0; i < n; i++) slots[i] = sw_new_slot(p->core);
    }
    if (wrap_yes) {
        sw_write_slot(present, no.w[0]);
        for (int i = 0; i < n; i++) sw_write_slot(slots[i], no.w[i + 1]);
    } else if (promote) sw_write_slot(present, sw_const(missing));
    if (!promote || missing) {
        no = sw_convert(p, no, type, line);
        for (int i = 0; i < n; i++) sw_write_slot(slots[i], no.w[i]);
    }
    if (deferred) {
        sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, end);
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, fallback);
    }
    if (empty) {
        SwVal literal = sw_convert(p, yes, type, line);
        if (literal.n != n) sw_die(line, "empty literal has the wrong ternary result shape");
        for (int i = 0; i < n; i++) sw_write_slot(slots[i], literal.w[i]);
    } else if (optional)
        for (int i = 0; i < n; i++) sw_write_slot(slots[i], sw_const(0));
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, end);
    SwVal result = {.type = type, .n = n + promote};
    if (promote) {
        result.type = sw_type_intern(p, SW_T_OPTIONAL, 0, type);
        result.w[0] = sw_read_slot(present);
    }
    for (int i = 0; i < n; i++) result.w[i + promote] = sw_read_slot(slots[i]);
    return result;
}

static SwVal sw_any_cast(SwiftParser *p, SwVal value) {
    int line = p->lex.t.line;
    int test = !strcmp(p->lex.t.text, "is");
    sw_next(&p->lex);
    int conditional = !test && sw_accept_sym(p, "?");
    int forced = !test && !conditional && sw_accept_sym(p, "!");
    if (test && value.type >= 0 && (p->types[value.type].kind == SW_T_CAUGHT_ERROR || sw_is_error(p, value.type)) &&
        p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "CancellationError")) {
        sw_next(&p->lex);
        uint16_t status = sw_error_status(p, value, line);
        return (SwVal){.type = SW_TYPE_BOOL, .n = 1, .w = {sw_compare(CC_EQ, status, sw_const(SW_CANCELLED))}};
    }
    /* A following ?? or ternary ? belongs to the expression. */
    int source = sw_is_optional(p, value.type) ? p->types[value.type].inner : value.type;
    if ((test || conditional) && sw_is_protocol(p, source) &&
        sw_delegate_protocol(p->protocols[p->types[source].ref].name)) {
        if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "any")) sw_next(&p->lex);
        int target = sw_parse_base_type(p);
        uint16_t obj = value.w[value.n - 1], tag = value.w[value.n - 2];
        if (sw_is_class(p, target) && p->classes[p->types[target].ref].nsobject) {
            SwClass *cd = &p->classes[p->types[target].ref];
            uint16_t slot = sw_glob_addr(cd->objc_class_off);
            uint16_t cls = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), slot, WIRE_NONE, WIRE_NONE, 0);
            uint16_t actual = sw_call_import(p, cf_objc_extern("object_getClass", '@', "@"), &obj, 1);
            uint16_t match = sw_node(OP_AND, FLAG_PURE | FLAG_BOOL, 0, sw_compare(CC_NE, cls, sw_const(0)),
                                     sw_compare(CC_EQ, actual, cls), WIRE_NONE, 0);
            if (test) return (SwVal){.type = SW_TYPE_BOOL, .n = 1, .w = {match}};
            return (SwVal){.type = sw_type_intern(p, SW_T_OPTIONAL, 0, target), .n = 2,
                           .w = {match, sw_node(OP_MUX, FLAG_PURE, 0, obj, sw_const(0), match, 0)}};
        }
        const char *name = sw_is_protocol(p, target) ? sw_delegate_protocol(p->protocols[p->types[target].ref].name) : NULL;
        if (!name) sw_die(line, "expected a Foundation delegate protocol or NSObject subclass");
        uint16_t proto = sw_objc_lookup(p, "objc_getProtocol", name);
        uint16_t match = sw_objc_send(p, NULL, "conformsToProtocol:", obj, &proto, 1);
        if (test) return (SwVal){.type = SW_TYPE_BOOL, .n = 1, .w = {match}};
        return (SwVal){.type = sw_type_intern(p, SW_T_OPTIONAL, 0, target), .n = 3,
                       .w = {match, sw_node(OP_MUX, FLAG_PURE, 0, tag, sw_const(0), match, 0),
                             sw_node(OP_MUX, FLAG_PURE, 0, obj, sw_const(0), match, 0)}};
    }
    if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "any")) sw_next(&p->lex);
    int type = sw_parse_base_type(p);
    if ((test || conditional || forced) && (sw_is_struct(p, source) || sw_is_enum(p, source)) &&
        (sw_is_struct(p, type) || sw_is_enum(p, type))) {
        uint16_t match = source != type ? sw_const(0) : source == value.type ? sw_const(1) : value.w[0];
        if (test) return (SwVal){.type = SW_TYPE_BOOL, .n = 1, .w = {match}};
        if (forced) {
            if (source != type) sw_die(line, "invalid forced value cast");
            sw_index_check(match, line);
            return source == value.type ? value : sw_optional_payload(p, value, line);
        }
        int opt = sw_type_intern(p, SW_T_OPTIONAL, 0, type);
        return sw_convert(p, source == type ? value : (SwVal){.type = SW_TYPE_NIL}, opt, line);
    }
    if ((test || conditional || forced) && sw_is_protocol(p, type) &&
        (sw_is_struct(p, source) || sw_is_enum(p, source))) {
        int conforms = sw_type_conforms(p, source, p->types[type].ref);
        uint16_t match = conforms ? (source == value.type ? sw_const(1) : value.w[0]) : sw_const(0);
        if (test) return (SwVal){.type = SW_TYPE_BOOL, .n = 1, .w = {match}};
        /* A successful conditional binding on a concrete value can keep
         * its original layout and ownership instead of escaping a box. */
        if (conforms && conditional && p->in_condition &&
            (!strcmp(p->lex.t.text, "{") || !strcmp(p->lex.t.text, ",") || !strcmp(p->lex.t.text, "else"))) {
            int opt = sw_type_intern(p, SW_T_OPTIONAL, 0, source);
            return sw_convert(p, value, opt, line);
        }
        if (forced) sw_index_check(match, line);
        if (source != value.type) value = sw_optional_payload(p, value, line);
        if (!conforms) {
            if (forced) sw_die(line, "invalid forced protocol cast");
            return sw_convert(p, (SwVal){.type = SW_TYPE_NIL}, sw_type_intern(p, SW_T_OPTIONAL, 0, type), line);
        }
        SwVal boxed = sw_convert(p, value, type, line);
        if (forced) return boxed;
        SwVal out = sw_convert(p, boxed, sw_type_intern(p, SW_T_OPTIONAL, 0, type), line);
        out.w[0] = match;
        return out;
    }
    int sendable = sw_is_protocol(p, source) && !strcmp(p->protocols[p->types[source].ref].name, "Sendable");
    if ((test || conditional || forced) && value.type >= 0 &&
        (sendable || sw_is_error(p, value.type) || p->types[value.type].kind == SW_T_CAUGHT_ERROR)) {
        if (!test && sw_managed_type(p, type)) sw_die(line, sendable ? "managed Sendable bindings are unsupported" : "managed error bindings are unsupported");
        uint16_t status = sendable ? value.w[value.n-1] : sw_error_status(p, value, line);
        uint32_t done = cf_new_label(line);
        int width = test ? 0 : sw_type_nvals(p, type);
        if (width >= SW_MAX_WIRES) sw_die(line, "error payload exceeds wire limit");
        unsigned slots[SW_MAX_WIRES];
        for (int j = 0; j <= width; j++) {
            slots[j] = sw_new_slot(p->core);
            sw_write_slot(slots[j], sw_const(0));
        }
        if (sendable) {
            if (sw_is_optional(p, value.type))
                sw_node(OP_BRZ, 0, 0, value.w[0], WIRE_NONE, WIRE_NONE, done);
            uint16_t match = sw_compare(CC_EQ, value.w[value.n-2], sw_const(sw_type_tag(p, type)));
            sw_node(OP_BRZ, 0, 0, match, WIRE_NONE, WIRE_NONE, done);
        } else sw_error_match(p, status, type, done);
        sw_write_slot(slots[0], sw_const(1));
        /* Class boxes carry the instance pointer directly. Value boxes and
         * error records store the payload at different byte offsets. */
        for (int j = 0; j < width; j++) {
            uint16_t word = sendable && sw_is_class(p, type) ? status :
                sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), status, WIRE_NONE, WIRE_NONE, (sendable ? 0 : 24) + j*8);
            sw_write_slot(slots[j+1], word);
        }
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
        if (forced) sw_index_check(sw_read_slot(slots[0]), line);
        int target = test ? SW_TYPE_BOOL : forced ? type : sw_type_intern(p, SW_T_OPTIONAL, 0, type);
        SwVal result = {.type = target, .n = width + !forced};
        for (int j = 0; j < result.n; j++) result.w[j] = sw_read_slot(slots[j + forced]);
        return result;
    }
    if (value.type >= 0 && p->types[value.type].kind == SW_T_URL_RESPONSE &&
        p->types[type].kind == SW_T_HTTP_RESPONSE && (test || conditional) && sw_objc_kind(SW_T_URL_RESPONSE)) {
        uint16_t cls = sw_objc_lookup(p, "objc_getClass", "NSHTTPURLResponse");
        uint16_t ok = sw_objc_send(p, NULL, "isKindOfClass:", value.w[0], &cls, 1);
        if (test) return (SwVal){.type = SW_TYPE_BOOL, .n = 1, .w = {ok}};
        return (SwVal){.type = sw_type_intern(p, SW_T_OPTIONAL, 0, type), .n = 2,
                       .w = {ok, sw_node(OP_MUX, FLAG_PURE, 0, value.w[0], sw_const(0), ok, 0)}};
    }
    if (!test && !conditional && !forced && value.type == type && type >= 0 &&
        (type == SW_TYPE_DOUBLE || type == SW_TYPE_INT || p->types[type].kind == SW_T_URL || p->types[type].kind == SW_T_NS_FONT)) return value;
    if (!test && !conditional && type == SW_TYPE_STRING && value.type >= 0 &&
        p->types[value.type].kind == SW_T_MUTABLE_STRING)
        return sw_foundation_text(p, value.w[0], line);
    if (!test && !conditional && value.type >= 0 &&
        ((value.type == SW_TYPE_STRING && p->types[type].kind == SW_T_NSSTRING) ||
         (p->types[value.type].kind == SW_T_NSSTRING && type == SW_TYPE_STRING)))
        return (SwVal){.type = type, .n = 2, .w = {value.w[0], value.w[1]}};
    if (!test && !conditional && p->types[type].kind == SW_T_ANY)
        return sw_convert(p, value, type, line);
    if (!test && !conditional && !forced)
        sw_die(line, "expected an Any type check or conditional cast");
    return sw_any_project(p, value, type, test, forced, line);
}

SwVal sw_any_project(SwiftParser *p, SwVal value, int type, int test, int forced, int line) {
    uint16_t present = WIRE_NONE;
    if (value.type >= 0 && p->types[value.type].kind == SW_T_OPTIONAL &&
        p->types[p->types[value.type].inner].kind == SW_T_ANY) {
        present = value.w[0];
        value.type = p->types[value.type].inner;
        memmove(value.w, value.w + 1, (--value.n) * sizeof(value.w[0]));
    }
    SwType dest = p->types[type];
    int dict = dest.kind == SW_T_DICT && dest.ref == SW_TYPE_STRING;
    if (value.type >= 0 && p->types[value.type].kind == SW_T_ANY &&
        (dict || dest.kind == SW_T_VALUE_ARRAY || dest.kind == SW_T_ARRAY) &&
        !sw_any_payload(p, type)) {
        int erased = dict ? sw_dict_type(p, SW_TYPE_STRING, value.type, line)
                          : sw_array_type(p, value.type, line);
        SwVal source = sw_any_project(p, value, erased, 0, 0, line);
        uint16_t ok = source.w[0];
        if (present != WIRE_NONE)
            ok = sw_node(OP_AND, FLAG_PURE | FLAG_BOOL, 0, present, ok, WIRE_NONE, 0);
        unsigned valid = sw_new_slot(p->core);
        sw_write_slot(valid, ok);
        SwVal input = {.type = erased, .n = 2, .w = {source.w[1],
            sw_node(OP_MUX, FLAG_PURE, 0, source.w[2], sw_const(0), ok, 0)}};
        SwVal out = sw_convert_collection(p, input, type, &valid, line);
        ok = sw_read_slot(valid);
        if (test) return (SwVal){.type = SW_TYPE_BOOL, .n = 1, .w = {ok}};
        if (forced) {
            sw_index_check(ok, line);
            return out;
        }
        return (SwVal){.type = sw_type_intern(p, SW_T_OPTIONAL, 0, type), .n = 3,
                       .w = {ok, out.w[0], out.w[1]}};
    }
    if (value.type < 0 || p->types[value.type].kind != SW_T_ANY ||
        !sw_any_payload(p, type))
        sw_die(line, "expected an Any type check or conditional cast");
    uint16_t match = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, value.w[0],
                             sw_const(type), WIRE_NONE, 0);
    if (present != WIRE_NONE)
        match = sw_node(OP_AND, FLAG_PURE | FLAG_BOOL, 0, present, match, WIRE_NONE, 0);
    if (test) return (SwVal){.type = SW_TYPE_BOOL, .n = 1, .w = {match}};
    if (forced) sw_index_check(match, line);
    int width = sw_type_nvals(p, type);
    int target = forced ? type : sw_type_intern(p, SW_T_OPTIONAL, 0, type);
    SwVal result = {.type = target, .n = sw_type_nvals(p, target), .w = {match}};
    if (width <= 2) {
        for (int j = 0; j < width; j++)
            result.w[j + !forced] = forced ? value.w[j+1] :
                sw_node(OP_MUX, FLAG_PURE, 0, value.w[j+1], sw_const(0), match, 0);
    } else {
        /* Only the matching type guarantees an indirect payload. */
        unsigned slots[SW_MAX_WIRES];
        uint32_t done = cf_new_label(line);
        if (!forced) {
            for (int j = 0; j < width; j++) {
                slots[j] = sw_new_slot(p->core);
                sw_write_slot(slots[j], sw_const(0));
            }
            sw_node(OP_BRZ, 0, 0, match, WIRE_NONE, WIRE_NONE, done);
        }
        for (int j = 0; j < width; j++) {
            uint16_t word = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), value.w[1], WIRE_NONE, WIRE_NONE, j*8);
            if (forced) result.w[j] = word;
            else sw_write_slot(slots[j], word);
        }
        if (!forced) {
            sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
            for (int j = 0; j < width; j++) result.w[j+1] = sw_read_slot(slots[j]);
        }
    }
    return result;
}

SwVal sw_expr(SwiftParser *p, int minprec) {
    return sw_expr_expected(p, minprec, SW_TYPE_INVALID);
}

/* The fallback is an autoclosure. Keep its calls, allocations and
 * ownership registrations entirely on the absent-value path. */
SwVal sw_coalesce(SwiftParser *p, SwVal left, int prec, int line) {
    if (!sw_is_optional(p, left.type))
        sw_die(line, "left side of nil-coalescing must be an optional");
    int inner = p->types[left.type].inner;
    unsigned slots[SW_MAX_WIRES];
    for (int j = 0; j < left.n; j++) {
        slots[j] = sw_new_slot(p->core);
        sw_write_slot(slots[j], left.w[j]);
    }
    uint32_t done = cf_new_label(line);
    sw_node(OP_BRNZ, 0, 0, left.w[0], WIRE_NONE, WIRE_NONE, done);
    SwVal right;
    int dot = p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, ".");
    if (dot && inner == SW_TYPE_INT) {
        sw_next(&p->lex);
        if (strcmp(p->lex.t.text, "min") && strcmp(p->lex.t.text, "max"))
            sw_die(line, "expected Int.min or Int.max");
        right = (SwVal){.type = SW_TYPE_INT, .n = 1,
                        .w = {sw_const(!strcmp(p->lex.t.text, "max") ? INT64_MAX : INT64_MIN)}};
        sw_next(&p->lex);
    } else if (dot && (inner == SW_TYPE_DOUBLE || inner == SW_TYPE_FLOAT))
        right = sw_float_constant(p, inner, line);
    else if (dot && p->types[inner].kind == SW_T_DATE) right = sw_date_init(p, line);
    else if (dot && (sw_is_enum(p, inner) || sw_is_struct(p, inner))) right = sw_typed_expr(p, inner);
    else if (prec && p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "[") &&
             (p->types[inner].kind == SW_T_VALUE_ARRAY || p->types[inner].kind == SW_T_DICT ||
              p->types[inner].kind == SW_T_SET) && sw_is_enum(p, p->types[inner].inner)) {
        SwLexer after = sw_after_delimiters(p->lex, "[", "]");
        if (after.t.kind == SW_SYM && (!strcmp(after.t.text, ".") || !strcmp(after.t.text, "[") ||
                                      !strcmp(after.t.text, "("))) right = sw_expr(p, prec);
        else right = sw_contextual_literal(p, inner, prec);
    } else right = prec ? sw_expr(p, prec) : sw_typed_expr(p, inner);
    /* A dictionary default must have the value type. Unlike ??, it
     * cannot promote the result to the optional lookup type. */
    int optional = prec && (right.type == left.type || (right.type == SW_TYPE_NIL && !sw_is_optional(p, inner)));
    if (sw_is_optional(p, right.type) && !optional && right.type != inner)
        sw_die(line, "nil-coalescing optionals have different payload types");
    int type = optional ? left.type : inner;
    right = sw_convert(p, right, type, line);
    int first = !optional;
    if (left.n != right.n + first) sw_die(line, "nil-coalescing operands have the wrong shape");
    for (int j = 0; j < right.n; j++) sw_write_slot(slots[first + j], right.w[j]);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
    SwVal result = {.type = type, .n = right.n};
    for (int j = 0; j < result.n; j++) result.w[j] = sw_read_slot(slots[first + j]);
    return result;
}

static SwVal sw_expr_expected(SwiftParser *p, int minprec, int expected) {
    int nest_line = p->lex.t.line;
    sw_nest_enter(p, nest_line);
    /* A leading plain try covers the full expression, including a
     * short-circuit RHS. Parenthesized subexpressions keep their own scope. */
    if (minprec == 1 && p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "try")) {
        SwLexer look = p->lex;
        sw_next(&look);
        if (p->lex.src[p->lex.pos] != '?' && p->lex.src[p->lex.pos] != '!') {
            int saved = p->try_mode;
            p->lex = look;
            p->try_mode = 3;
            SwVal value = sw_expr_expected(p, minprec, expected);
            p->try_mode = saved;
            sw_nest_leave(p);
            return value;
        }
    }
    if (minprec == 1 && p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "switch")) {
        SwVal value = sw_switch_expression(p, expected);
        sw_nest_leave(p);
        return value;
    }
    if (minprec == 1 && p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "if")) {
        sw_next(&p->lex);
        SwVal value = sw_ternary(p, (SwVal){.type = SW_TYPE_INVALID}, expected, nest_line);
        sw_nest_leave(p);
        return value;
    }
    int saved_type = p->expression_type;
    p->expression_type = expected;
    SwVal left = sw_unary(p);
    p->expression_type = saved_type;
    left = sw_expr_tail(p, left, minprec, expected, nest_line);
    sw_nest_leave(p);
    return left;
}

static SwVal sw_expr_tail(SwiftParser *p, SwVal left, int minprec, int expected, int nest_line) {
    int shifted = 0;
    for (;;) {
        if (minprec <= 5 && p->lex.t.kind == SW_ID &&
            (!strcmp(p->lex.t.text, "is") || !strcmp(p->lex.t.text, "as"))) {
            left = sw_any_cast(p, left);
            continue;
        }
        if (p->lex.t.kind != SW_SYM) break;
        /* Combine adjacent angle brackets only in expressions. Nested
         * generic type arguments still see separate closing tokens. */
        SwToken op = p->lex.t;
        if (!strcmp(op.text, "...")) {
            SwLexer look = p->lex;
            sw_next(&look);
            if (look.t.kind == SW_SYM && !strcmp(look.t.text, "]")) break;
        }
        int shift = (op.text[0] == '<' || op.text[0] == '>') && !op.text[1] &&
                    p->lex.src[p->lex.pos] == op.text[0];
        if (shift) op.text[1] = op.text[0];
        int prec = sw_precedence(op.text);
        if (prec < minprec) break;
        if (shift) {
            if (shifted) sw_die(op.line, "consecutive shifts require parentheses");
            p->lex.pos++;
        }
        shifted = shift;
        sw_next(&p->lex);
        if (!strcmp(op.text, "&&") || !strcmp(op.text, "||")) {
            left = sw_short_circuit(p, left, op.text, prec, op.line);
            continue;
        }
        int duration = left.type >= 0 && (p->types[left.type].kind == SW_T_DURATION ||
                       (p->types[left.type].kind == SW_T_INSTANT &&
                        (!strcmp(op.text, "+") || !strcmp(op.text, "-")))) &&
                       p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, ".");
        int error_code = left.type >= 0 && (p->types[left.type].kind == SW_T_URL_ERROR_CODE ||
                         p->types[left.type].kind == SW_T_COCOA_CODE) &&
                         (!strcmp(op.text, "==") || !strcmp(op.text, "!=")) &&
                         p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, ".");
        int comparison_type = left.type;
        if (sw_is_optional(p, comparison_type)) comparison_type = p->types[comparison_type].inner;
        int shorthand = (sw_is_enum(p, comparison_type) || sw_is_struct(p, comparison_type)) &&
                        (!strcmp(op.text, "==") || !strcmp(op.text, "!=")) &&
                        p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, ".");
        if (!strcmp(op.text, "??")) {
            left = sw_coalesce(p, left, prec, op.line);
            continue;
        }
        int concat = !strcmp(op.text, "+") && left.type >= 0 && p->types[left.type].kind == SW_T_VALUE_ARRAY &&
                     p->lex.t.kind == SW_SYM;
        int grouped = concat && !strcmp(p->lex.t.text, "(");
        if (grouped) {
            SwLexer tail = sw_after_delimiters(p->lex, "(", ")");
            if (tail.t.kind == SW_SYM && (!strcmp(tail.t.text, ".") || !strcmp(tail.t.text, "[")))
                grouped = 0;
        }
        SwVal right;
        if (grouped) {
            sw_next(&p->lex);
            right = sw_typed_expr(p, left.type);
            sw_expect_sym(p, ")");
        } else if (concat && !strcmp(p->lex.t.text, "[") && !sw_transformed_literal(p->lex))
            right = sw_array_literal(p, left.type);
        else if (shorthand || error_code ||
                 (comparison_type >= 0 && p->types[comparison_type].kind == SW_T_DATE &&
                  (prec == 3 || prec == 4) && p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, ".")))
            right = sw_typed_expr(p, comparison_type);
        else if (duration) right = sw_duration(p, op.line);
        else right = sw_expr(p, prec + 1);
        if (left.type == SW_TYPE_INT && left.integer_literal > 0 && expected >= 0 &&
            (!strcmp(op.text, "<<") || !strcmp(op.text, ">>")) &&
            (p->types[expected].kind == SW_T_UINT8 || p->types[expected].kind == SW_T_UINT16 ||
             p->types[expected].kind == SW_T_UINT32 || p->types[expected].kind == SW_T_UINT64))
            left = sw_convert(p, left, expected, op.line);
        left = sw_binary(p, left, op.text, right, op.line);
    }
    if (minprec == 1 && sw_accept_sym(p, "?"))
        left = sw_ternary(p, left, expected, nest_line);
    return left;
}

