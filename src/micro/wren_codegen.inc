/* MicroWren C99 code generator.  Included by micro_wren.c. */

static char *w_fmt(WArena *a, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    va_list copy;
    va_copy(copy, ap);
    int n = vsnprintf(NULL, 0, fmt, copy);
    va_end(copy);
    if (n < 0) {
        va_end(ap);
        cf_die(0, "wren: internal format failure");
    }
    char *p = (char *)w_alloc(a, (size_t)n + 1);
    vsnprintf(p, (size_t)n + 1, fmt, ap);
    va_end(ap);
    return p;
}

static const char *w_class_cname(WCodegen *g, WClass *c) {
    return w_fmt(g->arena, "cfw_%s", c->name);
}

static const char *w_method_cname(WCodegen *g, WMethod *m) {
    const char *cn = w_class_cname(g, m->owner);
    if (m->kind == WM_CTOR) return w_fmt(g->arena, "%s_new_%d", cn, m->id);
    if (m->kind == WM_GETTER) {
        if (m->is_static) return w_fmt(g->arena, "%s_sg_%d", cn, m->id);
        return w_fmt(g->arena, "%s_g_%d", cn, m->id);
    }
    if (m->is_static) return w_fmt(g->arena, "%s_sm_%d", cn, m->id);
    return w_fmt(g->arena, "%s_m_%d", cn, m->id);
}

static const char *w_field_cname(WCodegen *g, WField *f) {
    const char *n = f->name;
    if (n[0] == '_') n++;
    return w_fmt(g->arena, "cfw_f_%s", n);
}

static const char *w_local_cname(WCodegen *g, WLocal *l) {
    return w_fmt(g->arena, "cfw_v%d", l->id);
}

static const char *w_c_type(WCodegen *g, WType t) {
    switch (t.kind) {
        case WT_VOID: return "void";
        case WT_INT: return "int64_t";
        case WT_DOUBLE: return "double";
        case WT_BOOL: return "bool";
        case WT_STRING: return "const char *";
        case WT_CLASS: return w_class_cname(g, t.cls);
        default: return "void";
    }
}

static void w_indent(WCodegen *g, int n) {
    for (int i = 0; i < n; i++) mb_puts(g->out, "    ");
}

/* Emit a source-line marker consumed by the C frontend when -g is active.
 * The generated TU is compiled with CF_DEBUG->generated set, so file id 1 is
 * the original .wren source registered by cf_debug_begin(). */
static void w_emit_line(WCodegen *g, int line) {
    if (CF_DEBUG && line > 0)
        mb_printf(g->out, CF_DEBUG_MARK, 1u, (unsigned)line);
}

static void w_emit_c_string(WCodegen *g, const char *s) {
    mb_putc(g->out, '"');
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        unsigned char c = *p;
        switch (c) {
            case '"': mb_puts(g->out, "\\\""); break;
            case '\\': mb_puts(g->out, "\\\\"); break;
            case '\n': mb_puts(g->out, "\\n"); break;
            case '\r': mb_puts(g->out, "\\r"); break;
            case '\t': mb_puts(g->out, "\\t"); break;
            case '\b': mb_puts(g->out, "\\b"); break;
            case '\f': mb_puts(g->out, "\\f"); break;
            case '\v': mb_puts(g->out, "\\v"); break;
            default:
                if (c >= 32 && c < 127) {
                    mb_putc(g->out, (char)c);
                } else {
                    mb_printf(g->out, "\\%03o", (unsigned)c);
                }
        }
    }
    mb_putc(g->out, '"');
}

static const char *w_binop_c(WBinOp op) {
    switch (op) {
        case WB_ADD: return "+";
        case WB_SUB: return "-";
        case WB_MUL: return "*";
        case WB_DIV: return "/";
        case WB_MOD: return "%";
        case WB_BITAND: return "&";
        case WB_BITOR: return "|";
        case WB_BITXOR: return "^";
        case WB_SHL: return "<<";
        case WB_SHR: return ">>";
        case WB_EQ: return "==";
        case WB_NE: return "!=";
        case WB_LT: return "<";
        case WB_LE: return "<=";
        case WB_GT: return ">";
        case WB_GE: return ">=";
        case WB_AND: return "&&";
        case WB_OR: return "||";
        default: return "?";
    }
}

static void w_emit_expr(WCodegen *g, WExpr *e);

static void w_emit_self_ptr(WCodegen *g, WExpr *receiver) {
    if (!receiver || receiver->kind == WE_THIS) {
        if (g->current_method && g->current_method->kind == WM_CTOR)
            mb_puts(g->out, "&self");
        else
            mb_puts(g->out, "self");
        return;
    }
    if (receiver->kind == WE_VAR && receiver->local) {
        mb_puts(g->out, "&");
        mb_puts(g->out, w_local_cname(g, receiver->local));
        return;
    }
    cf_die(0, "wren: internal error: receiver is not an lvalue");
}

static void w_emit_call_args(WCodegen *g, WExpr *call) {
    for (int i = 0; i < call->as.call.nargs; i++) {
        if (i) mb_puts(g->out, ", ");
        w_emit_expr(g, call->as.call.args[i]);
    }
}

static void w_emit_system_io(WCodegen *g, WExpr *e) {
    bool newline = e->call_kind == WCALL_PRINT;
    if (e->as.call.nargs == 0) {
        mb_printf(g->out, "printf(\"\\n\")");
        return;
    }
    WExpr *arg = e->as.call.args[0];
    switch (arg->type.kind) {
        case WT_INT:
            mb_puts(g->out, "printf(\"%lld");
            mb_puts(g->out, newline ? "\\n" : "");
            mb_puts(g->out, "\", (long long)(");
            w_emit_expr(g, arg);
            mb_puts(g->out, "))");
            break;
        case WT_DOUBLE:
            mb_puts(g->out, "printf(\"%g");
            mb_puts(g->out, newline ? "\\n" : "");
            mb_puts(g->out, "\", (double)(");
            w_emit_expr(g, arg);
            mb_puts(g->out, "))");
            break;
        case WT_BOOL:
            mb_puts(g->out, "printf(\"%s");
            mb_puts(g->out, newline ? "\\n" : "");
            mb_puts(g->out, "\", (");
            w_emit_expr(g, arg);
            mb_puts(g->out, ") ? \"true\" : \"false\")");
            break;
        case WT_STRING:
            mb_puts(g->out, "printf(\"%s");
            mb_puts(g->out, newline ? "\\n" : "");
            mb_puts(g->out, "\", ");
            w_emit_expr(g, arg);
            mb_putc(g->out, ')');
            break;
        default:
            mb_puts(g->out, "printf(\"<value>\\n\")");
            break;
    }
}

static void w_emit_expr(WCodegen *g, WExpr *e) {
    switch (e->kind) {
        case WE_INT:
            mb_printf(g->out, "((int64_t)%lldLL)", e->as.ival);
            break;
        case WE_FLOAT: {
            char buf[64];
            snprintf(buf, sizeof(buf), "%.17g", e->as.fval);
            if (!strpbrk(buf, ".eE")) {
                size_t n = strlen(buf);
                if (n + 3 < sizeof(buf)) {
                    buf[n++] = '.';
                    buf[n++] = '0';
                    buf[n] = '\0';
                }
            }
            mb_printf(g->out, "((double)%s)", buf);
            break;
        }
        case WE_BOOL:
            mb_puts(g->out, e->as.bval ? "true" : "false");
            break;
        case WE_STRING:
            w_emit_c_string(g, e->as.sval);
            break;
        case WE_THIS:
            if (g->current_method && g->current_method->kind == WM_CTOR)
                mb_puts(g->out, "self");
            else
                mb_puts(g->out, "(*self)");
            break;
        case WE_VAR:
            if (e->local) {
                mb_puts(g->out, w_local_cname(g, e->local));
            } else if (e->method) {
                mb_puts(g->out, w_method_cname(g, e->method));
                mb_putc(g->out, '(');
                if (!e->method->is_static) w_emit_self_ptr(g, e->receiver);
                mb_putc(g->out, ')');
            } else {
                cf_die(0, "wren: internal error: unresolved variable in codegen");
            }
            break;
        case WE_FIELD:
            mb_puts(g->out, "self");
            if (g->current_method && g->current_method->kind == WM_CTOR)
                mb_puts(g->out, ".");
            else
                mb_puts(g->out, "->");
            mb_puts(g->out, w_field_cname(g, e->field));
            break;
        case WE_ASSIGN:
            mb_putc(g->out, '(');
            w_emit_expr(g, e->as.assign.target);
            mb_puts(g->out, " = ");
            w_emit_expr(g, e->as.assign.value);
            mb_putc(g->out, ')');
            break;
        case WE_COMPOUND:
            mb_putc(g->out, '(');
            w_emit_expr(g, e->as.assign.target);
            mb_printf(g->out, " %s= ", w_binop_c(e->as.assign.op));
            w_emit_expr(g, e->as.assign.value);
            mb_putc(g->out, ')');
            break;
        case WE_BINARY: {
            WBinOp op = e->as.binary.op;
            if ((op == WB_EQ || op == WB_NE) &&
                e->as.binary.left->type.kind == WT_STRING) {
                if (op == WB_NE) mb_puts(g->out, "(!");
                mb_puts(g->out, "cfw_str_eq(");
                w_emit_expr(g, e->as.binary.left);
                mb_puts(g->out, ", ");
                w_emit_expr(g, e->as.binary.right);
                mb_putc(g->out, ')');
                if (op == WB_NE) mb_putc(g->out, ')');
                break;
            }
            mb_putc(g->out, '(');
            w_emit_expr(g, e->as.binary.left);
            mb_printf(g->out, " %s ", w_binop_c(op));
            w_emit_expr(g, e->as.binary.right);
            mb_putc(g->out, ')');
            break;
        }
        case WE_UNARY:
            mb_putc(g->out, '(');
            if (e->as.unary.op == WU_NEG) mb_putc(g->out, '-');
            else if (e->as.unary.op == WU_NOT) mb_putc(g->out, '!');
            else mb_putc(g->out, '~');
            w_emit_expr(g, e->as.unary.operand);
            mb_putc(g->out, ')');
            break;
        case WE_TERNARY:
            mb_puts(g->out, "((");
            w_emit_expr(g, e->as.ternary.cond);
            mb_puts(g->out, ") ? (");
            w_emit_expr(g, e->as.ternary.then_e);
            mb_puts(g->out, ") : (");
            w_emit_expr(g, e->as.ternary.else_e);
            mb_puts(g->out, "))");
            break;
        case WE_MEMBER:
            mb_puts(g->out, w_method_cname(g, e->method));
            mb_putc(g->out, '(');
            if (!e->method->is_static) w_emit_self_ptr(g, e->receiver);
            mb_putc(g->out, ')');
            break;
        case WE_CALL:
            switch (e->call_kind) {
                case WCALL_PRINT:
                case WCALL_WRITE:
                    w_emit_system_io(g, e);
                    break;
                case WCALL_CTOR:
                    mb_printf(g->out, "%s(", w_method_cname(g, e->method));
                    w_emit_call_args(g, e);
                    mb_putc(g->out, ')');
                    break;
                case WCALL_STATIC:
                    mb_printf(g->out, "%s(", w_method_cname(g, e->method));
                    w_emit_call_args(g, e);
                    mb_putc(g->out, ')');
                    break;
                case WCALL_INSTANCE:
                    mb_printf(g->out, "%s(", w_method_cname(g, e->method));
                    w_emit_self_ptr(g, e->receiver);
                    if (e->as.call.nargs) mb_puts(g->out, ", ");
                    w_emit_call_args(g, e);
                    mb_putc(g->out, ')');
                    break;
                default:
                    cf_die(0, "wren: internal error: unresolved call in codegen");
            }
            break;
        case WE_NULL:
            cf_die(0, "wren: internal error: null reached codegen");
        case WE_SUPER:
            cf_die(0, "wren: internal error: super reached MicroWren codegen");
        case WE_LIST:
        case WE_MAP:
        case WE_INDEX:
        case WE_FN:
            cf_die(0, "wren: internal error: collection or closure syntax reached MicroWren codegen");
    }
}

static void w_emit_stmt(WCodegen *g, WStmt *st, int indent);

static void w_emit_body_contents(WCodegen *g, WStmt *body, int indent) {
    if (!body) return;
    if (body->kind == WS_BLOCK) {
        for (int i = 0; i < body->as.block.n; i++)
            w_emit_stmt(g, body->as.block.items[i], indent);
    } else {
        w_emit_stmt(g, body, indent);
    }
}

static void w_emit_stmt(WCodegen *g, WStmt *st, int indent) {
    if (st->kind != WS_CLASS && st->kind != WS_IMPORT)
        w_emit_line(g, st->line);
    switch (st->kind) {
        case WS_CLASS:
            return;
        case WS_IMPORT:
            cf_die(0, "wren: internal error: import reached MicroWren codegen");
        case WS_BLOCK:
            w_indent(g, indent);
            mb_puts(g->out, "{\n");
            w_emit_body_contents(g, st, indent + 1);
            w_indent(g, indent);
            mb_puts(g->out, "}\n");
            return;
        case WS_VAR: {
            WLocal *l = st->as.var.local;
            w_indent(g, indent);
            mb_printf(g->out, "%s %s = ", w_c_type(g, l->type), w_local_cname(g, l));
            w_emit_expr(g, st->as.var.init);
            mb_puts(g->out, ";\n");
            return;
        }
        case WS_EXPR:
            w_indent(g, indent);
            if (st->as.expr.expr->type.kind == WT_VOID) {
                w_emit_expr(g, st->as.expr.expr);
                mb_puts(g->out, ";\n");
            } else {
                mb_puts(g->out, "(void)(");
                w_emit_expr(g, st->as.expr.expr);
                mb_puts(g->out, ");\n");
            }
            return;
        case WS_IF:
            w_indent(g, indent);
            mb_puts(g->out, "if (");
            w_emit_expr(g, st->as.ifs.cond);
            mb_puts(g->out, ") {\n");
            w_emit_body_contents(g, st->as.ifs.then_s, indent + 1);
            w_indent(g, indent);
            if (st->as.ifs.else_s) {
                mb_puts(g->out, "} else {\n");
                w_emit_body_contents(g, st->as.ifs.else_s, indent + 1);
                w_indent(g, indent);
                mb_puts(g->out, "}\n");
            } else {
                mb_puts(g->out, "}\n");
            }
            return;
        case WS_WHILE:
            w_indent(g, indent);
            mb_puts(g->out, "while (");
            w_emit_expr(g, st->as.whiles.cond);
            mb_puts(g->out, ") {\n");
            w_emit_body_contents(g, st->as.whiles.body, indent + 1);
            w_indent(g, indent);
            mb_puts(g->out, "}\n");
            return;
        case WS_FOR: {
            int t0 = g->tmp_id++;
            int t1 = g->tmp_id++;
            w_indent(g, indent);
            mb_puts(g->out, "{\n");
            w_indent(g, indent + 1);
            mb_printf(g->out, "int64_t cfw_t%d = ", t0);
            w_emit_expr(g, st->as.fors.start);
            mb_puts(g->out, ";\n");
            w_indent(g, indent + 1);
            mb_printf(g->out, "int64_t cfw_t%d = ", t1);
            w_emit_expr(g, st->as.fors.end);
            mb_puts(g->out, ";\n");
            w_indent(g, indent + 1);
            mb_printf(g->out, "for (int64_t %s = cfw_t%d; %s %s cfw_t%d; %s++) {\n",
                      w_local_cname(g, st->as.fors.local), t0,
                      w_local_cname(g, st->as.fors.local),
                      st->as.fors.exclusive ? "<" : "<=", t1,
                      w_local_cname(g, st->as.fors.local));
            w_emit_body_contents(g, st->as.fors.body, indent + 2);
            w_indent(g, indent + 1);
            mb_puts(g->out, "}\n");
            w_indent(g, indent);
            mb_puts(g->out, "}\n");
            return;
        }
        case WS_BREAK:
            w_indent(g, indent);
            mb_puts(g->out, "break;\n");
            return;
        case WS_CONTINUE:
            w_indent(g, indent);
            mb_puts(g->out, "continue;\n");
            return;
        case WS_RETURN:
            w_indent(g, indent);
            if (g->current_method && g->current_method->kind == WM_CTOR) {
                mb_puts(g->out, "return self;\n");
            } else if (!st->as.ret) {
                mb_puts(g->out, "return;\n");
            } else {
                mb_puts(g->out, "return ");
                w_emit_expr(g, st->as.ret);
                mb_puts(g->out, ";\n");
            }
            return;
    }
}

static void w_emit_signature(WCodegen *g, WMethod *m, bool names) {
    mb_puts(g->out, "static ");
    if (m->kind == WM_CTOR)
        mb_puts(g->out, w_class_cname(g, m->owner));
    else
        mb_puts(g->out, w_c_type(g, m->ret));
    mb_putc(g->out, ' ');
    mb_puts(g->out, w_method_cname(g, m));
    mb_putc(g->out, '(');
    bool any = false;
    if (m->kind != WM_CTOR && !m->is_static) {
        mb_printf(g->out, "%s *self", w_class_cname(g, m->owner));
        any = true;
    }
    for (int i = 0; i < m->nparams; i++) {
        if (any) mb_puts(g->out, ", ");
        any = true;
        mb_puts(g->out, w_c_type(g, m->params[i].local->type));
        if (names) {
            mb_putc(g->out, ' ');
            mb_puts(g->out, w_local_cname(g, m->params[i].local));
        }
    }
    if (!any) mb_puts(g->out, "void");
    mb_putc(g->out, ')');
}

static void w_emit_method(WCodegen *g, WMethod *m) {
    WClass *saved_class = g->current_class;
    WMethod *saved_method = g->current_method;
    g->current_class = m->owner;
    g->current_method = m;

    w_emit_line(g, m->line);
    w_emit_signature(g, m, true);
    mb_puts(g->out, " {\n");
    if (m->kind == WM_CTOR) {
        mb_printf(g->out, "    %s self = {0};\n", w_class_cname(g, m->owner));
        mb_puts(g->out, "    (void)self;\n");
        w_emit_body_contents(g, m->body, 1);
        mb_puts(g->out, "    return self;\n");
    } else if (m->kind == WM_GETTER) {
        w_emit_line(g, m->getter_expr->line);
        mb_puts(g->out, "    return ");
        w_emit_expr(g, m->getter_expr);
        mb_puts(g->out, ";\n");
    } else {
        if (!m->is_static) mb_puts(g->out, "    (void)self;\n");
        w_emit_body_contents(g, m->body, 1);
    }
    mb_puts(g->out, "}\n\n");

    g->current_class = saved_class;
    g->current_method = saved_method;
}

static void w_emit_c(WProgram *program, WArena *arena, MicroBuf *out) {
    WCodegen g;
    memset(&g, 0, sizeof(g));
    g.arena = arena;
    g.program = program;
    g.out = out;

    mb_emit_prelude(out);
    mb_puts(out, "static bool cfw_str_eq(const char *a, const char *b) {\n");
    mb_puts(out, "    while (*a && *b) {\n");
    mb_puts(out, "        if (*a != *b) return false;\n");
    mb_puts(out, "        a++;\n");
    mb_puts(out, "        b++;\n");
    mb_puts(out, "    }\n");
    mb_puts(out, "    return *a == *b;\n");
    mb_puts(out, "}\n\n");

    /* Object layouts.  MicroWren fields are scalars, so the definitions can
     * precede every function without recursive-size or forward-reference
     * problems. */
    for (int i = 0; i < program->nclasses; i++) {
        WClass *c = program->classes[i];
        mb_printf(out, "typedef struct %s %s;\n", w_class_cname(&g, c), w_class_cname(&g, c));
    }
    mb_puts(out, "\n");
    for (int i = 0; i < program->nclasses; i++) {
        WClass *c = program->classes[i];
        mb_printf(out, "struct %s {\n", w_class_cname(&g, c));
        if (c->nfields == 0) {
            mb_puts(out, "    int cfw_dummy;\n");
        } else {
            for (int j = 0; j < c->nfields; j++) {
                WField *f = &c->fields[j];
                mb_printf(out, "    %s %s;\n", w_c_type(&g, f->type), w_field_cname(&g, f));
            }
        }
        mb_puts(out, "};\n\n");
    }

    for (int i = 0; i < program->nclasses; i++) {
        WClass *c = program->classes[i];
        for (int j = 0; j < c->nmethods; j++) {
            w_emit_signature(&g, &c->methods[j], false);
            mb_puts(out, ";\n");
        }
    }
    mb_puts(out, "\n");

    for (int i = 0; i < program->nclasses; i++) {
        WClass *c = program->classes[i];
        for (int j = 0; j < c->nmethods; j++)
            w_emit_method(&g, &c->methods[j]);
    }

    g.current_class = NULL;
    g.current_method = NULL;
    if (CF_DEBUG) mb_printf(out, CF_DEBUG_MARK, 1u, 0u);
    mb_puts(out, "int main(void) {\n");
    for (int i = 0; i < program->ntop; i++) {
        WStmt *st = program->top[i];
        if (st->kind != WS_CLASS) w_emit_stmt(&g, st, 1);
    }
    mb_puts(out, "    return 0;\n}\n");
}
