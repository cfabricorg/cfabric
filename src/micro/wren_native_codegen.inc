/* Native dynamic Wren vertical slice: boxed-value runtime + C emission.
 * Included by micro_wren_native.c after wren_native_sema.inc. */

typedef struct WrnCodegen {
    WArena *arena;
    WrnInfo *info;
    MicroBuf *out;
    WClass *current_class;
    WMethod *current_method;
    int ic_next;
    int tmp_next;
} WrnCodegen;

static char *wrng_fmt(WArena *a, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    va_list copy;
    va_copy(copy, ap);
    int n = vsnprintf(NULL, 0, fmt, copy);
    va_end(copy);
    if (n < 0) {
        va_end(ap);
        cf_die(0, "wren-native: internal format failure");
    }
    char *p = (char *)w_alloc(a, (size_t)n + 1);
    vsnprintf(p, (size_t)n + 1, fmt, ap);
    va_end(ap);
    return p;
}

static const char *wrn_class_c(WrnCodegen *g, WClass *c) {
    return wrng_fmt(g->arena, "wrn_cls_%d", c->id);
}
static const char *wrn_fn_c(WrnCodegen *g, WMethod *m) {
    return wrng_fmt(g->arena, "wrn_fn_%d", m->id);
}
static const char *wrn_local_c(WrnCodegen *g, WLocal *l) {
    return l->is_global ? wrng_fmt(g->arena, "wrn_g%d", l->id)
                        : wrng_fmt(g->arena, "wrn_v%d", l->id);
}

static void wrn_indent(WrnCodegen *g, int n) {
    for (int i = 0; i < n; i++) mb_puts(g->out, "    ");
}

static void wrn_c_string(WrnCodegen *g, const char *s) {
    mb_putc(g->out, '"');
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        unsigned char c = *p;
        switch (c) {
            case '"': mb_puts(g->out, "\\\""); break;
            case '\\': mb_puts(g->out, "\\\\"); break;
            case '\n': mb_puts(g->out, "\\n"); break;
            case '\r': mb_puts(g->out, "\\r"); break;
            case '\t': mb_puts(g->out, "\\t"); break;
            default:
                if (c >= 32 && c < 127) mb_putc(g->out, (char)c);
                else mb_printf(g->out, "\\%03o", (unsigned)c);
        }
    }
    mb_putc(g->out, '"');
}

/* A compact boxed-value runtime is emitted with the program.  It deliberately
 * keeps values as a flat struct (no NaN-tagging in the native slice yet) and
 * allocates through libc; collection is deferred until the GC milestone. */
static void wrn_emit_runtime(WrnCodegen *g) {
    MicroBuf *o = g->out;
    mb_emit_prelude(o);
    mb_puts(o, "#include <stdlib.h>\n#include <string.h>\n\n");
    mb_puts(o,
        "#define WRV_NULL 0\n"
        "#define WRV_NUM 1\n"
        "#define WRV_BOOL 2\n"
        "#define WRV_STR 3\n"
        "#define WRV_OBJ 4\n"
        "#define WRV_CLASS 5\n"
        "#define WRN_INSTANCE 0\n"
        "#define WRN_STATIC 1\n"
        "#define WRN_CTOR 2\n\n"
        "typedef struct WrnClass WrnClass;\n"
        "typedef struct WrnVal WrnVal;\n"
        "typedef struct WrnObj WrnObj;\n"
        "typedef WrnVal (*WrnFn)(WrnVal, int, WrnVal *);\n\n"
        "typedef struct WrnMethod {\n"
        "    int sym;\n"
        "    int kind;\n"
        "    WrnFn fn;\n"
        "} WrnMethod;\n\n"
        "struct WrnClass {\n"
        "    const char *name;\n"
        "    int nfields;\n"
        "    const WrnMethod *methods;\n"
        "    int nmethods;\n"
        "};\n\n"
        "struct WrnObj {\n"
        "    WrnClass *cls;\n"
        "    int nfields;\n"
        "    WrnVal *fields;\n"
        "};\n\n"
        "struct WrnVal {\n"
        "    int tag;\n"
        "    double num;\n"
        "    int boolean;\n"
        "    const char *str;\n"
        "    WrnObj *obj;\n"
        "    WrnClass *cls;\n"
        "};\n\n"
        "typedef struct WrnIC {\n"
        "    WrnClass *cls;\n"
        "    int sym;\n"
        "    const WrnMethod *method;\n"
        "} WrnIC;\n\n"
        "static void wrn_fail(const char *msg) {\n"
        "    fprintf(stderr, \"wren-native: runtime error: %s\\n\", msg);\n"
        "    exit(70);\n"
        "}\n\n"
        "static WrnVal wrn_null(void) {\n"
        "    WrnVal v; memset(&v, 0, sizeof(v)); return v;\n"
        "}\n"
        "static WrnVal wrn_num(double x) {\n"
        "    WrnVal v = wrn_null(); v.tag = WRV_NUM; v.num = x; return v;\n"
        "}\n"
        "static WrnVal wrn_bool(int b) {\n"
        "    WrnVal v = wrn_null(); v.tag = WRV_BOOL; v.boolean = b != 0; return v;\n"
        "}\n"
        "static WrnVal wrn_str(const char *s) {\n"
        "    WrnVal v = wrn_null(); v.tag = WRV_STR; v.str = s; return v;\n"
        "}\n"
        "static WrnVal wrn_obj_val(WrnObj *obj) {\n"
        "    WrnVal v = wrn_null(); v.tag = WRV_OBJ; v.obj = obj; return v;\n"
        "}\n"
        "static WrnVal wrn_class_val(WrnClass *cls) {\n"
        "    WrnVal v = wrn_null(); v.tag = WRV_CLASS; v.cls = cls; return v;\n"
        "}\n\n"
        "static WrnVal wrn_new_obj(WrnClass *cls) {\n"
        "    WrnObj *obj = (WrnObj *)malloc(sizeof(WrnObj));\n"
        "    if (!obj) wrn_fail(\"out of memory\");\n"
        "    obj->cls = cls;\n"
        "    obj->nfields = cls->nfields;\n"
        "    obj->fields = 0;\n"
        "    if (cls->nfields > 0) {\n"
        "        obj->fields = (WrnVal *)malloc(sizeof(WrnVal) * (size_t)cls->nfields);\n"
        "        if (!obj->fields) wrn_fail(\"out of memory\");\n"
        "        for (int i = 0; i < cls->nfields; i++) obj->fields[i] = wrn_null();\n"
        "    }\n"
        "    return wrn_obj_val(obj);\n"
        "}\n\n"
        "static WrnVal wrn_field_get(WrnVal self, int slot) {\n"
        "    if (self.tag != WRV_OBJ || !self.obj) wrn_fail(\"field access on a non-instance\");\n"
        "    if (slot < 0 || slot >= self.obj->nfields) wrn_fail(\"invalid field slot\");\n"
        "    return self.obj->fields[slot];\n"
        "}\n"
        "static WrnVal wrn_field_set(WrnVal self, int slot, WrnVal value) {\n"
        "    if (self.tag != WRV_OBJ || !self.obj) wrn_fail(\"field assignment on a non-instance\");\n"
        "    if (slot < 0 || slot >= self.obj->nfields) wrn_fail(\"invalid field slot\");\n"
        "    self.obj->fields[slot] = value;\n"
        "    return value;\n"
        "}\n\n"
        "static int wrn_as_bool(WrnVal v) {\n"
        "    if (v.tag != WRV_BOOL) wrn_fail(\"condition or logical operand is not a Bool\");\n"
        "    return v.boolean;\n"
        "}\n"
        "static double wrn_as_num(WrnVal v) {\n"
        "    if (v.tag != WRV_NUM) wrn_fail(\"numeric operand expected\");\n"
        "    return v.num;\n"
        "}\n"
        "static WrnVal wrn_add(WrnVal a, WrnVal b) {\n"
        "    if (a.tag == WRV_NUM && b.tag == WRV_NUM) return wrn_num(a.num + b.num);\n"
        "    if (a.tag == WRV_STR && b.tag == WRV_STR) {\n"
        "        size_t n = strlen(a.str) + strlen(b.str);\n"
        "        char *s = (char *)malloc(n + 1);\n"
        "        if (!s) wrn_fail(\"out of memory\");\n"
        "        memcpy(s, a.str, strlen(a.str));\n"
        "        memcpy(s + strlen(a.str), b.str, strlen(b.str) + 1);\n"
        "        return wrn_str(s);\n"
        "    }\n"
        "    wrn_fail(\"operator '+' expects two numbers or two strings\");\n"
        "    return wrn_null();\n"
        "}\n"
        "static WrnVal wrn_sub(WrnVal a, WrnVal b) { return wrn_num(wrn_as_num(a) - wrn_as_num(b)); }\n"
        "static WrnVal wrn_mul(WrnVal a, WrnVal b) { return wrn_num(wrn_as_num(a) * wrn_as_num(b)); }\n"
        "static WrnVal wrn_div(WrnVal a, WrnVal b) { return wrn_num(wrn_as_num(a) / wrn_as_num(b)); }\n"
        "static WrnVal wrn_mod(WrnVal a, WrnVal b) {\n"
        "    double x = wrn_as_num(a), y = wrn_as_num(b);\n"
        "    double q = x / y;\n"
        "    double r = x - (double)(long long)q * y;\n"
        "    return wrn_num(r);\n"
        "}\n"
        "static WrnVal wrn_neg(WrnVal a) { return wrn_num(-wrn_as_num(a)); }\n"
        "static WrnVal wrn_not(WrnVal a) { return wrn_bool(!wrn_as_bool(a)); }\n"
        "static WrnVal wrn_lt(WrnVal a, WrnVal b) { return wrn_bool(wrn_as_num(a) < wrn_as_num(b)); }\n"
        "static WrnVal wrn_le(WrnVal a, WrnVal b) { return wrn_bool(wrn_as_num(a) <= wrn_as_num(b)); }\n"
        "static WrnVal wrn_gt(WrnVal a, WrnVal b) { return wrn_bool(wrn_as_num(a) > wrn_as_num(b)); }\n"
        "static WrnVal wrn_ge(WrnVal a, WrnVal b) { return wrn_bool(wrn_as_num(a) >= wrn_as_num(b)); }\n"
        "static WrnVal wrn_eq(WrnVal a, WrnVal b) {\n"
        "    if (a.tag != b.tag) return wrn_bool(0);\n"
        "    switch (a.tag) {\n"
        "        case WRV_NULL: return wrn_bool(1);\n"
        "        case WRV_NUM: return wrn_bool(a.num == b.num);\n"
        "        case WRV_BOOL: return wrn_bool(a.boolean == b.boolean);\n"
        "        case WRV_STR: return wrn_bool(strcmp(a.str, b.str) == 0);\n"
        "        case WRV_OBJ: return wrn_bool(a.obj == b.obj);\n"
        "        case WRV_CLASS: return wrn_bool(a.cls == b.cls);\n"
        "    }\n"
        "    return wrn_bool(0);\n"
        "}\n"
        "static WrnVal wrn_ne(WrnVal a, WrnVal b) { return wrn_bool(!wrn_eq(a, b).boolean); }\n\n"
        "static const WrnMethod *wrn_lookup(WrnClass *cls, int sym, int recv_tag) {\n"
        "    if (!cls) return 0;\n"
        "    for (int i = 0; i < cls->nmethods; i++) {\n"
        "        const WrnMethod *m = &cls->methods[i];\n"
        "        if (m->sym != sym) continue;\n"
        "        if (recv_tag == WRV_CLASS && (m->kind == WRN_STATIC || m->kind == WRN_CTOR)) return m;\n"
        "        if (recv_tag == WRV_OBJ && m->kind == WRN_INSTANCE) return m;\n"
        "    }\n"
        "    return 0;\n"
        "}\n\n"
        "static WrnVal wrn_call_ic(WrnIC *ic, WrnVal recv, int sym, int argc, WrnVal *args) {\n"
        "    WrnClass *cls = 0;\n"
        "    if (recv.tag == WRV_OBJ && recv.obj) cls = recv.obj->cls;\n"
        "    else if (recv.tag == WRV_CLASS) cls = recv.cls;\n"
        "    else wrn_fail(\"method call on a non-object value\");\n"
        "    const WrnMethod *m = 0;\n"
        "    if (ic->cls == cls && ic->sym == sym) m = ic->method;\n"
        "    else {\n"
        "        m = wrn_lookup(cls, sym, recv.tag);\n"
        "        ic->cls = cls; ic->sym = sym; ic->method = m;\n"
        "    }\n"
        "    if (!m) wrn_fail(\"method not found in the compiled class table\");\n"
        "    return m->fn(recv, argc, args);\n"
        "}\n\n"
        "static int wrn_tostring_sym = -1;\n"
        "static void wrn_print_value(WrnVal v) {\n"
        "    if (v.tag == WRV_NULL) { fputs(\"null\", stdout); return; }\n"
        "    if (v.tag == WRV_NUM) {\n"
        "        char buf[64];\n"
        "        snprintf(buf, sizeof(buf), \"%.14g\", v.num);\n"
        "        fputs(buf, stdout); return;\n"
        "    }\n"
        "    if (v.tag == WRV_BOOL) { fputs(v.boolean ? \"true\" : \"false\", stdout); return; }\n"
        "    if (v.tag == WRV_STR) { fputs(v.str, stdout); return; }\n"
        "    if (v.tag == WRV_CLASS) { fputs(v.cls->name, stdout); return; }\n"
        "    if (v.tag == WRV_OBJ && v.obj) {\n"
        "        const WrnMethod *m = wrn_lookup(v.obj->cls, wrn_tostring_sym, WRV_OBJ);\n"
        "        if (m) {\n"
        "            WrnVal s = m->fn(v, 0, 0);\n"
        "            if (s.tag == WRV_STR) { fputs(s.str, stdout); return; }\n"
        "        }\n"
        "        printf(\"instance of %s\", v.obj->cls->name);\n"
        "        return;\n"
        "    }\n"
        "    fputs(\"<value>\", stdout);\n"
        "}\n"
        "static void wrn_print(WrnVal v, int newline) {\n"
        "    wrn_print_value(v);\n"
        "    if (newline) fputc('\\n', stdout);\n"
        "}\n"
        "static void wrn_print0(int newline) { if (newline) fputc('\\n', stdout); }\n\n");
}

static void wrn_emit_expr(WrnCodegen *g, WExpr *e);
static void wrn_emit_stmt(WrnCodegen *g, WStmt *st, int indent);

static const char *wrn_binop_fn(WBinOp op) {
    switch (op) {
        case WB_ADD: return "wrn_add";
        case WB_SUB: return "wrn_sub";
        case WB_MUL: return "wrn_mul";
        case WB_DIV: return "wrn_div";
        case WB_MOD: return "wrn_mod";
        case WB_EQ: return "wrn_eq";
        case WB_NE: return "wrn_ne";
        case WB_LT: return "wrn_lt";
        case WB_LE: return "wrn_le";
        case WB_GT: return "wrn_gt";
        case WB_GE: return "wrn_ge";
        default: return "wrn_null";
    }
}

static int wrn_next_ic(WrnCodegen *g, int line, int col) {
    int id = g->ic_next++;
    if (g->ic_next > 4096)
        w_error(line, col, "native vertical slice supports at most 4096 call sites");
    return id;
}

static void wrn_emit_call_array(WrnCodegen *g, WExpr *e) {
    mb_printf(g->out, "%d, ", e->as.call.nargs);
    if (e->as.call.nargs == 0) {
        mb_puts(g->out, "0");
        return;
    }
    mb_puts(g->out, "(WrnVal[]){");
    for (int i = 0; i < e->as.call.nargs; i++) {
        if (i) mb_puts(g->out, ", ");
        wrn_emit_expr(g, e->as.call.args[i]);
    }
    mb_puts(g->out, "}");
}

static void wrn_emit_receiver(WrnCodegen *g, WExpr *recv) {
    if (!recv) mb_puts(g->out, "self");
    else wrn_emit_expr(g, recv);
}

static void wrn_emit_value_assign(WrnCodegen *g, WExpr *target, WExpr *value,
                                  WBinOp compound_op, bool compound) {
    if (target->kind == WE_VAR) {
        const char *name = wrn_local_c(g, target->local);
        mb_putc(g->out, '(');
        mb_puts(g->out, name);
        if (compound) {
            mb_printf(g->out, " = %s(", wrn_binop_fn(compound_op));
            mb_puts(g->out, name);
            mb_puts(g->out, ", ");
            wrn_emit_expr(g, value);
            mb_puts(g->out, "))");
        } else {
            mb_puts(g->out, " = ");
            wrn_emit_expr(g, value);
            mb_putc(g->out, ')');
        }
        return;
    }
    // Field assignment.
    mb_printf(g->out, "wrn_field_set(self, %d, ", target->field->slot);
    if (compound) {
        mb_printf(g->out, "%s(wrn_field_get(self, %d), ",
                  wrn_binop_fn(compound_op), target->field->slot);
        wrn_emit_expr(g, value);
        mb_puts(g->out, ")");
    } else {
        wrn_emit_expr(g, value);
    }
    mb_putc(g->out, ')');
}

static void wrn_emit_expr(WrnCodegen *g, WExpr *e) {
    if (!e) {
        mb_puts(g->out, "wrn_null()");
        return;
    }
    switch (e->kind) {
        case WE_INT:
            mb_printf(g->out, "wrn_num((double)%lldLL)", e->as.ival);
            break;
        case WE_FLOAT: {
            char buf[64];
            snprintf(buf, sizeof(buf), "%.17g", e->as.fval);
            if (!strpbrk(buf, ".eE")) {
                size_t n = strlen(buf);
                if (n + 3 < sizeof(buf)) { buf[n++] = '.'; buf[n++] = '0'; buf[n] = '\0'; }
            }
            mb_printf(g->out, "wrn_num((double)%s)", buf);
            break;
        }
        case WE_BOOL:
            mb_printf(g->out, "wrn_bool(%d)", e->as.bval ? 1 : 0);
            break;
        case WE_STRING:
            mb_puts(g->out, "wrn_str(");
            wrn_c_string(g, e->as.sval);
            mb_putc(g->out, ')');
            break;
        case WE_NULL:
            mb_puts(g->out, "wrn_null()");
            break;
        case WE_THIS:
            mb_puts(g->out, "self");
            break;
        case WE_VAR:
            if (e->local) {
                mb_puts(g->out, wrn_local_c(g, e->local));
            } else if (e->class_ref) {
                mb_printf(g->out, "wrn_class_val(&%s)", wrn_class_c(g, e->class_ref));
            } else if (e->native_sym >= 0) {
                int ic = wrn_next_ic(g, e->line, e->col);
                mb_printf(g->out, "wrn_call_ic(&wrn_ic_pool[%d], self, %d, 0, 0)",
                          ic, e->native_sym);
            } else {
                cf_die(0, "wren-native: internal error: unresolved variable");
            }
            break;
        case WE_FIELD:
            mb_printf(g->out, "wrn_field_get(self, %d)", e->field->slot);
            break;
        case WE_ASSIGN:
            wrn_emit_value_assign(g, e->as.assign.target, e->as.assign.value,
                                  e->as.assign.op, false);
            break;
        case WE_COMPOUND:
            wrn_emit_value_assign(g, e->as.assign.target, e->as.assign.value,
                                  e->as.assign.op, true);
            break;
        case WE_BINARY: {
            WBinOp op = e->as.binary.op;
            if (op == WB_AND) {
                mb_puts(g->out, "(wrn_as_bool(");
                wrn_emit_expr(g, e->as.binary.left);
                mb_puts(g->out, ") ? wrn_bool(wrn_as_bool(");
                wrn_emit_expr(g, e->as.binary.right);
                mb_puts(g->out, ")) : wrn_bool(0))");
            } else if (op == WB_OR) {
                mb_puts(g->out, "(wrn_as_bool(");
                wrn_emit_expr(g, e->as.binary.left);
                mb_puts(g->out, ") ? wrn_bool(1) : wrn_bool(wrn_as_bool(");
                wrn_emit_expr(g, e->as.binary.right);
                mb_puts(g->out, ")))");
            } else {
                mb_printf(g->out, "%s(", wrn_binop_fn(op));
                wrn_emit_expr(g, e->as.binary.left);
                mb_puts(g->out, ", ");
                wrn_emit_expr(g, e->as.binary.right);
                mb_putc(g->out, ')');
            }
            break;
        }
        case WE_UNARY:
            if (e->as.unary.op == WU_NEG) {
                mb_puts(g->out, "wrn_neg(");
                wrn_emit_expr(g, e->as.unary.operand);
                mb_putc(g->out, ')');
            } else {
                mb_puts(g->out, "wrn_not(");
                wrn_emit_expr(g, e->as.unary.operand);
                mb_putc(g->out, ')');
            }
            break;
        case WE_TERNARY:
            mb_puts(g->out, "(wrn_as_bool(");
            wrn_emit_expr(g, e->as.ternary.cond);
            mb_puts(g->out, ") ? (");
            wrn_emit_expr(g, e->as.ternary.then_e);
            mb_puts(g->out, ") : (");
            wrn_emit_expr(g, e->as.ternary.else_e);
            mb_puts(g->out, "))");
            break;
        case WE_MEMBER: {
            int ic = wrn_next_ic(g, e->line, e->col);
            mb_printf(g->out, "wrn_call_ic(&wrn_ic_pool[%d], ", ic);
            wrn_emit_receiver(g, e->receiver);
            mb_printf(g->out, ", %d, 0, 0)", e->native_sym);
            break;
        }
        case WE_CALL:
            if (e->call_kind == WCALL_PRINT || e->call_kind == WCALL_WRITE) {
                int nl = e->call_kind == WCALL_PRINT ? 1 : 0;
                if (e->as.call.nargs == 0) {
                    mb_printf(g->out, "wrn_print0(%d)", nl);
                } else {
                    mb_printf(g->out, "wrn_print(", nl);
                    wrn_emit_expr(g, e->as.call.args[0]);
                    mb_printf(g->out, ", %d)", nl);
                }
                break;
            }
            {
                int ic = wrn_next_ic(g, e->line, e->col);
                mb_printf(g->out, "wrn_call_ic(&wrn_ic_pool[%d], ", ic);
                wrn_emit_receiver(g, e->receiver);
                mb_printf(g->out, ", %d, ", e->native_sym);
                wrn_emit_call_array(g, e);
                mb_putc(g->out, ')');
            }
            break;
    }
}

static void wrn_emit_stmt(WrnCodegen *g, WStmt *st, int indent) {
    switch (st->kind) {
        case WS_CLASS:
            return;
        case WS_BLOCK:
            wrn_indent(g, indent);
            mb_puts(g->out, "{\n");
            for (int i = 0; i < st->as.block.n; i++)
                wrn_emit_stmt(g, st->as.block.items[i], indent + 1);
            wrn_indent(g, indent);
            mb_puts(g->out, "}\n");
            return;
        case WS_VAR: {
            WLocal *l = st->as.var.local;
            wrn_indent(g, indent);
            if (l->is_global) {
                mb_printf(g->out, "%s = ", wrn_local_c(g, l));
                wrn_emit_expr(g, st->as.var.init);
                mb_puts(g->out, ";\n");
            } else {
                mb_printf(g->out, "WrnVal %s = ", wrn_local_c(g, l));
                wrn_emit_expr(g, st->as.var.init);
                mb_puts(g->out, ";\n");
            }
            return;
        }
        case WS_EXPR:
            wrn_indent(g, indent);
            wrn_emit_expr(g, st->as.expr.expr);
            mb_puts(g->out, ";\n");
            return;
        case WS_IF:
            wrn_indent(g, indent);
            mb_puts(g->out, "if (wrn_as_bool(");
            wrn_emit_expr(g, st->as.ifs.cond);
            mb_puts(g->out, ")) {\n");
            if (st->as.ifs.then_s->kind == WS_BLOCK)
                for (int i = 0; i < st->as.ifs.then_s->as.block.n; i++)
                    wrn_emit_stmt(g, st->as.ifs.then_s->as.block.items[i], indent + 1);
            else
                wrn_emit_stmt(g, st->as.ifs.then_s, indent + 1);
            wrn_indent(g, indent);
            if (st->as.ifs.else_s) {
                mb_puts(g->out, "} else {\n");
                if (st->as.ifs.else_s->kind == WS_BLOCK)
                    for (int i = 0; i < st->as.ifs.else_s->as.block.n; i++)
                        wrn_emit_stmt(g, st->as.ifs.else_s->as.block.items[i], indent + 1);
                else
                    wrn_emit_stmt(g, st->as.ifs.else_s, indent + 1);
                wrn_indent(g, indent);
            }
            mb_puts(g->out, "}\n");
            return;
        case WS_WHILE:
            wrn_indent(g, indent);
            mb_puts(g->out, "while (wrn_as_bool(");
            wrn_emit_expr(g, st->as.whiles.cond);
            mb_puts(g->out, ")) {\n");
            if (st->as.whiles.body->kind == WS_BLOCK)
                for (int i = 0; i < st->as.whiles.body->as.block.n; i++)
                    wrn_emit_stmt(g, st->as.whiles.body->as.block.items[i], indent + 1);
            else
                wrn_emit_stmt(g, st->as.whiles.body, indent + 1);
            wrn_indent(g, indent);
            mb_puts(g->out, "}\n");
            return;
        case WS_FOR: {
            int tid = g->tmp_next++;
            wrn_indent(g, indent);
            mb_puts(g->out, "{\n");
            wrn_indent(g, indent + 1);
            mb_puts(g->out, "double wrn_fs");
            mb_printf(g->out, "%d = wrn_as_num(", tid);
            wrn_emit_expr(g, st->as.fors.start);
            mb_puts(g->out, ");\n");
            wrn_indent(g, indent + 1);
            mb_puts(g->out, "double wrn_fe");
            mb_printf(g->out, "%d = wrn_as_num(", tid);
            wrn_emit_expr(g, st->as.fors.end);
            mb_puts(g->out, ");\n");
            wrn_indent(g, indent + 1);
            mb_printf(g->out, "for (double wrn_fi%d = wrn_fs%d; wrn_fi%d %s wrn_fe%d; wrn_fi%d += 1.0) {\n",
                      tid, tid, tid, st->as.fors.exclusive ? "<" : "<=", tid, tid);
            wrn_indent(g, indent + 2);
            mb_printf(g->out, "WrnVal %s = wrn_num(wrn_fi%d);\n",
                      wrn_local_c(g, st->as.fors.local), tid);
            if (st->as.fors.body->kind == WS_BLOCK)
                for (int i = 0; i < st->as.fors.body->as.block.n; i++)
                    wrn_emit_stmt(g, st->as.fors.body->as.block.items[i], indent + 2);
            else
                wrn_emit_stmt(g, st->as.fors.body, indent + 2);
            wrn_indent(g, indent + 1);
            mb_puts(g->out, "}\n");
            wrn_indent(g, indent);
            mb_puts(g->out, "}\n");
            return;
        }
        case WS_BREAK:
            wrn_indent(g, indent);
            mb_puts(g->out, "break;\n");
            return;
        case WS_CONTINUE:
            wrn_indent(g, indent);
            mb_puts(g->out, "continue;\n");
            return;
        case WS_RETURN:
            wrn_indent(g, indent);
            if (g->current_method && g->current_method->kind == WM_CTOR) {
                mb_puts(g->out, "return self;\n");
            } else if (!st->as.ret) {
                mb_puts(g->out, "return wrn_null();\n");
            } else {
                mb_puts(g->out, "return ");
                wrn_emit_expr(g, st->as.ret);
                mb_puts(g->out, ";\n");
            }
            return;
    }
}

static void wrn_emit_signature(WrnCodegen *g, WMethod *m) {
    mb_printf(g->out, "static WrnVal %s(WrnVal self, int argc, WrnVal *argv)",
              wrn_fn_c(g, m));
}

static void wrn_emit_method(WrnCodegen *g, WMethod *m) {
    WClass *saved_c = g->current_class;
    WMethod *saved_m = g->current_method;
    g->current_class = m->owner;
    g->current_method = m;

    wrn_emit_signature(g, m);
    mb_puts(g->out, " {\n");
    mb_puts(g->out, "    (void)self; (void)argc; (void)argv;\n");
    if (m->kind == WM_CTOR) {
        mb_printf(g->out, "    self = wrn_new_obj(&%s);\n", wrn_class_c(g, m->owner));
    }
    for (int i = 0; i < m->nparams; i++) {
        mb_printf(g->out, "    WrnVal %s = (argc > %d) ? argv[%d] : wrn_null();\n",
                  wrn_local_c(g, m->params[i].local), i, i);
    }
    if (m->kind == WM_GETTER) {
        mb_puts(g->out, "    return ");
        wrn_emit_expr(g, m->getter_expr);
        mb_puts(g->out, ";\n");
    } else {
        wrn_emit_stmt(g, m->body, 1);
        if (m->kind == WM_CTOR) mb_puts(g->out, "    return self;\n");
        else mb_puts(g->out, "    return wrn_null();\n");
    }
    mb_puts(g->out, "}\n\n");
    g->current_class = saved_c;
    g->current_method = saved_m;
}

static const char *wrn_kind_c(WMethod *m) {
    if (m->kind == WM_CTOR) return "WRN_CTOR";
    return m->is_static ? "WRN_STATIC" : "WRN_INSTANCE";
}

static void wren_native_emit(WProgram *program, WrnInfo *info, WArena *arena,
                              MicroBuf *out) {
    WrnCodegen g;
    memset(&g, 0, sizeof(g));
    g.arena = arena;
    g.info = info;
    g.out = out;

    wrn_emit_runtime(&g);

    // Method prototypes.
    for (int i = 0; i < program->nclasses; i++) {
        WClass *c = program->classes[i];
        for (int j = 0; j < c->nmethods; j++) {
            wrn_emit_signature(&g, &c->methods[j]);
            mb_puts(out, ";\n");
        }
    }
    mb_puts(out, "\n");

    // Per-class method tables and descriptors.
    for (int i = 0; i < program->nclasses; i++) {
        WClass *c = program->classes[i];
        if (c->nmethods > 0) {
            mb_printf(out, "static const WrnMethod wrn_methods_%d[] = {\n", c->id);
            for (int j = 0; j < c->nmethods; j++) {
                WMethod *m = &c->methods[j];
                mb_printf(out, "    {%d, %s, %s},\n", m->native_sym,
                          wrn_kind_c(m), wrn_fn_c(&g, m));
            }
            mb_puts(out, "};\n");
        }
        mb_printf(out, "static WrnClass %s = {", wrn_class_c(&g, c));
        wrn_c_string(&g, c->name);
        mb_printf(out, ", %d, ", c->nfields);
        if (c->nmethods > 0) mb_printf(out, "wrn_methods_%d, %d", c->id, c->nmethods);
        else mb_puts(out, "0, 0");
        mb_puts(out, "};\n");
    }
    mb_puts(out, "\n");

    // Module globals and monomorphic call-site cache slots.
    for (int i = 0; i < info->nglobals; i++) {
        mb_printf(out, "static WrnVal %s;\n", wrn_local_c(&g, info->globals[i]));
    }
    mb_puts(out, "#define WRN_MAX_IC 4096\n");
    mb_puts(out, "static WrnIC wrn_ic_pool[WRN_MAX_IC];\n\n");

    // Compiled methods.
    for (int i = 0; i < program->nclasses; i++) {
        WClass *c = program->classes[i];
        for (int j = 0; j < c->nmethods; j++)
            wrn_emit_method(&g, &c->methods[j]);
    }

    mb_puts(out, "int main(void) {\n");
    mb_printf(out, "    wrn_tostring_sym = %d;\n", info->tostring_sym);
    g.current_class = NULL;
    g.current_method = NULL;
    for (int i = 0; i < program->ntop; i++) {
        WStmt *st = program->top[i];
        if (st->kind != WS_CLASS) wrn_emit_stmt(&g, st, 1);
    }
    mb_puts(out, "    return 0;\n}\n");
}
