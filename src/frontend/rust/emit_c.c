#include "internal.h"
#include "cfabric_ir.h"
#include <stdio.h>
#include <string.h>

typedef struct {
    const char *name;
    size_t len;
    char c_name[128];
    RsTypeKind type;
    int struct_id;
    bool is_ref;
    bool is_scalar_slice;
    char drop_flag[32];
} RsLocal;

typedef struct {
    const RsModule *mod;
    MicroBuf *out;
    RsLocal locals[256];
    size_t local_count;
    size_t shadow_seq;
    bool is_main;
    RsTypeKind cur_ret;
    int cur_ret_sid;
    const char *match_subj_tmp;
} RsEmitCtx;

static const RsLocal *find_local(const RsEmitCtx *ctx, const char *name, size_t len) {
    for (size_t i = ctx->local_count; i > 0; i--) {
        const RsLocal *l = &ctx->locals[i - 1];
        if (l->len == len && memcmp(l->name, name, len) == 0) return l;
    }
    return NULL;
}

static const RsLocal *push_local_ref(RsEmitCtx *ctx, const char *name, size_t len,
                                     RsTypeKind type, bool is_ref) {
    if (ctx->local_count >= 256) return NULL;
    bool shadowed = (find_local(ctx, name, len) != NULL);
    RsLocal *l = &ctx->locals[ctx->local_count++];
    l->name = name;
    l->len = len;
    l->type = type;
    l->is_ref = is_ref;
    l->is_scalar_slice = false;
    if (shadowed) {
        snprintf(l->c_name, sizeof(l->c_name), "_rs_%.*s_%zu",
                 (int)(len < 48 ? len : 48), name, ++ctx->shadow_seq);
    } else {
        snprintf(l->c_name, sizeof(l->c_name), "%.*s",
                 (int)(len < 79 ? len : 79), name);
    }
    return l;
}

static const RsLocal *push_local(RsEmitCtx *ctx, const char *name, size_t len, RsTypeKind type) {
    return push_local_ref(ctx, name, len, type, false);
}

static RsTypeKind lookup_local(const RsEmitCtx *ctx, const char *name, size_t len) {
    const RsLocal *l = find_local(ctx, name, len);
    return l ? l->type : RS_TY_I64;
}

static void emit_var_name(const RsEmitCtx *ctx, const char *name, size_t len) {
    const RsLocal *l = find_local(ctx, name, len);
    if (l) mb_puts(ctx->out, l->c_name);
    else mb_putn(ctx->out, name, len);
}

static RsTypeKind lookup_fn_ret(const RsModule *mod, const char *name, size_t len) {
    for (size_t i = 0; i < mod->fn_count; i++) {
        const RsFn *fn = &mod->fns[i];
        if (fn->name_len == len && memcmp(fn->name, name, len) == 0) {
            return fn->ret_type;
        }
    }
    return RS_TY_I64;
}

static RsTypeKind infer_expr_type(const RsEmitCtx *ctx, const RsExpr *e) {
    if (!e) return RS_TY_VOID;
    if (e->type != RS_TY_INFER) return e->type;
    switch (e->kind) {
    case RS_EXPR_INT: return e->u.int_lit.suffix ? e->u.int_lit.suffix : RS_TY_I64;
    case RS_EXPR_FLOAT: return e->u.float_lit.suffix ? e->u.float_lit.suffix : RS_TY_F64;
    case RS_EXPR_BOOL: return RS_TY_BOOL;
    case RS_EXPR_VAR: return lookup_local(ctx, e->u.var.name, e->u.var.len);
    case RS_EXPR_CAST: return e->u.cast.target;
    case RS_EXPR_CALL: return lookup_fn_ret(ctx->mod, e->u.call.name, e->u.call.name_len);
    case RS_EXPR_PRINTLN: return RS_TY_VOID;
    case RS_EXPR_UNARY:
        return e->u.unary.op == RS_UN_NOT ? RS_TY_BOOL : infer_expr_type(ctx, e->u.unary.operand);
    case RS_EXPR_BINARY:
        switch (e->u.binary.op) {
        case RS_BIN_EQ: case RS_BIN_NEQ: case RS_BIN_LT: case RS_BIN_LE:
        case RS_BIN_GT: case RS_BIN_GE: case RS_BIN_AND: case RS_BIN_OR:
            return RS_TY_BOOL;
        default:
            return infer_expr_type(ctx, e->u.binary.lhs);
        }
    case RS_EXPR_IF:
        if (e->u.if_expr.then_blk.tail) return infer_expr_type(ctx, e->u.if_expr.then_blk.tail);
        return RS_TY_VOID;
    default:
        return RS_TY_I64;
    }
}

static bool is_unsigned_type(RsTypeKind t) {
    return t == RS_TY_U8 || t == RS_TY_U16 || t == RS_TY_U32 ||
           t == RS_TY_U64 || t == RS_TY_USIZE;
}

static bool is_float_type(RsTypeKind t) {
    return t == RS_TY_F32 || t == RS_TY_F64;
}

static void emit_indent(MicroBuf *out, int depth) {
    for (int i = 0; i < depth; i++) mb_puts(out, "    ");
}

static const char *bin_op_c(RsBinaryOp op) {
    switch (op) {
    case RS_BIN_ADD: return "+"; case RS_BIN_SUB: return "-";
    case RS_BIN_MUL: return "*"; case RS_BIN_DIV: return "/";
    case RS_BIN_MOD: return "%"; case RS_BIN_BITAND: return "&";
    case RS_BIN_BITOR: return "|"; case RS_BIN_BITXOR: return "^";
    case RS_BIN_SHL: return "<<"; case RS_BIN_SHR: return ">>";
    case RS_BIN_EQ: return "=="; case RS_BIN_NEQ: return "!=";
    case RS_BIN_LT: return "<"; case RS_BIN_LE: return "<=";
    case RS_BIN_GT: return ">"; case RS_BIN_GE: return ">=";
    case RS_BIN_AND: return "&&"; case RS_BIN_OR: return "||";
    }
    return "+";
}

static const char *assign_op_c(RsAssignOp op) {
    switch (op) {
    case RS_ASSIGN_EQ: return "=";
    case RS_ASSIGN_ADD: return "+=";
    case RS_ASSIGN_SUB: return "-=";
    case RS_ASSIGN_MUL: return "*=";
    case RS_ASSIGN_DIV: return "/=";
    case RS_ASSIGN_MOD: return "%=";
    case RS_ASSIGN_BITAND: return "&=";
    case RS_ASSIGN_BITOR: return "|=";
    case RS_ASSIGN_BITXOR: return "^=";
    case RS_ASSIGN_SHL: return "<<=";
    case RS_ASSIGN_SHR: return ">>=";
    }
    return "=";
}

static void emit_type_c(const RsModule *mod, MicroBuf *out, RsTypeKind kind, int struct_id) {
    if (kind == RS_TY_STRUCT && struct_id >= 0 && (size_t)struct_id < mod->struct_count) {
        const RsStructDef *sd = &mod->structs[struct_id];
        mb_putn(out, sd->name, sd->name_len);
    } else if (kind == RS_TY_ENUM && struct_id >= 0 && (size_t)struct_id < mod->enum_count) {
        const RsEnumDef *ed = &mod->enums[struct_id];
        mb_putn(out, ed->name, ed->name_len);
    } else if (kind == RS_TY_TUPLE && struct_id >= 0 && (size_t)struct_id < mod->tuple_count) {
        mb_printf(out, "RsTup%d", struct_id);
    } else if (kind == RS_TY_SLICE && struct_id >= 0 && (size_t)struct_id < mod->slice_count) {
        mb_printf(out, "RsSlice%d", struct_id);
    } else if (kind == RS_TY_PTR && struct_id >= 0 && (size_t)struct_id < mod->ptr_count) {
        const RsPtrDef *pd = &mod->ptrs[struct_id];
        if (!pd->is_mut) mb_puts(out, "const ");
        emit_type_c(mod, out, pd->elem_type, pd->elem_struct_id);
        mb_puts(out, " *");
    } else {
        mb_puts(out, rs_type_to_c(kind));
    }
}

static const RsExpr *find_byte_arr_lit(const char *name, size_t len);
static void emit_expr(RsEmitCtx *ctx, const RsExpr *e);

static void emit_slice_ptr(RsEmitCtx *ctx, const RsExpr *e) {
    if (e->kind == RS_EXPR_VAR) {
        const RsLocal *l = find_local(ctx, e->u.var.name, e->u.var.len);
        if (l && l->is_scalar_slice) { mb_printf(ctx->out, "%s_p", l->c_name); return; }
    }
    emit_expr(ctx, e);
    mb_puts(ctx->out, ".ptr");
}

static void emit_slice_len(RsEmitCtx *ctx, const RsExpr *e) {
    if (e->kind == RS_EXPR_VAR) {
        const RsLocal *l = find_local(ctx, e->u.var.name, e->u.var.len);
        if (l && l->is_scalar_slice) { mb_printf(ctx->out, "%s_l", l->c_name); return; }
    }
    emit_expr(ctx, e);
    mb_puts(ctx->out, ".len");
}

static void emit_println(RsEmitCtx *ctx, const RsExpr *e) {
    MicroBuf *out = ctx->out;
    if (e->u.println.args.count == 0) {
        mb_printf(out, "printf(\"%.*s%s\")", (int)e->u.println.fmt_len, e->u.println.fmt,
                  e->u.println.no_newline ? "" : "\\n");
        return;
    }
    /* Translate "{}" placeholders into typed printf specifiers. */
    mb_puts(out, "printf(\"");
    size_t arg_idx = 0;
    const char *fmt = e->u.println.fmt;
    size_t flen = e->u.println.fmt_len;
    for (size_t i = 0; i < flen; i++) {
        if (i + 1 < flen && fmt[i] == '{' && fmt[i + 1] == '}' &&
            arg_idx < e->u.println.args.count) {
            RsTypeKind aty = infer_expr_type(ctx, e->u.println.args.items[arg_idx]);
            if (is_float_type(aty)) mb_puts(out, "%g");
            else if (is_unsigned_type(aty)) mb_puts(out, "%llu");
            else mb_puts(out, "%lld");
            arg_idx++;
            i++;
        } else {
            mb_putc(out, fmt[i]);
        }
    }
    mb_puts(out, e->u.println.no_newline ? "\"" : "\\n\"");
    for (size_t i = 0; i < e->u.println.args.count; i++) {
        const RsExpr *arg = e->u.println.args.items[i];
        RsTypeKind aty = infer_expr_type(ctx, arg);
        mb_puts(out, ", ");
        if (is_float_type(aty)) mb_puts(out, "(double)(");
        else if (is_unsigned_type(aty)) mb_puts(out, "(unsigned long long)(");
        else mb_puts(out, "(long long)(");
        emit_expr(ctx, arg);
        mb_putc(out, ')');
    }
    mb_putc(out, ')');
}

static void emit_expr(RsEmitCtx *ctx, const RsExpr *e) {
    MicroBuf *out = ctx->out;
    if (!e) return;
    switch (e->kind) {
    case RS_EXPR_INT:
        if (e->u.int_lit.suffix == RS_TY_U64 || e->u.int_lit.suffix == RS_TY_USIZE)
            mb_printf(out, "%lluULL", (unsigned long long)e->u.int_lit.val);
        else if (e->u.int_lit.val > (uint64_t)INT64_MAX)
            mb_printf(out, "%lluULL", (unsigned long long)e->u.int_lit.val);
        else if (e->u.int_lit.suffix == RS_TY_INFER && e->u.int_lit.val <= (uint64_t)INT32_MAX)
            mb_printf(out, "%d", (int)e->u.int_lit.val);
        else
            mb_printf(out, "%lldLL", (long long)e->u.int_lit.val);
        break;
    case RS_EXPR_FLOAT:
        mb_printf(out, "%g", e->u.float_lit.val);
        if (e->u.float_lit.suffix == RS_TY_F32) mb_putc(out, 'f');
        break;
    case RS_EXPR_BOOL:
        mb_puts(out, e->u.bool_val ? "1" : "0");
        break;
    case RS_EXPR_STR:
        mb_printf(out, "\"%.*s\"", (int)e->u.str_lit.len, e->u.str_lit.ptr);
        break;
    case RS_EXPR_VAR:
        emit_var_name(ctx, e->u.var.name, e->u.var.len);
        break;
    case RS_EXPR_UNARY: {
        RsTypeKind ut = infer_expr_type(ctx, e->u.unary.operand);
        if (ut == RS_TY_U128 || ut == RS_TY_I128) {
            if (e->u.unary.op == RS_UN_NEG) {
                mb_puts(out, "rs_u128_sub(rs_u128_from_u64(0), ");
                emit_expr(ctx, e->u.unary.operand);
                mb_putc(out, ')');
                break;
            }
            if (e->u.unary.op == RS_UN_BITNOT || e->u.unary.op == RS_UN_NOT) {
                mb_puts(out, "rs_u128_xor(");
                emit_expr(ctx, e->u.unary.operand);
                mb_puts(out, ", rs_i128_from_i64(-1))");
                break;
            }
        }
        if (e->u.unary.op == RS_UN_DEREF) mb_puts(out, "(*");
        else if (e->u.unary.op == RS_UN_NEG) mb_puts(out, "(-");
        else if (e->u.unary.op == RS_UN_BITNOT) mb_puts(out, "(~");
        else if (ut == RS_TY_BOOL) mb_puts(out, "(!");
        else mb_puts(out, "(~");
        emit_expr(ctx, e->u.unary.operand);
        mb_putc(out, ')');
        break;
    }
    case RS_EXPR_BINARY: {
        RsTypeKind lt = infer_expr_type(ctx, e->u.binary.lhs);
        if (lt == RS_TY_U128 || lt == RS_TY_I128) {
            const char *fn = NULL;
            switch (e->u.binary.op) {
            case RS_BIN_ADD:    fn = "rs_u128_add"; break;
            case RS_BIN_SUB:    fn = "rs_u128_sub"; break;
            case RS_BIN_MUL:    fn = "rs_u128_mul"; break;
            case RS_BIN_DIV:    fn = (lt == RS_TY_I128) ? "rs_i128_div" : "rs_u128_div"; break;
            case RS_BIN_MOD:    fn = (lt == RS_TY_I128) ? "rs_i128_mod" : "rs_u128_mod"; break;
            case RS_BIN_BITAND: fn = "rs_u128_and"; break;
            case RS_BIN_BITOR:  fn = "rs_u128_or";  break;
            case RS_BIN_BITXOR: fn = "rs_u128_xor"; break;
            case RS_BIN_SHL:    fn = "rs_u128_shl"; break;
            case RS_BIN_SHR:    fn = "rs_u128_shr"; break;
            case RS_BIN_EQ:     fn = "rs_u128_eq";  break;
            case RS_BIN_NEQ:    fn = "rs_u128_ne";  break;
            case RS_BIN_LT:     fn = "rs_u128_lt";  break;
            case RS_BIN_LE:     fn = "rs_u128_le";  break;
            case RS_BIN_GT:     fn = "rs_u128_gt";  break;
            case RS_BIN_GE:     fn = "rs_u128_ge";  break;
            default: break;
            }
            if (fn) {
                mb_printf(out, "%s(", fn);
                emit_expr(ctx, e->u.binary.lhs);
                mb_puts(out, ", ");
                if (e->u.binary.op == RS_BIN_SHL || e->u.binary.op == RS_BIN_SHR) {
                    mb_puts(out, "(unsigned int)(");
                    emit_expr(ctx, e->u.binary.rhs);
                    mb_puts(out, "))");
                } else {
                    emit_expr(ctx, e->u.binary.rhs);
                    mb_putc(out, ')');
                }
                break;
            }
        }
        mb_putc(out, '(');
        emit_expr(ctx, e->u.binary.lhs);
        mb_printf(out, " %s ", bin_op_c(e->u.binary.op));
        emit_expr(ctx, e->u.binary.rhs);
        mb_putc(out, ')');
        break;
    }
    case RS_EXPR_CAST: {
        RsTypeKind st = infer_expr_type(ctx, e->u.cast.expr);
        if (e->u.cast.target == RS_TY_U128 || e->u.cast.target == RS_TY_I128) {
            if (st == RS_TY_U128 || st == RS_TY_I128) {
                emit_expr(ctx, e->u.cast.expr);
            } else if (e->u.cast.target == RS_TY_I128 &&
                       (st == RS_TY_I8 || st == RS_TY_I16 || st == RS_TY_I32 || st == RS_TY_I64 || st == RS_TY_ISIZE)) {
                mb_puts(out, "rs_i128_from_i64((int64_t)(");
                emit_expr(ctx, e->u.cast.expr);
                mb_puts(out, "))");
            } else {
                mb_puts(out, "rs_u128_from_u64((uint64_t)(");
                emit_expr(ctx, e->u.cast.expr);
                mb_puts(out, "))");
            }
            break;
        }
        if (st == RS_TY_U128 || st == RS_TY_I128) {
            mb_puts(out, "((");
            emit_type_c(ctx->mod, out, e->u.cast.target, e->u.cast.target_struct_id);
            mb_puts(out, ")(");
            emit_expr(ctx, e->u.cast.expr);
            mb_puts(out, ".lo))");
            break;
        }
        mb_puts(out, "((");
        emit_type_c(ctx->mod, out, e->u.cast.target, e->u.cast.target_struct_id);
        mb_puts(out, ")(");
        emit_expr(ctx, e->u.cast.expr);
        mb_puts(out, "))");
        break;
    }
    case RS_EXPR_SIZEOF:
        mb_puts(out, "((size_t)sizeof(");
        if (e->elem_type == RS_TY_ARRAY) {
            emit_type_c(ctx->mod, out, RS_TY_I64, -1); /* fallback */
        } else {
            emit_type_c(ctx->mod, out, e->elem_type, e->struct_id);
        }
        mb_puts(out, "))");
        break;
    case RS_EXPR_CALL:
        mb_putn(out, e->u.call.name, e->u.call.name_len);
        mb_putc(out, '(');
        for (size_t i = 0; i < e->u.call.args.count; i++) {
            if (i) mb_puts(out, ", ");
            emit_expr(ctx, e->u.call.args.items[i]);
        }
        mb_putc(out, ')');
        break;
    case RS_EXPR_PRINTLN:
        emit_println(ctx, e);
        break;
    case RS_EXPR_IF:
        if (e->u.if_expr.then_blk.count == 0 && e->u.if_expr.else_blk.count == 0 &&
            e->u.if_expr.has_else && e->u.if_expr.then_blk.tail && e->u.if_expr.else_blk.tail) {
            mb_putc(out, '(');
            emit_expr(ctx, e->u.if_expr.cond);
            mb_puts(out, " ? ");
            emit_expr(ctx, e->u.if_expr.then_blk.tail);
            mb_puts(out, " : ");
            emit_expr(ctx, e->u.if_expr.else_blk.tail);
            mb_putc(out, ')');
        } else {
            mb_puts(out, "0");
        }
        break;
    case RS_EXPR_STRUCT_LIT:
        mb_puts(out, "((");
        mb_putn(out, e->u.struct_lit.name, e->u.struct_lit.name_len);
        mb_puts(out, "){ ");
        for (size_t i = 0; i < e->u.struct_lit.field_count; i++) {
            if (i) mb_puts(out, ", ");
            mb_putc(out, '.');
            mb_putn(out, e->u.struct_lit.fields[i].name, e->u.struct_lit.fields[i].name_len);
            mb_puts(out, " = ");
            emit_expr(ctx, e->u.struct_lit.fields[i].value);
        }
        mb_puts(out, " })");
        break;
    case RS_EXPR_FIELD:
        emit_expr(ctx, e->u.field.base);
        if (e->u.field.base->kind == RS_EXPR_VAR) {
            const RsLocal *l = find_local(ctx, e->u.field.base->u.var.name, e->u.field.base->u.var.len);
            mb_puts(out, (l && l->is_ref) ? "->" : ".");
        } else {
            mb_putc(out, '.');
        }
        mb_putn(out, e->u.field.name, e->u.field.name_len);
        break;
    case RS_EXPR_ARRAY_LIT:
        mb_puts(out, "{ ");
        for (size_t i = 0; i < e->u.array_lit.elems.count; i++) {
            if (i) mb_puts(out, ", ");
            emit_expr(ctx, e->u.array_lit.elems.items[i]);
        }
        mb_puts(out, " }");
        break;
    case RS_EXPR_ARRAY_REPEAT:
        mb_puts(out, "{ ");
        for (size_t i = 0; i < e->u.array_repeat.count; i++) {
            if (i) mb_puts(out, ", ");
            emit_expr(ctx, e->u.array_repeat.val);
        }
        mb_puts(out, " }");
        break;
    case RS_EXPR_INDEX:
        if (e->u.index.is_range) {
            mb_printf(out, "((RsSlice%d){ .ptr = (", e->struct_id);
            if (e->u.index.base->type == RS_TY_SLICE) {
                emit_slice_ptr(ctx, e->u.index.base);
                mb_puts(out, " + (");
            } else {
                emit_expr(ctx, e->u.index.base);
                mb_puts(out, " + (");
            }
            if (e->u.index.index) emit_expr(ctx, e->u.index.index); else mb_putc(out, '0');
            mb_puts(out, ")), .len = (size_t)((");
            if (e->u.index.hi) {
                emit_expr(ctx, e->u.index.hi);
            } else if (e->u.index.base->type == RS_TY_SLICE) {
                emit_slice_len(ctx, e->u.index.base);
            } else {
                mb_printf(out, "%zu", e->u.index.base->array_len);
            }
            mb_puts(out, ") - (");
            if (e->u.index.index) emit_expr(ctx, e->u.index.index); else mb_putc(out, '0');
            mb_puts(out, ")) })");
        } else if (e->u.index.base->type == RS_TY_SLICE) {
            mb_putc(out, '(');
            emit_slice_ptr(ctx, e->u.index.base);
            mb_puts(out, ")[");
            emit_expr(ctx, e->u.index.index);
            mb_putc(out, ']');
        } else {
            emit_expr(ctx, e->u.index.base);
            mb_putc(out, '[');
            emit_expr(ctx, e->u.index.index);
            mb_putc(out, ']');
        }
        break;
    case RS_EXPR_PATH: {
        int eid = rs_find_enum(ctx->mod, e->u.path.type_name, e->u.path.type_len);
        if (eid >= 0) {
            const RsEnumDef *ed = &ctx->mod->enums[eid];
            if (ed->has_any_payload) {
                mb_puts(out, "((");
                mb_putn(out, e->u.path.type_name, e->u.path.type_len);
                mb_puts(out, "){ .tag = ");
                mb_putn(out, e->u.path.type_name, e->u.path.type_len);
                mb_putc(out, '_');
                mb_putn(out, e->u.path.member, e->u.path.member_len);
                if (e->u.path.is_call && e->u.path.args.count == 1) {
                    mb_puts(out, ", .data.");
                    mb_putn(out, e->u.path.member, e->u.path.member_len);
                    mb_puts(out, " = ");
                    emit_expr(ctx, e->u.path.args.items[0]);
                }
                mb_puts(out, " })");
            } else {
                mb_putn(out, e->u.path.type_name, e->u.path.type_len);
                mb_putc(out, '_');
                mb_putn(out, e->u.path.member, e->u.path.member_len);
            }
            break;
        }
        if (e->u.path.is_call) {
            if (((e->u.path.type_len == 3 && memcmp(e->u.path.type_name, "u32", 3) == 0) ||
                 (e->u.path.type_len == 3 && memcmp(e->u.path.type_name, "u64", 3) == 0)) &&
                e->u.path.args.count == 1 &&
                ((e->u.path.member_len == 13 && memcmp(e->u.path.member, "from_le_bytes", 13) == 0) ||
                 (e->u.path.member_len == 13 && memcmp(e->u.path.member, "from_be_bytes", 13) == 0))) {
                bool is64 = (e->u.path.type_name[1] == '6');
                bool is_le = (e->u.path.member[5] == 'l');
                const RsExpr *b = e->u.path.args.items[0];
                const RsExpr *alit = (b->kind == RS_EXPR_VAR)
                    ? find_byte_arr_lit(b->u.var.name, b->u.var.len) : NULL;
                int nbytes = is64 ? 8 : 4;
                const char *cast = is64 ? "uint64_t" : "uint32_t";
                mb_putc(out, '(');
                for (int i = 0; i < nbytes; i++) {
                    if (i) mb_puts(out, " | ");
                    int sh = is_le ? (i * 8) : ((nbytes - 1 - i) * 8);
                    mb_printf(out, "(((%s)(", cast);
                    if (alit && (size_t)i < alit->u.array_lit.elems.count) {
                        emit_expr(ctx, alit->u.array_lit.elems.items[i]);
                    } else {
                        emit_expr(ctx, b);
                        mb_printf(out, "[%d]", i);
                    }
                    mb_printf(out, ")) << %d)", sh);
                }
                mb_putc(out, ')');
                break;
            }
            mb_putn(out, e->u.path.type_name, e->u.path.type_len);
            mb_puts(out, "__");
            mb_putn(out, e->u.path.member, e->u.path.member_len);
            mb_putc(out, '(');
            for (size_t i = 0; i < e->u.path.args.count; i++) {
                if (i) mb_puts(out, ", ");
                emit_expr(ctx, e->u.path.args.items[i]);
            }
            mb_putc(out, ')');
        } else {
            char cbuf[256];
            int cn = snprintf(cbuf, sizeof(cbuf), "%.*s__%.*s",
                              (int)e->u.path.type_len, e->u.path.type_name,
                              (int)e->u.path.member_len, e->u.path.member);
            if (cn > 0 && rs_find_const(ctx->mod, cbuf, (size_t)cn) >= 0) {
                mb_putn(out, cbuf, (size_t)cn);
            } else {
                mb_putn(out, e->u.path.type_name, e->u.path.type_len);
                mb_putc(out, '_');
                mb_putn(out, e->u.path.member, e->u.path.member_len);
            }
        }
        break;
    }
    case RS_EXPR_MATCH: {
        size_t n = e->u.match_expr.arm_count;
        if (n == 0) { mb_putc(out, '0'); break; }
        const RsExpr *subj = e->u.match_expr.subject;
        bool is_tagged = (subj->type == RS_TY_ENUM && subj->struct_id >= 0 &&
                          (size_t)subj->struct_id < ctx->mod->enum_count &&
                          ctx->mod->enums[subj->struct_id].has_any_payload);
        int opens = 0;
        for (size_t i = 0; i < n; i++) {
            const RsMatchArm *arm = &e->u.match_expr.arms[i];
            bool has_wild = false;
            for (size_t j = 0; j < arm->pat_count; j++) {
                if (arm->pats[j].is_wildcard) has_wild = true;
            }
            if ((has_wild && !arm->guard) || i + 1 == n) {
                size_t saved = ctx->local_count;
                if (is_tagged && arm->pat_count > 0 && arm->pats[0].bind_name &&
                    ctx->local_count < 256) {
                    const RsMatchPat *pat = &arm->pats[0];
                    const RsEnumDef *ed = &ctx->mod->enums[subj->struct_id];
                    int vid = rs_find_enum_variant(ed, pat->lo->u.path.member, pat->lo->u.path.member_len);
                    RsLocal *l = &ctx->locals[ctx->local_count++];
                    l->name = pat->bind_name;
                    l->len = pat->bind_len;
                    l->type = (vid >= 0) ? ed->variants[vid].payload_type : RS_TY_I64;
                    l->is_ref = false;
                    const char *base_name = ctx->match_subj_tmp;
                    const char *sep = ".";
                    if (!base_name) {
                        const RsLocal *sl = (subj->kind == RS_EXPR_VAR)
                            ? find_local(ctx, subj->u.var.name, subj->u.var.len) : NULL;
                        base_name = sl ? sl->c_name : "";
                        sep = (sl && sl->is_ref) ? "->" : ".";
                    }
                    snprintf(l->c_name, sizeof(l->c_name), "(%s%sdata.%.*s)",
                             base_name, sep,
                             (int)pat->lo->u.path.member_len, pat->lo->u.path.member);
                } else if (subj->type == RS_TY_TUPLE && arm->pat_count > 0 &&
                           arm->pats[0].lo && arm->pats[0].lo->kind == RS_EXPR_TUPLE_LIT &&
                           subj->struct_id >= 0 && (size_t)subj->struct_id < ctx->mod->tuple_count) {
                    const RsTupleDef *td = &ctx->mod->tuples[subj->struct_id];
                    const RsExpr *tp = arm->pats[0].lo;
                    const char *base_name = ctx->match_subj_tmp;
                    if (!base_name && subj->kind == RS_EXPR_VAR) {
                        const RsLocal *sl = find_local(ctx, subj->u.var.name, subj->u.var.len);
                        base_name = sl ? sl->c_name : "";
                    }
                    for (size_t k = 0; k < tp->u.tuple_lit.elems.count && k < td->count && ctx->local_count < 256; k++) {
                        const RsExpr *el = tp->u.tuple_lit.elems.items[k];
                        if (el->kind == RS_EXPR_VAR && !(el->u.var.len == 1 && el->u.var.name[0] == '_')) {
                            RsLocal *l = &ctx->locals[ctx->local_count++];
                            l->name = el->u.var.name;
                            l->len = el->u.var.len;
                            l->type = td->types[k];
                            l->is_ref = false;
                            snprintf(l->c_name, sizeof(l->c_name), "(%s._%zu)", base_name ? base_name : "", k);
                        }
                    }
                }
                {
                    const char *saved_m = ctx->match_subj_tmp;
                    ctx->match_subj_tmp = NULL;
                    emit_expr(ctx, arm->body);
                    ctx->match_subj_tmp = saved_m;
                }
                ctx->local_count = saved;
                break;
            }
            size_t saved = ctx->local_count;
            if (is_tagged && arm->pat_count > 0 && arm->pats[0].bind_name &&
                ctx->local_count < 256) {
                const RsMatchPat *pat = &arm->pats[0];
                const RsEnumDef *ed = &ctx->mod->enums[subj->struct_id];
                int vid = rs_find_enum_variant(ed, pat->lo->u.path.member, pat->lo->u.path.member_len);
                RsLocal *l = &ctx->locals[ctx->local_count++];
                l->name = pat->bind_name;
                l->len = pat->bind_len;
                l->type = (vid >= 0) ? ed->variants[vid].payload_type : RS_TY_I64;
                l->is_ref = false;
                const char *base_name = ctx->match_subj_tmp;
                const char *sep = ".";
                if (!base_name) {
                    const RsLocal *sl = (subj->kind == RS_EXPR_VAR)
                        ? find_local(ctx, subj->u.var.name, subj->u.var.len) : NULL;
                    base_name = sl ? sl->c_name : "";
                    sep = (sl && sl->is_ref) ? "->" : ".";
                }
                snprintf(l->c_name, sizeof(l->c_name), "(%s%sdata.%.*s)",
                         base_name, sep,
                         (int)pat->lo->u.path.member_len, pat->lo->u.path.member);
            } else if (subj->type == RS_TY_TUPLE && arm->pat_count > 0 &&
                       arm->pats[0].lo && arm->pats[0].lo->kind == RS_EXPR_TUPLE_LIT &&
                       subj->struct_id >= 0 && (size_t)subj->struct_id < ctx->mod->tuple_count) {
                const RsTupleDef *td = &ctx->mod->tuples[subj->struct_id];
                const RsExpr *tp = arm->pats[0].lo;
                const char *base_name = ctx->match_subj_tmp;
                if (!base_name && subj->kind == RS_EXPR_VAR) {
                    const RsLocal *sl = find_local(ctx, subj->u.var.name, subj->u.var.len);
                    base_name = sl ? sl->c_name : "";
                }
                for (size_t k = 0; k < tp->u.tuple_lit.elems.count && k < td->count && ctx->local_count < 256; k++) {
                    const RsExpr *el = tp->u.tuple_lit.elems.items[k];
                    if (el->kind == RS_EXPR_VAR && !(el->u.var.len == 1 && el->u.var.name[0] == '_')) {
                        RsLocal *l = &ctx->locals[ctx->local_count++];
                        l->name = el->u.var.name;
                        l->len = el->u.var.len;
                        l->type = td->types[k];
                        l->is_ref = false;
                        snprintf(l->c_name, sizeof(l->c_name), "(%s._%zu)", base_name ? base_name : "", k);
                    }
                }
            }
            mb_putc(out, '(');
            opens++;
            mb_puts(out, "((");
            for (size_t j = 0; j < arm->pat_count; j++) {
                if (j) mb_puts(out, " || ");
                const RsMatchPat *pat = &arm->pats[j];
                if (pat->is_wildcard) {
                    mb_putc(out, '1');
                } else if (pat->is_range) {
                    mb_puts(out, "((");
                    emit_expr(ctx, subj);
                    mb_puts(out, " >= ");
                    emit_expr(ctx, pat->lo);
                    mb_puts(out, ") && (");
                    emit_expr(ctx, subj);
                    mb_puts(out, " <= ");
                    emit_expr(ctx, pat->hi);
                    mb_puts(out, "))");
                } else if (is_tagged && pat->lo && pat->lo->kind == RS_EXPR_PATH) {
                    mb_putc(out, '(');
                    if (ctx->match_subj_tmp) {
                        mb_puts(out, ctx->match_subj_tmp);
                        mb_puts(out, ".tag == ");
                    } else {
                        const RsLocal *sl = (subj->kind == RS_EXPR_VAR)
                            ? find_local(ctx, subj->u.var.name, subj->u.var.len) : NULL;
                        emit_expr(ctx, subj);
                        mb_puts(out, (sl && sl->is_ref) ? "->tag == " : ".tag == ");
                    }
                    mb_putn(out, pat->lo->u.path.type_name, pat->lo->u.path.type_len);
                    mb_putc(out, '_');
                    mb_putn(out, pat->lo->u.path.member, pat->lo->u.path.member_len);
                    mb_putc(out, ')');
                } else if (subj->type == RS_TY_TUPLE && pat->lo &&
                           pat->lo->kind == RS_EXPR_TUPLE_LIT) {
                    mb_putc(out, '(');
                    bool any_cond = false;
                    for (size_t k = 0; k < pat->lo->u.tuple_lit.elems.count; k++) {
                        const RsExpr *el = pat->lo->u.tuple_lit.elems.items[k];
                        if (el->kind == RS_EXPR_VAR) continue;
                        if (any_cond) mb_puts(out, " && ");
                        mb_putc(out, '(');
                        emit_expr(ctx, subj);
                        mb_printf(out, "._%zu == ", k);
                        emit_expr(ctx, el);
                        mb_putc(out, ')');
                        any_cond = true;
                    }
                    if (!any_cond) mb_putc(out, '1');
                    mb_putc(out, ')');
                } else {
                    mb_putc(out, '(');
                    emit_expr(ctx, subj);
                    mb_puts(out, " == ");
                    emit_expr(ctx, pat->lo);
                    mb_putc(out, ')');
                }
            }
            mb_putc(out, ')');
            if (arm->guard) {
                mb_puts(out, " && (");
                const char *saved_m = ctx->match_subj_tmp;
                ctx->match_subj_tmp = NULL;
                emit_expr(ctx, arm->guard);
                ctx->match_subj_tmp = saved_m;
                mb_putc(out, ')');
            }
            mb_puts(out, ") ? (");
            {
                const char *saved_m = ctx->match_subj_tmp;
                ctx->match_subj_tmp = NULL;
                emit_expr(ctx, arm->body);
                ctx->match_subj_tmp = saved_m;
            }
            ctx->local_count = saved;
            mb_puts(out, ") : ");
        }
        for (int i = 0; i < opens; i++) mb_putc(out, ')');
        break;
    }
    case RS_EXPR_METHOD_CALL: {
        if (e->u.method_call.receiver->type == RS_TY_SLICE &&
            e->u.method_call.args.count == 0) {
            const char *mn = e->u.method_call.name;
            size_t ml = e->u.method_call.name_len;
            if (ml == 3 && memcmp(mn, "len", 3) == 0) {
                mb_putc(out, '(');
                emit_slice_len(ctx, e->u.method_call.receiver);
                mb_putc(out, ')');
                break;
            }
            if (ml == 8 && memcmp(mn, "is_empty", 8) == 0) {
                mb_putc(out, '(');
                emit_slice_len(ctx, e->u.method_call.receiver);
                mb_puts(out, " == 0)");
                break;
            }
            if ((ml == 5 && memcmp(mn, "first", 5) == 0) ||
                (ml == 4 && memcmp(mn, "last", 4) == 0)) {
                RsExpr *rv = e->u.method_call.receiver;
                const RsSliceDef *sl = &ctx->mod->slices[rv->struct_id];
                bool is_first = (ml == 5);
                if (e->type == RS_TY_ENUM && e->struct_id >= 0) {
                    const RsEnumDef *ed = &ctx->mod->enums[e->struct_id];
                    mb_putc(out, '(');
                    emit_slice_len(ctx, rv);
                    mb_printf(out, " == 0 ? ((%.*s){ .tag = %.*s_None }) : ((%.*s){ .tag = %.*s_Some, .data.Some = ",
                              (int)ed->name_len, ed->name, (int)ed->name_len, ed->name,
                              (int)ed->name_len, ed->name, (int)ed->name_len, ed->name);
                    emit_slice_ptr(ctx, rv);
                    if (is_first) {
                        mb_puts(out, "[0] }))");
                    } else {
                        mb_putc(out, '[');
                        emit_slice_len(ctx, rv);
                        mb_puts(out, " - 1] }))");
                    }
                } else {
                    (void)sl;
                    emit_slice_ptr(ctx, rv);
                    if (is_first) mb_puts(out, "[0]");
                    else { mb_putc(out, '['); emit_slice_len(ctx, rv); mb_puts(out, " - 1]"); }
                }
                break;
            }
            if ((ml == 6 && memcmp(mn, "as_ptr", 6) == 0) ||
                (ml == 10 && memcmp(mn, "as_mut_ptr", 10) == 0)) {
                mb_putc(out, '(');
                emit_slice_ptr(ctx, e->u.method_call.receiver);
                mb_putc(out, ')');
                break;
            }
        }
        if (e->u.method_call.receiver->type == RS_TY_PTR &&
            e->u.method_call.args.count == 1 &&
            ((e->u.method_call.name_len == 3 && memcmp(e->u.method_call.name, "add", 3) == 0) ||
             (e->u.method_call.name_len == 6 && memcmp(e->u.method_call.name, "offset", 6) == 0))) {
            mb_puts(out, "((");
            emit_expr(ctx, e->u.method_call.receiver);
            mb_puts(out, ") + (");
            emit_expr(ctx, e->u.method_call.args.items[0]);
            mb_puts(out, "))");
            break;
        }
        if (e->u.method_call.receiver->type == RS_TY_SLICE &&
            e->u.method_call.args.count == 2 &&
            e->u.method_call.name_len == 4 &&
            memcmp(e->u.method_call.name, "swap", 4) == 0) {
            RsExpr *rv = e->u.method_call.receiver;
            RsExpr *a0 = e->u.method_call.args.items[0];
            RsExpr *a1 = e->u.method_call.args.items[1];
            const RsSliceDef *sl = &ctx->mod->slices[rv->struct_id];
            mb_puts(out, "{ ");
            emit_type_c(ctx->mod, out, sl->elem_type, sl->elem_struct_id);
            mb_puts(out, " _rs_sw = ");
            emit_slice_ptr(ctx, rv); mb_putc(out, '['); emit_expr(ctx, a0); mb_puts(out, "]; ");
            emit_slice_ptr(ctx, rv); mb_putc(out, '['); emit_expr(ctx, a0); mb_puts(out, "] = ");
            emit_slice_ptr(ctx, rv); mb_putc(out, '['); emit_expr(ctx, a1); mb_puts(out, "]; ");
            emit_slice_ptr(ctx, rv); mb_putc(out, '['); emit_expr(ctx, a1); mb_puts(out, "] = _rs_sw; }");
            break;
        }
        if (e->u.method_call.receiver->type >= RS_TY_I8 &&
            e->u.method_call.receiver->type <= RS_TY_USIZE &&
            e->u.method_call.args.count == 0) {
            RsExpr *rv = e->u.method_call.receiver;
            const char *mn = e->u.method_call.name;
            size_t ml = e->u.method_call.name_len;
            bool is64 = (rv->type == RS_TY_U64 || rv->type == RS_TY_I64 ||
                         rv->type == RS_TY_USIZE || rv->type == RS_TY_ISIZE);
            if (ml == 10 && memcmp(mn, "count_ones", 10) == 0) {
                mb_puts(out, is64 ? "((uint32_t)__builtin_popcountll((unsigned long long)(" : "((uint32_t)__builtin_popcount((unsigned int)(");
                emit_expr(ctx, rv); mb_puts(out, ")))"); break;
            }
            if (ml == 13 && memcmp(mn, "leading_zeros", 13) == 0) {
                mb_puts(out, is64 ? "((uint32_t)__builtin_clzll((unsigned long long)(" : "((uint32_t)__builtin_clz((unsigned int)(");
                emit_expr(ctx, rv); mb_puts(out, ")))"); break;
            }
            if (ml == 14 && memcmp(mn, "trailing_zeros", 14) == 0) {
                mb_puts(out, is64 ? "((uint32_t)__builtin_ctzll((unsigned long long)(" : "((uint32_t)__builtin_ctz((unsigned int)(");
                emit_expr(ctx, rv); mb_puts(out, ")))"); break;
            }
            if (ml == 12 && memcmp(mn, "wrapping_neg", 12) == 0) {
                mb_puts(out, "(0 - ("); emit_expr(ctx, rv); mb_puts(out, "))"); break;
            }
            if (ml == 10 && memcmp(mn, "swap_bytes", 10) == 0) {
                if (is64) {
                    mb_puts(out, "(((((uint64_t)("); emit_expr(ctx, rv); mb_puts(out, ")) & 0xffull) << 56) | ");
                    mb_puts(out, "((((uint64_t)("); emit_expr(ctx, rv); mb_puts(out, ")) & 0xff00ull) << 40) | ");
                    mb_puts(out, "((((uint64_t)("); emit_expr(ctx, rv); mb_puts(out, ")) & 0xff0000ull) << 24) | ");
                    mb_puts(out, "((((uint64_t)("); emit_expr(ctx, rv); mb_puts(out, ")) & 0xff000000ull) << 8) | ");
                    mb_puts(out, "((((uint64_t)("); emit_expr(ctx, rv); mb_puts(out, ")) >> 8) & 0xff000000ull) | ");
                    mb_puts(out, "((((uint64_t)("); emit_expr(ctx, rv); mb_puts(out, ")) >> 24) & 0xff0000ull) | ");
                    mb_puts(out, "((((uint64_t)("); emit_expr(ctx, rv); mb_puts(out, ")) >> 40) & 0xff00ull) | ");
                    mb_puts(out, "(((uint64_t)("); emit_expr(ctx, rv); mb_puts(out, ")) >> 56))");
                } else {
                    mb_puts(out, "(((((uint32_t)("); emit_expr(ctx, rv); mb_puts(out, ")) & 0xffu) << 24) | ");
                    mb_puts(out, "((((uint32_t)("); emit_expr(ctx, rv); mb_puts(out, ")) & 0xff00u) << 8) | ");
                    mb_puts(out, "((((uint32_t)("); emit_expr(ctx, rv); mb_puts(out, ")) >> 8) & 0xff00u) | ");
                    mb_puts(out, "(((uint32_t)("); emit_expr(ctx, rv); mb_puts(out, ")) >> 24))");
                }
                break;
            }
            if (ml == 3 && memcmp(mn, "abs", 3) == 0) {
                mb_puts(out, "(("); emit_expr(ctx, rv); mb_puts(out, ") < 0 ? -(");
                emit_expr(ctx, rv); mb_puts(out, ") : ("); emit_expr(ctx, rv); mb_puts(out, "))"); break;
            }
        }
        if (((e->u.method_call.receiver->type >= RS_TY_I8 &&
              e->u.method_call.receiver->type <= RS_TY_USIZE) ||
             e->u.method_call.receiver->type == RS_TY_F32 ||
             e->u.method_call.receiver->type == RS_TY_F64) &&
            e->u.method_call.args.count == 2 &&
            e->u.method_call.name_len == 5 &&
            memcmp(e->u.method_call.name, "clamp", 5) == 0) {
            RsExpr *rv = e->u.method_call.receiver;
            RsExpr *lo = e->u.method_call.args.items[0];
            RsExpr *hi = e->u.method_call.args.items[1];
            mb_puts(out, "(("); emit_expr(ctx, rv); mb_puts(out, ") < ("); emit_expr(ctx, lo);
            mb_puts(out, ") ? ("); emit_expr(ctx, lo); mb_puts(out, ") : ((");
            emit_expr(ctx, rv); mb_puts(out, ") > ("); emit_expr(ctx, hi);
            mb_puts(out, ") ? ("); emit_expr(ctx, hi); mb_puts(out, ") : (");
            emit_expr(ctx, rv); mb_puts(out, ")))");
            break;
        }
        if (((e->u.method_call.receiver->type >= RS_TY_I8 &&
              e->u.method_call.receiver->type <= RS_TY_USIZE) ||
             e->u.method_call.receiver->type == RS_TY_F32 ||
             e->u.method_call.receiver->type == RS_TY_F64) &&
            e->u.method_call.args.count == 1) {
            RsExpr *rv = e->u.method_call.receiver;
            RsExpr *arg = e->u.method_call.args.items[0];
            const char *mn = e->u.method_call.name;
            size_t ml = e->u.method_call.name_len;
            const char *bits = (rv->type == RS_TY_U64 || rv->type == RS_TY_I64 ||
                                rv->type == RS_TY_USIZE || rv->type == RS_TY_ISIZE)
                ? "64u" : "32u";
            if (ml == 12 && memcmp(mn, "wrapping_add", 12) == 0) {
                mb_puts(out, "(("); emit_expr(ctx, rv); mb_puts(out, ") + ("); emit_expr(ctx, arg); mb_puts(out, "))"); break;
            }
            if (ml == 12 && memcmp(mn, "wrapping_sub", 12) == 0) {
                mb_puts(out, "(("); emit_expr(ctx, rv); mb_puts(out, ") - ("); emit_expr(ctx, arg); mb_puts(out, "))"); break;
            }
            if (ml == 14 && memcmp(mn, "saturating_add", 14) == 0) {
                mb_puts(out, "(("); emit_expr(ctx, rv); mb_puts(out, ") > (");
                mb_puts(out, rv->type == RS_TY_U8 ? "255u" : (rv->type == RS_TY_U32 ? "0xffffffffu" : "0xffffffffffffffffull"));
                mb_puts(out, " - ("); emit_expr(ctx, arg); mb_puts(out, ")) ? ");
                mb_puts(out, rv->type == RS_TY_U8 ? "255u" : (rv->type == RS_TY_U32 ? "0xffffffffu" : "0xffffffffffffffffull"));
                mb_puts(out, " : (("); emit_expr(ctx, rv); mb_puts(out, ") + ("); emit_expr(ctx, arg); mb_puts(out, ")))");
                break;
            }
            if (ml == 14 && memcmp(mn, "saturating_sub", 14) == 0) {
                mb_puts(out, "(("); emit_expr(ctx, rv); mb_puts(out, ") < ("); emit_expr(ctx, arg);
                mb_puts(out, ") ? 0u : (("); emit_expr(ctx, rv); mb_puts(out, ") - ("); emit_expr(ctx, arg); mb_puts(out, ")))");
                break;
            }
            if (ml == 12 && memcmp(mn, "wrapping_mul", 12) == 0) {
                mb_puts(out, "(("); emit_expr(ctx, rv); mb_puts(out, ") * ("); emit_expr(ctx, arg); mb_puts(out, "))"); break;
            }
            if (ml == 11 && memcmp(mn, "rotate_left", 11) == 0) {
                mb_puts(out, "((("); emit_expr(ctx, rv); mb_puts(out, ") << ("); emit_expr(ctx, arg);
                mb_puts(out, ")) | (("); emit_expr(ctx, rv); mb_printf(out, ") >> (%s - (", bits);
                emit_expr(ctx, arg); mb_puts(out, "))))"); break;
            }
            if (ml == 12 && memcmp(mn, "rotate_right", 12) == 0) {
                mb_puts(out, "((("); emit_expr(ctx, rv); mb_puts(out, ") >> ("); emit_expr(ctx, arg);
                mb_puts(out, ")) | (("); emit_expr(ctx, rv); mb_printf(out, ") << (%s - (", bits);
                emit_expr(ctx, arg); mb_puts(out, "))))"); break;
            }
            if (ml == 3 && memcmp(mn, "min", 3) == 0) {
                mb_puts(out, "(("); emit_expr(ctx, rv); mb_puts(out, ") < ("); emit_expr(ctx, arg);
                mb_puts(out, ") ? ("); emit_expr(ctx, rv); mb_puts(out, ") : ("); emit_expr(ctx, arg); mb_puts(out, "))"); break;
            }
            if (ml == 3 && memcmp(mn, "max", 3) == 0) {
                mb_puts(out, "(("); emit_expr(ctx, rv); mb_puts(out, ") > ("); emit_expr(ctx, arg);
                mb_puts(out, ") ? ("); emit_expr(ctx, rv); mb_puts(out, ") : ("); emit_expr(ctx, arg); mb_puts(out, "))"); break;
            }
        }
        if (e->u.method_call.receiver->type == RS_TY_ENUM &&
            e->u.method_call.recv_struct_id >= 0 &&
            (size_t)e->u.method_call.recv_struct_id < ctx->mod->enum_count &&
            ctx->mod->enums[e->u.method_call.recv_struct_id].has_any_payload) {
            const RsEnumDef *ed = &ctx->mod->enums[e->u.method_call.recv_struct_id];
            const char *mn = e->u.method_call.name;
            size_t ml = e->u.method_call.name_len;
            char cm[192];
            size_t cl = ed->name_len < 80 ? ed->name_len : 80;
            size_t cml = ml < 80 ? ml : 80;
            memcpy(cm, ed->name, cl);
            cm[cl] = '_'; cm[cl + 1] = '_';
            memcpy(cm + cl + 2, mn, cml);
            bool has_user_fn = false;
            for (size_t fi = 0; fi < ctx->mod->fn_count; fi++) {
                if (ctx->mod->fns[fi].name_len == cl + 2 + cml &&
                    memcmp(ctx->mod->fns[fi].name, cm, cl + 2 + cml) == 0) {
                    has_user_fn = true;
                    break;
                }
            }
            if (!has_user_fn) {
                size_t ac = e->u.method_call.args.count;
                int some_v = rs_find_enum_variant(ed, "Some", 4);
                int ok_v = rs_find_enum_variant(ed, "Ok", 2);
                int pv = (some_v >= 0) ? some_v : ok_v;
                const RsLocal *sl = (e->u.method_call.receiver->kind == RS_EXPR_VAR)
                    ? find_local(ctx, e->u.method_call.receiver->u.var.name,
                                 e->u.method_call.receiver->u.var.len) : NULL;
                const char *sep = (sl && sl->is_ref) ? "->" : ".";
                if (ac == 0 && ml == 7 && memcmp(mn, "is_some", 7) == 0 && some_v >= 0) {
                    mb_putc(out, '('); emit_expr(ctx, e->u.method_call.receiver);
                    mb_printf(out, "%stag == %.*s_Some)", sep, (int)ed->name_len, ed->name);
                    break;
                }
                if (ac == 0 && ml == 7 && memcmp(mn, "is_none", 7) == 0 && some_v >= 0) {
                    mb_putc(out, '('); emit_expr(ctx, e->u.method_call.receiver);
                    mb_printf(out, "%stag != %.*s_Some)", sep, (int)ed->name_len, ed->name);
                    break;
                }
                if (ac == 0 && ml == 5 && memcmp(mn, "is_ok", 5) == 0 && ok_v >= 0) {
                    mb_putc(out, '('); emit_expr(ctx, e->u.method_call.receiver);
                    mb_printf(out, "%stag == %.*s_Ok)", sep, (int)ed->name_len, ed->name);
                    break;
                }
                if (ac == 0 && ml == 6 && memcmp(mn, "is_err", 6) == 0 && ok_v >= 0) {
                    mb_putc(out, '('); emit_expr(ctx, e->u.method_call.receiver);
                    mb_printf(out, "%stag != %.*s_Ok)", sep, (int)ed->name_len, ed->name);
                    break;
                }
                if (pv >= 0 && ac == 0 && ml == 6 && memcmp(mn, "unwrap", 6) == 0) {
                    const RsEnumVariant *ev = &ed->variants[pv];
                    mb_putc(out, '('); emit_expr(ctx, e->u.method_call.receiver);
                    mb_printf(out, "%sdata.%.*s)", sep, (int)ev->name_len, ev->name);
                    break;
                }
                if (pv >= 0 && ac == 1 && ml == 9 && memcmp(mn, "unwrap_or", 9) == 0) {
                    const RsEnumVariant *ev = &ed->variants[pv];
                    mb_puts(out, "(("); emit_expr(ctx, e->u.method_call.receiver);
                    mb_printf(out, "%stag == %.*s_%.*s) ? (", sep,
                              (int)ed->name_len, ed->name, (int)ev->name_len, ev->name);
                    emit_expr(ctx, e->u.method_call.receiver);
                    mb_printf(out, "%sdata.%.*s) : (", sep, (int)ev->name_len, ev->name);
                    emit_expr(ctx, e->u.method_call.args.items[0]);
                    mb_puts(out, "))");
                    break;
                }
            }
        }
        const char *tname = NULL;
        size_t tlen = 0;
        if (e->u.method_call.receiver->type == RS_TY_STRUCT &&
            e->u.method_call.recv_struct_id >= 0 &&
            (size_t)e->u.method_call.recv_struct_id < ctx->mod->struct_count) {
            tname = ctx->mod->structs[e->u.method_call.recv_struct_id].name;
            tlen = ctx->mod->structs[e->u.method_call.recv_struct_id].name_len;
        } else if (e->u.method_call.receiver->type == RS_TY_ENUM &&
                   e->u.method_call.recv_struct_id >= 0 &&
                   (size_t)e->u.method_call.recv_struct_id < ctx->mod->enum_count) {
            tname = ctx->mod->enums[e->u.method_call.recv_struct_id].name;
            tlen = ctx->mod->enums[e->u.method_call.recv_struct_id].name_len;
        }
        if (tname) {
            mb_putn(out, tname, tlen);
            mb_puts(out, "__");
        }
        mb_putn(out, e->u.method_call.name, e->u.method_call.name_len);
        mb_putc(out, '(');
        if (e->u.method_call.recv_is_ref) {
            const RsLocal *l = (e->u.method_call.receiver->kind == RS_EXPR_VAR)
                ? find_local(ctx, e->u.method_call.receiver->u.var.name,
                             e->u.method_call.receiver->u.var.len)
                : NULL;
            if (!l || !l->is_ref) mb_putc(out, '&');
        }
        emit_expr(ctx, e->u.method_call.receiver);
        for (size_t i = 0; i < e->u.method_call.args.count; i++) {
            mb_puts(out, ", ");
            emit_expr(ctx, e->u.method_call.args.items[i]);
        }
        mb_putc(out, ')');
        break;
    }
    case RS_EXPR_TUPLE_LIT:
        mb_printf(out, "((RsTup%d){ ", e->struct_id);
        for (size_t i = 0; i < e->u.tuple_lit.elems.count; i++) {
            if (i) mb_puts(out, ", ");
            mb_printf(out, "._%zu = ", i);
            emit_expr(ctx, e->u.tuple_lit.elems.items[i]);
        }
        mb_puts(out, " })");
        break;
    case RS_EXPR_TUPLE_INDEX:
        emit_expr(ctx, e->u.tuple_index.base);
        mb_printf(out, "._%zu", e->u.tuple_index.index);
        break;
    case RS_EXPR_BORROW:
        if (e->u.borrow.expr->type == RS_TY_ARRAY) {
            mb_printf(out, "((RsSlice%d){ .ptr = ", e->struct_id);
            emit_expr(ctx, e->u.borrow.expr);
            mb_printf(out, ", .len = %zu })", e->u.borrow.expr->array_len);
        } else {
            emit_expr(ctx, e->u.borrow.expr);
        }
        break;
    case RS_EXPR_BSTR: {
        bool is_mut_sl = (e->struct_id >= 0 && (size_t)e->struct_id < ctx->mod->slice_count &&
                          ctx->mod->slices[e->struct_id].is_mut);
        mb_printf(out, "((RsSlice%d){ .ptr = (%suint8_t *)\"%.*s\", .len = %zu })",
                  e->struct_id,
                  is_mut_sl ? "" : "const ",
                  (int)e->u.bstr_lit.len, e->u.bstr_lit.ptr,
                  e->u.bstr_lit.byte_len);
        break;
    }
    case RS_EXPR_TRY:
        /* Handled directly in RS_STMT_LET; fallback emits inner expr. */
        emit_expr(ctx, e->u.try_expr.expr);
        break;
    case RS_EXPR_ASSERT:
        mb_puts(out, "if (!(");
        emit_expr(ctx, e->u.assert_expr.cond);
        mb_printf(out, ")) { printf(\"assertion failed at line %d\\n\"); exit(1); }",
                  e->span.line);
        break;
    }
}

static void emit_block(RsEmitCtx *ctx, const RsBlock *blk, int depth, bool is_fn_body);

static bool struct_lit_has_array(const RsExpr *lit) {
    for (size_t i = 0; i < lit->u.struct_lit.field_count; i++) {
        RsExprKind k = lit->u.struct_lit.fields[i].value->kind;
        if (k == RS_EXPR_ARRAY_LIT || k == RS_EXPR_ARRAY_REPEAT) return true;
    }
    return false;
}

static bool has_drop_fn(const RsModule *mod, int struct_id, const char **out_name, size_t *out_len);
static bool scope_has_drops(const RsEmitCtx *ctx, size_t from);
static void emit_drops_from(RsEmitCtx *ctx, size_t from, int depth);
static const char *maybe_spill_match_subject(RsEmitCtx *ctx, const RsExpr *e,
                                             int depth, char buf[32]);

static void emit_stmt(RsEmitCtx *ctx, const RsStmt *s, int depth) {
    MicroBuf *out = ctx->out;
    char mtmp[32];
    const char *mt = NULL;
    if (s->kind == RS_STMT_LET) {
        mt = maybe_spill_match_subject(ctx, s->u.let_s.init, depth, mtmp);
    }
    emit_indent(out, depth);
    switch (s->kind) {
    case RS_STMT_LET: {
        RsTypeKind ty = s->u.let_s.type;
        if (ty == RS_TY_INFER && s->u.let_s.init) {
            ty = infer_expr_type(ctx, s->u.let_s.init);
        }
        if (ty == RS_TY_INFER || ty == RS_TY_VOID) ty = RS_TY_I64;
        /* Emit initializer against outer scope before registering shadowed binding. */
        bool shadowed = (find_local(ctx, s->u.let_s.name, s->u.let_s.name_len) != NULL);
        const char *out_name = NULL;
        char name_buf[80];
        if (shadowed) {
            snprintf(name_buf, sizeof(name_buf), "_rs_%.*s_%zu",
                     (int)(s->u.let_s.name_len < 48 ? s->u.let_s.name_len : 48),
                     s->u.let_s.name, ++ctx->shadow_seq);
            out_name = name_buf;
        } else {
            snprintf(name_buf, sizeof(name_buf), "%.*s",
                     (int)(s->u.let_s.name_len < 79 ? s->u.let_s.name_len : 79),
                     s->u.let_s.name);
            out_name = name_buf;
        }
        if (!(s->u.let_s.init && s->u.let_s.init->kind == RS_EXPR_TRY)) {
            if (ty == RS_TY_ARRAY) {
                bool is_const_arr = false;
                if (!s->u.let_s.is_mut && s->u.let_s.init &&
                    s->u.let_s.init->kind == RS_EXPR_ARRAY_LIT &&
                    s->u.let_s.init->u.array_lit.elems.count > 0) {
                    is_const_arr = true;
                    for (size_t ci = 0; ci < s->u.let_s.init->u.array_lit.elems.count; ci++) {
                        RsExprKind ek = s->u.let_s.init->u.array_lit.elems.items[ci]->kind;
                        if (ek != RS_EXPR_INT && ek != RS_EXPR_FLOAT && ek != RS_EXPR_BOOL) {
                            is_const_arr = false;
                            break;
                        }
                    }
                }
                if (is_const_arr) mb_puts(out, "static const ");
                emit_type_c(ctx->mod, out, s->u.let_s.elem_type, s->u.let_s.elem_struct_id);
                mb_printf(out, " %s[%zu]", out_name, s->u.let_s.array_len);
            } else {
                emit_type_c(ctx->mod, out, ty, s->u.let_s.struct_id);
                mb_printf(out, " %s", out_name);
            }
        }
        if (s->u.let_s.init && s->u.let_s.init->kind == RS_EXPR_TRY) {
            const RsExpr *te = s->u.let_s.init;
            const RsExpr *inner = te->u.try_expr.expr;
            int eid = inner->struct_id;
            const RsEnumDef *ed = &ctx->mod->enums[eid];
            const RsEnumVariant *ev = &ed->variants[te->u.try_expr.ok_variant];
            size_t tid = ++ctx->shadow_seq;
            mb_printf(out, "%.*s _rs_try_%zu = ", (int)ed->name_len, ed->name, tid);
            emit_expr(ctx, inner);
            mb_puts(out, ";\n");
            emit_indent(out, depth);
            mb_printf(out, "if (_rs_try_%zu.tag != %.*s_%.*s) return _rs_try_%zu;\n",
                      tid, (int)ed->name_len, ed->name,
                      (int)ev->name_len, ev->name, tid);
            emit_indent(out, depth);
            emit_type_c(ctx->mod, out, ty, s->u.let_s.struct_id);
            mb_printf(out, " %s = _rs_try_%zu.data.%.*s;\n",
                      out_name, tid, (int)ev->name_len, ev->name);
        } else if (s->u.let_s.init && s->u.let_s.init->kind == RS_EXPR_METHOD_CALL &&
            s->u.let_s.init->u.method_call.args.count == 0 &&
            (s->u.let_s.init->u.method_call.receiver->type == RS_TY_U32 ||
             s->u.let_s.init->u.method_call.receiver->type == RS_TY_U64) &&
            s->u.let_s.init->u.method_call.name_len == 11 &&
            (memcmp(s->u.let_s.init->u.method_call.name, "to_le_bytes", 11) == 0 ||
             memcmp(s->u.let_s.init->u.method_call.name, "to_be_bytes", 11) == 0)) {
            const RsExpr *mc = s->u.let_s.init;
            const RsExpr *rv = mc->u.method_call.receiver;
            bool is64 = (rv->type == RS_TY_U64);
            bool is_le = (mc->u.method_call.name[3] == 'l');
            int nbytes = is64 ? 8 : 4;
            mb_puts(out, " = { ");
            for (int bi = 0; bi < nbytes; bi++) {
                if (bi) mb_puts(out, ", ");
                int sh = is_le ? (bi * 8) : ((nbytes - 1 - bi) * 8);
                mb_puts(out, "(uint8_t)(((");
                emit_expr(ctx, rv);
                mb_printf(out, ") >> %d) & 0xffu)", sh);
            }
            mb_puts(out, " };\n");
        } else if (s->u.let_s.init && s->u.let_s.init->kind == RS_EXPR_TUPLE_LIT) {
            const RsExpr *lit = s->u.let_s.init;
            mb_puts(out, ";\n");
            for (size_t fi = 0; fi < lit->u.tuple_lit.elems.count; fi++) {
                emit_indent(out, depth);
                mb_printf(out, "%s._%zu = ", out_name, fi);
                emit_expr(ctx, lit->u.tuple_lit.elems.items[fi]);
                mb_puts(out, ";\n");
            }
        } else if (s->u.let_s.init && s->u.let_s.init->kind == RS_EXPR_STRUCT_LIT &&
            !struct_lit_has_array(s->u.let_s.init)) {
            const RsExpr *lit = s->u.let_s.init;
            mb_puts(out, ";\n");
            for (size_t fi = 0; fi < lit->u.struct_lit.field_count; fi++) {
                emit_indent(out, depth);
                mb_printf(out, "%s.", out_name);
                mb_putn(out, lit->u.struct_lit.fields[fi].name,
                        lit->u.struct_lit.fields[fi].name_len);
                mb_puts(out, " = ");
                emit_expr(ctx, lit->u.struct_lit.fields[fi].value);
                mb_puts(out, ";\n");
            }
        } else if (s->u.let_s.init) {
            const char *saved_m = ctx->match_subj_tmp;
            if (mt) ctx->match_subj_tmp = mt;
            mb_puts(out, " = ");
            emit_expr(ctx, s->u.let_s.init);
            mb_puts(out, ";\n");
            ctx->match_subj_tmp = saved_m;
        } else {
            mb_puts(out, ";\n");
        }
        if (ctx->local_count < 256) {
            RsLocal *l = &ctx->locals[ctx->local_count++];
            l->name = s->u.let_s.name;
            l->len = s->u.let_s.name_len;
            l->type = ty;
            l->struct_id = (s->u.let_s.struct_id >= 0) ? s->u.let_s.struct_id
                           : (s->u.let_s.init ? s->u.let_s.init->struct_id : -1);
            l->is_ref = false;
            l->drop_flag[0] = '\0';
            snprintf(l->c_name, sizeof(l->c_name), "%s", out_name);
            if (ty == RS_TY_STRUCT && has_drop_fn(ctx->mod, l->struct_id, NULL, NULL)) {
                snprintf(l->drop_flag, sizeof(l->drop_flag), "_rs_live_%zu", ++ctx->shadow_seq);
                emit_indent(out, depth);
                mb_printf(out, "int %s = 1;\n", l->drop_flag);
            }
        }
        break;
    }
    case RS_STMT_ASSIGN:
        if (s->u.assign_s.is_deref) {
            mb_puts(out, "*(");
            emit_expr(ctx, s->u.assign_s.deref_target);
            mb_printf(out, ") %s ", assign_op_c(s->u.assign_s.op));
            emit_expr(ctx, s->u.assign_s.value);
            mb_puts(out, ";\n");
            break;
        }
        if (!s->u.assign_s.field && !s->u.assign_s.index &&
            s->u.assign_s.op == RS_ASSIGN_EQ &&
            s->u.assign_s.value->kind == RS_EXPR_STRUCT_LIT &&
            !struct_lit_has_array(s->u.assign_s.value)) {
            const RsExpr *lit = s->u.assign_s.value;
            for (size_t fi = 0; fi < lit->u.struct_lit.field_count; fi++) {
                if (fi) emit_indent(out, depth);
                emit_var_name(ctx, s->u.assign_s.name, s->u.assign_s.name_len);
                mb_putc(out, '.');
                mb_putn(out, lit->u.struct_lit.fields[fi].name,
                        lit->u.struct_lit.fields[fi].name_len);
                mb_puts(out, " = ");
                emit_expr(ctx, lit->u.struct_lit.fields[fi].value);
                mb_puts(out, ";\n");
            }
            break;
        }
        emit_var_name(ctx, s->u.assign_s.name, s->u.assign_s.name_len);
        if (s->u.assign_s.field) {
            const RsLocal *l = find_local(ctx, s->u.assign_s.name, s->u.assign_s.name_len);
            mb_puts(out, (l && l->is_ref) ? "->" : ".");
            mb_putn(out, s->u.assign_s.field, s->u.assign_s.field_len);
        }
        if (s->u.assign_s.index) {
            const RsLocal *l = find_local(ctx, s->u.assign_s.name, s->u.assign_s.name_len);
            if (!s->u.assign_s.field && l && l->is_scalar_slice) {
                mb_puts(out, "_p[");
            } else {
                mb_puts(out, (!s->u.assign_s.field && l && l->type == RS_TY_SLICE) ? ".ptr[" : "[");
            }
            emit_expr(ctx, s->u.assign_s.index);
            mb_putc(out, ']');
        }
        mb_printf(out, " %s ", assign_op_c(s->u.assign_s.op));
        emit_expr(ctx, s->u.assign_s.value);
        mb_puts(out, ";\n");
        break;
    case RS_STMT_EXPR:
        if (s->u.expr && s->u.expr->kind == RS_EXPR_CALL) {
            for (size_t ai = 0; ai < s->u.expr->u.call.args.count; ai++) {
                const RsExpr *arg = s->u.expr->u.call.args.items[ai];
                if (arg->kind == RS_EXPR_VAR) {
                    const RsLocal *al = find_local(ctx, arg->u.var.name, arg->u.var.len);
                    if (al && al->drop_flag[0]) {
                        mb_printf(out, "%s = 0;\n", al->drop_flag);
                        emit_indent(out, depth);
                    }
                }
            }
        }
        emit_expr(ctx, s->u.expr);
        mb_puts(out, ";\n");
        break;
    case RS_STMT_RETURN:
        if (s->u.ret_expr && s->u.ret_expr->kind == RS_EXPR_VAR) {
            const RsLocal *rl = find_local(ctx, s->u.ret_expr->u.var.name, s->u.ret_expr->u.var.len);
            if (rl && rl->drop_flag[0]) {
                mb_printf(out, "%s = 0;\n", rl->drop_flag);
                emit_indent(out, depth);
            }
        }
        if (s->u.ret_expr) {
            if (scope_has_drops(ctx, 0) && ctx->cur_ret != RS_TY_VOID) {
                size_t tid = ++ctx->shadow_seq;
                emit_type_c(ctx->mod, out, ctx->cur_ret, ctx->cur_ret_sid);
                mb_printf(out, " _rs_ret_%zu = ", tid);
                emit_expr(ctx, s->u.ret_expr);
                mb_puts(out, ";\n");
                emit_drops_from(ctx, 0, depth);
                emit_indent(out, depth);
                mb_printf(out, "return _rs_ret_%zu;\n", tid);
            } else {
                emit_drops_from(ctx, 0, depth);
                emit_indent(out, depth);
                mb_puts(out, "return ");
                emit_expr(ctx, s->u.ret_expr);
                mb_puts(out, ";\n");
            }
        } else {
            emit_drops_from(ctx, 0, depth);
            emit_indent(out, depth);
            mb_puts(out, ctx->is_main ? "return 0;\n" : "return;\n");
        }
        break;
    case RS_STMT_IF:
        mb_puts(out, "if (");
        emit_expr(ctx, s->u.if_s.cond);
        mb_puts(out, ") {\n");
        emit_block(ctx, &s->u.if_s.then_blk, depth + 1, false);
        emit_indent(out, depth);
        mb_putc(out, '}');
        if (s->u.if_s.has_else) {
            mb_puts(out, " else {\n");
            emit_block(ctx, &s->u.if_s.else_blk, depth + 1, false);
            emit_indent(out, depth);
            mb_putc(out, '}');
        }
        mb_putc(out, '\n');
        break;
    case RS_STMT_WHILE:
        mb_puts(out, "while (");
        emit_expr(ctx, s->u.while_s.cond);
        mb_puts(out, ") {\n");
        emit_block(ctx, &s->u.while_s.body, depth + 1, false);
        if (s->label) {
            emit_indent(out, depth + 1);
            mb_printf(out, "_rs_cont_%.*s:;\n", (int)s->label_len, s->label);
        }
        emit_indent(out, depth);
        mb_puts(out, "}\n");
        if (s->label) {
            emit_indent(out, depth);
            mb_printf(out, "_rs_brk_%.*s:;\n", (int)s->label_len, s->label);
        }
        break;
    case RS_STMT_FOR: {
        size_t saved = ctx->local_count;
        push_local(ctx, s->u.for_s.var, s->u.for_s.var_len, RS_TY_I64);
        mb_puts(out, "for (int64_t ");
        mb_putn(out, s->u.for_s.var, s->u.for_s.var_len);
        mb_puts(out, " = ");
        emit_expr(ctx, s->u.for_s.start);
        mb_puts(out, "; ");
        mb_putn(out, s->u.for_s.var, s->u.for_s.var_len);
        mb_puts(out, s->u.for_s.inclusive ? " <= " : " < ");
        emit_expr(ctx, s->u.for_s.end);
        mb_puts(out, "; ");
        mb_putn(out, s->u.for_s.var, s->u.for_s.var_len);
        mb_puts(out, "++) {\n");
        emit_block(ctx, &s->u.for_s.body, depth + 1, false);
        if (s->label) {
            emit_indent(out, depth + 1);
            mb_printf(out, "_rs_cont_%.*s:;\n", (int)s->label_len, s->label);
        }
        emit_indent(out, depth);
        mb_puts(out, "}\n");
        if (s->label) {
            emit_indent(out, depth);
            mb_printf(out, "_rs_brk_%.*s:;\n", (int)s->label_len, s->label);
        }
        ctx->local_count = saved;
        break;
    }
    case RS_STMT_LOOP:
        mb_puts(out, "for (;;) {\n");
        emit_block(ctx, &s->u.loop_s.body, depth + 1, false);
        if (s->label) {
            emit_indent(out, depth + 1);
            mb_printf(out, "_rs_cont_%.*s:;\n", (int)s->label_len, s->label);
        }
        emit_indent(out, depth);
        mb_puts(out, "}\n");
        if (s->label) {
            emit_indent(out, depth);
            mb_printf(out, "_rs_brk_%.*s:;\n", (int)s->label_len, s->label);
        }
        break;
    case RS_STMT_BREAK:
        if (s->label) {
            mb_printf(out, "goto _rs_brk_%.*s;\n", (int)s->label_len, s->label);
        } else {
            mb_puts(out, "break;\n");
        }
        break;
    case RS_STMT_CONTINUE:
        if (s->label) {
            mb_printf(out, "goto _rs_cont_%.*s;\n", (int)s->label_len, s->label);
        } else {
            mb_puts(out, "continue;\n");
        }
        break;
    case RS_STMT_BLOCK:
        mb_puts(out, "{\n");
        emit_block(ctx, &s->u.block_s, depth + 1, false);
        emit_indent(out, depth);
        mb_puts(out, "}\n");
        break;
    }
}

static bool has_drop_fn(const RsModule *mod, int struct_id, const char **out_name, size_t *out_len);
static bool scope_has_drops(const RsEmitCtx *ctx, size_t from);
static void emit_drops_from(RsEmitCtx *ctx, size_t from, int depth);
static const char *maybe_spill_match_subject(RsEmitCtx *ctx, const RsExpr *e,
                                             int depth, char buf[32]) {
    if (!e || e->kind != RS_EXPR_MATCH) return NULL;
    const RsExpr *subj = e->u.match_expr.subject;
    if (!subj || subj->kind == RS_EXPR_VAR) return NULL;
    if (!(subj->type == RS_TY_ENUM && subj->struct_id >= 0 &&
          (size_t)subj->struct_id < ctx->mod->enum_count &&
          ctx->mod->enums[subj->struct_id].has_any_payload)) {
        return NULL;
    }
    const RsEnumDef *ed = &ctx->mod->enums[subj->struct_id];
    size_t tid = ++ctx->shadow_seq;
    snprintf(buf, 32, "_rs_m_%zu", tid);
    emit_indent(ctx->out, depth);
    mb_printf(ctx->out, "%.*s %s = ", (int)ed->name_len, ed->name, buf);
    emit_expr(ctx, subj);
    mb_puts(ctx->out, ";\n");
    return buf;
}

static bool has_drop_fn(const RsModule *mod, int struct_id, const char **out_name, size_t *out_len) {
    if (struct_id < 0 || (size_t)struct_id >= mod->struct_count) return false;
    const RsStructDef *sd = &mod->structs[struct_id];
    char buf[192];
    size_t sl = sd->name_len < 160 ? sd->name_len : 160;
    memcpy(buf, sd->name, sl);
    memcpy(buf + sl, "__drop", 6);
    size_t bl = sl + 6;
    for (size_t i = 0; i < mod->fn_count; i++) {
        if (mod->fns[i].name_len == bl && memcmp(mod->fns[i].name, buf, bl) == 0) {
            if (out_name) *out_name = mod->fns[i].name;
            if (out_len) *out_len = mod->fns[i].name_len;
            return true;
        }
    }
    return false;
}

static bool scope_has_drops(const RsEmitCtx *ctx, size_t from) {
    for (size_t i = from; i < ctx->local_count; i++) {
        if (!ctx->locals[i].is_ref && ctx->locals[i].type == RS_TY_STRUCT &&
            has_drop_fn(ctx->mod, ctx->locals[i].struct_id, NULL, NULL)) {
            return true;
        }
    }
    return false;
}

static void emit_drops_from(RsEmitCtx *ctx, size_t from, int depth) {
    for (size_t i = ctx->local_count; i > from; i--) {
        const RsLocal *l = &ctx->locals[i - 1];
        if (l->is_ref || l->type != RS_TY_STRUCT) continue;
        const char *dfn = NULL;
        size_t dlen = 0;
        if (has_drop_fn(ctx->mod, l->struct_id, &dfn, &dlen)) {
            emit_indent(ctx->out, depth);
            if (l->drop_flag[0]) {
                mb_printf(ctx->out, "if (%s) %.*s(&%s);\n",
                          l->drop_flag, (int)dlen, dfn, l->c_name);
            } else {
                mb_printf(ctx->out, "%.*s(&%s);\n", (int)dlen, dfn, l->c_name);
            }
        }
    }
}

static bool s_skip_byte_arr = false;
static const char *s_byte_arr_name[8];
static size_t s_byte_arr_len[8];
static const RsExpr *s_byte_arr_lit[8];
static size_t s_byte_arr_count = 0;

static const RsExpr *find_byte_arr_lit(const char *name, size_t len) {
    for (size_t i = s_byte_arr_count; i > 0; i--) {
        if (s_byte_arr_len[i - 1] == len &&
            memcmp(s_byte_arr_name[i - 1], name, len) == 0) {
            return s_byte_arr_lit[i - 1];
        }
    }
    return NULL;
}

static bool expr_uses_var(const RsExpr *e, const char *name, size_t len) {
    if (!e) return false;
    switch (e->kind) {
    case RS_EXPR_VAR:
        return e->u.var.len == len && memcmp(e->u.var.name, name, len) == 0;
    case RS_EXPR_UNARY: return expr_uses_var(e->u.unary.operand, name, len);
    case RS_EXPR_BINARY:
        return expr_uses_var(e->u.binary.lhs, name, len) ||
               expr_uses_var(e->u.binary.rhs, name, len);
    case RS_EXPR_CAST: return expr_uses_var(e->u.cast.expr, name, len);
    case RS_EXPR_BORROW: return expr_uses_var(e->u.borrow.expr, name, len);
    case RS_EXPR_TUPLE_INDEX: return expr_uses_var(e->u.tuple_index.base, name, len);
    case RS_EXPR_TRY: return expr_uses_var(e->u.try_expr.expr, name, len);
    case RS_EXPR_ASSERT: return expr_uses_var(e->u.assert_expr.cond, name, len);
    case RS_EXPR_TUPLE_LIT:
        for (size_t i = 0; i < e->u.tuple_lit.elems.count; i++)
            if (expr_uses_var(e->u.tuple_lit.elems.items[i], name, len)) return true;
        return false;
    case RS_EXPR_PRINTLN:
        for (size_t i = 0; i < e->u.println.args.count; i++)
            if (expr_uses_var(e->u.println.args.items[i], name, len)) return true;
        return false;
    case RS_EXPR_INDEX:
        return expr_uses_var(e->u.index.base, name, len) ||
               expr_uses_var(e->u.index.index, name, len) ||
               expr_uses_var(e->u.index.hi, name, len);
    case RS_EXPR_FIELD: return expr_uses_var(e->u.field.base, name, len);
    case RS_EXPR_CALL:
        for (size_t i = 0; i < e->u.call.args.count; i++)
            if (expr_uses_var(e->u.call.args.items[i], name, len)) return true;
        return false;
    case RS_EXPR_PATH:
        if (e->u.path.is_call && e->u.path.args.count == 1 &&
            ((e->u.path.type_len == 3 && memcmp(e->u.path.type_name, "u32", 3) == 0) ||
             (e->u.path.type_len == 3 && memcmp(e->u.path.type_name, "u64", 3) == 0)) &&
            ((e->u.path.member_len == 13 && memcmp(e->u.path.member, "from_le_bytes", 13) == 0) ||
             (e->u.path.member_len == 13 && memcmp(e->u.path.member, "from_be_bytes", 13) == 0))) {
            return false; /* handled by byte-array forwarding */
        }
        for (size_t i = 0; i < e->u.path.args.count; i++)
            if (expr_uses_var(e->u.path.args.items[i], name, len)) return true;
        return false;
    case RS_EXPR_METHOD_CALL:
        if (expr_uses_var(e->u.method_call.receiver, name, len)) return true;
        for (size_t i = 0; i < e->u.method_call.args.count; i++)
            if (expr_uses_var(e->u.method_call.args.items[i], name, len)) return true;
        return false;
    case RS_EXPR_ARRAY_LIT:
        for (size_t i = 0; i < e->u.array_lit.elems.count; i++)
            if (expr_uses_var(e->u.array_lit.elems.items[i], name, len)) return true;
        return false;
    case RS_EXPR_MATCH:
        if (expr_uses_var(e->u.match_expr.subject, name, len)) return true;
        for (size_t i = 0; i < e->u.match_expr.arm_count; i++) {
            if (expr_uses_var(e->u.match_expr.arms[i].guard, name, len) ||
                expr_uses_var(e->u.match_expr.arms[i].body, name, len)) return true;
        }
        return false;
    default:
        return false;
    }
}

static bool block_uses_byte_arr_outside_from_bytes(const RsBlock *blk, size_t from_idx,
                                                   const char *name, size_t len) {
    for (size_t i = from_idx; i < blk->count; i++) {
        const RsStmt *st = blk->items[i];
        switch (st->kind) {
        case RS_STMT_LET:
            if (st->u.let_s.name_len == len && memcmp(st->u.let_s.name, name, len) == 0)
                return false;
            if (expr_uses_var(st->u.let_s.init, name, len)) return true;
            break;
        case RS_STMT_ASSIGN:
            if (st->u.assign_s.name_len == len && memcmp(st->u.assign_s.name, name, len) == 0)
                return true;
            if (expr_uses_var(st->u.assign_s.index, name, len) ||
                expr_uses_var(st->u.assign_s.value, name, len)) return true;
            break;
        case RS_STMT_EXPR:
            if (expr_uses_var(st->u.expr, name, len)) return true;
            break;
        case RS_STMT_RETURN:
            if (expr_uses_var(st->u.ret_expr, name, len)) return true;
            break;
        default:
            return true;
        }
    }
    if (expr_uses_var(blk->tail, name, len)) return true;
    return false;
}

static void emit_block(RsEmitCtx *ctx, const RsBlock *blk, int depth, bool is_fn_body) {
    size_t saved = ctx->local_count;
    size_t saved_ba = s_byte_arr_count;
    for (size_t i = 0; i < blk->count; i++) {
        const RsStmt *st = blk->items[i];
        if (st->kind == RS_STMT_LET && !st->u.let_s.is_mut &&
            st->u.let_s.type == RS_TY_ARRAY && st->u.let_s.elem_type == RS_TY_U8 &&
            (st->u.let_s.array_len == 4 || st->u.let_s.array_len == 8) &&
            st->u.let_s.init && st->u.let_s.init->kind == RS_EXPR_ARRAY_LIT &&
            st->u.let_s.init->u.array_lit.elems.count == st->u.let_s.array_len &&
            s_byte_arr_count < 8 &&
            !block_uses_byte_arr_outside_from_bytes(blk, i + 1, st->u.let_s.name, st->u.let_s.name_len)) {
            s_byte_arr_name[s_byte_arr_count] = st->u.let_s.name;
            s_byte_arr_len[s_byte_arr_count] = st->u.let_s.name_len;
            s_byte_arr_lit[s_byte_arr_count] = st->u.let_s.init;
            s_byte_arr_count++;
            continue;
        }
        if (CF_DEBUG) mb_printf(ctx->out, CF_DEBUG_MARK, 1u, (unsigned)st->span.line);
        emit_stmt(ctx, st, depth);
    }
    (void)s_skip_byte_arr;
    if (blk->tail) {
        if (CF_DEBUG) mb_printf(ctx->out, CF_DEBUG_MARK, 1u, (unsigned)blk->tail->span.line);
        if (blk->tail->kind == RS_EXPR_IF &&
            !(is_fn_body && (ctx->cur_ret != RS_TY_VOID || ctx->is_main) &&
              blk->tail->u.if_expr.then_blk.count == 0 &&
              blk->tail->u.if_expr.else_blk.count == 0)) {
            emit_indent(ctx->out, depth);
            mb_puts(ctx->out, "if (");
            emit_expr(ctx, blk->tail->u.if_expr.cond);
            mb_puts(ctx->out, ") {\n");
            emit_block(ctx, &blk->tail->u.if_expr.then_blk, depth + 1, is_fn_body);
            emit_indent(ctx->out, depth);
            mb_putc(ctx->out, '}');
            if (blk->tail->u.if_expr.has_else) {
                mb_puts(ctx->out, " else {\n");
                emit_block(ctx, &blk->tail->u.if_expr.else_blk, depth + 1, is_fn_body);
                emit_indent(ctx->out, depth);
                mb_putc(ctx->out, '}');
            }
            mb_putc(ctx->out, '\n');
        } else {
            char mtmp[32];
            const char *mt = maybe_spill_match_subject(ctx, blk->tail, depth, mtmp);
            const char *saved_m = ctx->match_subj_tmp;
            if (mt) ctx->match_subj_tmp = mt;
            emit_indent(ctx->out, depth);
            if (is_fn_body && (ctx->cur_ret != RS_TY_VOID || ctx->is_main)) {
                if (scope_has_drops(ctx, saved) && ctx->cur_ret != RS_TY_VOID) {
                    size_t tid = ++ctx->shadow_seq;
                    emit_type_c(ctx->mod, ctx->out, ctx->cur_ret, ctx->cur_ret_sid);
                    mb_printf(ctx->out, " _rs_ret_%zu = ", tid);
                    emit_expr(ctx, blk->tail);
                    mb_puts(ctx->out, ";\n");
                    emit_drops_from(ctx, saved, depth);
                    emit_indent(ctx->out, depth);
                    mb_printf(ctx->out, "return _rs_ret_%zu;\n", tid);
                } else {
                    emit_drops_from(ctx, saved, depth);
                    emit_indent(ctx->out, depth);
                    mb_puts(ctx->out, "return ");
                    emit_expr(ctx, blk->tail);
                    mb_puts(ctx->out, ";\n");
                }
            } else {
                emit_expr(ctx, blk->tail);
                mb_puts(ctx->out, ";\n");
                emit_drops_from(ctx, saved, depth);
            }
            ctx->match_subj_tmp = saved_m;
        }
    } else {
        emit_drops_from(ctx, saved, depth);
    }
    s_byte_arr_count = saved_ba;
    ctx->local_count = saved;
}

static bool block_has_loop(const RsBlock *blk) {
    for (size_t i = 0; i < blk->count; i++) {
        RsStmtKind k = blk->items[i]->kind;
        if (k == RS_STMT_WHILE || k == RS_STMT_FOR || k == RS_STMT_LOOP) return true;
        if (k == RS_STMT_BLOCK && block_has_loop(&blk->items[i]->u.block_s)) return true;
        if (k == RS_STMT_IF) {
            if (block_has_loop(&blk->items[i]->u.if_s.then_blk)) return true;
            if (blk->items[i]->u.if_s.has_else && block_has_loop(&blk->items[i]->u.if_s.else_blk))
                return true;
        }
    }
    return false;
}

static bool fn_should_inline(const RsFn *fn) {
    bool is_main = (fn->name_len == 4 && memcmp(fn->name, "main", 4) == 0);
    if (is_main) return false;
    if (fn->body.count > 16) return false;
    return !block_has_loop(&fn->body);
}

static void emit_fn_sig(const RsModule *mod, MicroBuf *out, const RsFn *fn, bool with_inline) {
    bool is_main = (fn->name_len == 4 && memcmp(fn->name, "main", 4) == 0);
    if (with_inline && fn_should_inline(fn)) {
        mb_puts(out, "static inline ");
    }
    if (is_main) {
        mb_puts(out, "int");
    } else {
        emit_type_c(mod, out, fn->ret_type, fn->ret_struct_id);
    }
    mb_printf(out, " %.*s(", (int)fn->name_len, fn->name);
    if (fn->param_count == 0) {
        mb_puts(out, "void");
    } else {
        for (size_t j = 0; j < fn->param_count; j++) {
            if (j) mb_puts(out, ", ");
            emit_type_c(mod, out, fn->params[j].type, fn->params[j].struct_id);
            mb_printf(out, " %s%.*s",
                      fn->params[j].is_ref ? "*" : "",
                      (int)fn->params[j].name_len, fn->params[j].name);
        }
    }
    mb_putc(out, ')');
}

static bool expr_uses_128(const RsExpr *e) {
    if (!e) return false;
    if (e->type == RS_TY_U128 || e->type == RS_TY_I128) return true;
    if (e->kind == RS_EXPR_CAST && (e->u.cast.target == RS_TY_U128 || e->u.cast.target == RS_TY_I128))
        return true;
    switch (e->kind) {
    case RS_EXPR_BINARY: return expr_uses_128(e->u.binary.lhs) || expr_uses_128(e->u.binary.rhs);
    case RS_EXPR_UNARY:  return expr_uses_128(e->u.unary.operand);
    case RS_EXPR_CAST:   return expr_uses_128(e->u.cast.expr);
    case RS_EXPR_CALL:
        for (size_t i = 0; i < e->u.call.args.count; i++)
            if (expr_uses_128(e->u.call.args.items[i])) return true;
        return false;
    default: return false;
    }
}

static bool block_uses_128(const RsBlock *b) {
    for (size_t i = 0; i < b->count; i++) {
        const RsStmt *s = b->items[i];
        if (s->kind == RS_STMT_LET) {
            if (s->u.let_s.type == RS_TY_U128 || s->u.let_s.type == RS_TY_I128) return true;
            if (expr_uses_128(s->u.let_s.init)) return true;
        } else if (s->kind == RS_STMT_EXPR && expr_uses_128(s->u.expr)) {
            return true;
        } else if (s->kind == RS_STMT_RETURN && expr_uses_128(s->u.ret_expr)) {
            return true;
        } else if (s->kind == RS_STMT_IF) {
            if (block_uses_128(&s->u.if_s.then_blk)) return true;
            if (s->u.if_s.has_else && block_uses_128(&s->u.if_s.else_blk)) return true;
        } else if (s->kind == RS_STMT_WHILE && block_uses_128(&s->u.while_s.body)) {
            return true;
        } else if (s->kind == RS_STMT_FOR && block_uses_128(&s->u.for_s.body)) {
            return true;
        } else if (s->kind == RS_STMT_LOOP && block_uses_128(&s->u.loop_s.body)) {
            return true;
        }
    }
    return expr_uses_128(b->tail);
}

static bool mod_uses_128(const RsModule *mod) {
    for (size_t i = 0; i < mod->fn_count; i++) {
        const RsFn *fn = &mod->fns[i];
        if (fn->ret_type == RS_TY_U128 || fn->ret_type == RS_TY_I128) return true;
        for (size_t j = 0; j < fn->param_count; j++)
            if (fn->params[j].type == RS_TY_U128 || fn->params[j].type == RS_TY_I128) return true;
        if (block_uses_128(&fn->body)) return true;
    }
    return false;
}

static void emit_128_runtime(MicroBuf *out) {
    mb_puts(out,
        "typedef struct { uint64_t lo; uint64_t hi; } rs_u128;\n"
        "static inline rs_u128 rs_u128_from_u64(uint64_t x) { rs_u128 r; r.lo = x; r.hi = 0; return r; }\n"
        "static inline rs_u128 rs_i128_from_i64(int64_t x) { rs_u128 r; r.lo = (uint64_t)x; r.hi = x < 0 ? 0xffffffffffffffffull : 0; return r; }\n"
        "static inline rs_u128 rs_u128_add(rs_u128 a, rs_u128 b) { rs_u128 r; r.lo = a.lo + b.lo; r.hi = a.hi + b.hi + (r.lo < a.lo ? 1ull : 0ull); return r; }\n"
        "static inline rs_u128 rs_u128_sub(rs_u128 a, rs_u128 b) { rs_u128 r; r.lo = a.lo - b.lo; r.hi = a.hi - b.hi - (a.lo < b.lo ? 1ull : 0ull); return r; }\n"
        "static inline rs_u128 rs_u128_and(rs_u128 a, rs_u128 b) { rs_u128 r; r.lo = a.lo & b.lo; r.hi = a.hi & b.hi; return r; }\n"
        "static inline rs_u128 rs_u128_or(rs_u128 a, rs_u128 b)  { rs_u128 r; r.lo = a.lo | b.lo; r.hi = a.hi | b.hi; return r; }\n"
        "static inline rs_u128 rs_u128_xor(rs_u128 a, rs_u128 b) { rs_u128 r; r.lo = a.lo ^ b.lo; r.hi = a.hi ^ b.hi; return r; }\n"
        "static inline rs_u128 rs_u128_shl(rs_u128 a, unsigned int s) {\n"
        "    rs_u128 r; s &= 127u;\n"
        "    if (s == 0) return a;\n"
        "    if (s >= 64) { r.lo = 0; r.hi = a.lo << (s - 64); }\n"
        "    else { r.lo = a.lo << s; r.hi = (a.hi << s) | (a.lo >> (64 - s)); }\n"
        "    return r;\n"
        "}\n"
        "static inline rs_u128 rs_u128_shr(rs_u128 a, unsigned int s) {\n"
        "    rs_u128 r; s &= 127u;\n"
        "    if (s == 0) return a;\n"
        "    if (s >= 64) { r.lo = a.hi >> (s - 64); r.hi = 0; }\n"
        "    else { r.lo = (a.lo >> s) | (a.hi << (64 - s)); r.hi = a.hi >> s; }\n"
        "    return r;\n"
        "}\n"
        "static inline rs_u128 rs_u128_mul(rs_u128 a, rs_u128 b) {\n"
        "    uint64_t a0 = a.lo & 0xffffffffull, a1 = a.lo >> 32;\n"
        "    uint64_t b0 = b.lo & 0xffffffffull, b1 = b.lo >> 32;\n"
        "    uint64_t p00 = a0 * b0, p01 = a0 * b1, p10 = a1 * b0, p11 = a1 * b1;\n"
        "    uint64_t mid = (p00 >> 32) + (p01 & 0xffffffffull) + (p10 & 0xffffffffull);\n"
        "    rs_u128 r;\n"
        "    r.lo = (p00 & 0xffffffffull) | (mid << 32);\n"
        "    r.hi = p11 + (p01 >> 32) + (p10 >> 32) + (mid >> 32) + a.lo * b.hi + a.hi * b.lo;\n"
        "    return r;\n"
        "}\n"
        "static inline int rs_u128_eq(rs_u128 a, rs_u128 b) { return a.lo == b.lo && a.hi == b.hi; }\n"
        "static inline int rs_u128_ne(rs_u128 a, rs_u128 b) { return a.lo != b.lo || a.hi != b.hi; }\n"
        "static inline int rs_u128_lt(rs_u128 a, rs_u128 b) { return a.hi < b.hi || (a.hi == b.hi && a.lo < b.lo); }\n"
        "static inline int rs_u128_le(rs_u128 a, rs_u128 b) { return a.hi < b.hi || (a.hi == b.hi && a.lo <= b.lo); }\n"
        "static inline int rs_u128_gt(rs_u128 a, rs_u128 b) { return rs_u128_lt(b, a); }\n"
        "static inline int rs_u128_ge(rs_u128 a, rs_u128 b) { return rs_u128_le(b, a); }\n"
        "static inline rs_u128 rs_u128_divmod(rs_u128 a, rs_u128 b, rs_u128 *out_rem) {\n"
        "    rs_u128 q = {0, 0}, r = {0, 0};\n"
        "    for (int i = 127; i >= 0; i--) {\n"
        "        r = rs_u128_shl(r, 1);\n"
        "        uint64_t bit = (i >= 64) ? ((a.hi >> (i - 64)) & 1ull) : ((a.lo >> i) & 1ull);\n"
        "        r.lo |= bit;\n"
        "        if (rs_u128_ge(r, b)) {\n"
        "            r = rs_u128_sub(r, b);\n"
        "            if (i >= 64) q.hi |= (1ull << (i - 64));\n"
        "            else q.lo |= (1ull << i);\n"
        "        }\n"
        "    }\n"
        "    if (out_rem) *out_rem = r;\n"
        "    return q;\n"
        "}\n"
        "static inline rs_u128 rs_u128_div(rs_u128 a, rs_u128 b) { return rs_u128_divmod(a, b, (rs_u128 *)0); }\n"
        "static inline rs_u128 rs_u128_mod(rs_u128 a, rs_u128 b) { rs_u128 r; (void)rs_u128_divmod(a, b, &r); return r; }\n"
        "static inline rs_u128 rs_i128_div(rs_u128 a, rs_u128 b) {\n"
        "    int na = (a.hi >> 63) != 0, nb = (b.hi >> 63) != 0;\n"
        "    if (na) a = rs_u128_sub(rs_u128_from_u64(0), a);\n"
        "    if (nb) b = rs_u128_sub(rs_u128_from_u64(0), b);\n"
        "    rs_u128 q = rs_u128_div(a, b);\n"
        "    return (na ^ nb) ? rs_u128_sub(rs_u128_from_u64(0), q) : q;\n"
        "}\n"
        "static inline rs_u128 rs_i128_mod(rs_u128 a, rs_u128 b) {\n"
        "    int na = (a.hi >> 63) != 0, nb = (b.hi >> 63) != 0;\n"
        "    if (na) a = rs_u128_sub(rs_u128_from_u64(0), a);\n"
        "    if (nb) b = rs_u128_sub(rs_u128_from_u64(0), b);\n"
        "    rs_u128 r = rs_u128_mod(a, b);\n"
        "    return na ? rs_u128_sub(rs_u128_from_u64(0), r) : r;\n"
        "}\n\n");
}

void rs_emit_c(const RsModule *mod, MicroBuf *out) {
    mb_emit_prelude(out);
    mb_puts(out, "extern void exit(int);\n");
    if (mod_uses_128(mod)) emit_128_runtime(out);

    /* Constant items (emitted as static const for exact-width Verilog HLS). */
    for (size_t i = 0; i < mod->const_count; i++) {
        const RsConstDef *cd = &mod->consts[i];
        RsEmitCtx cctx;
        memset(&cctx, 0, sizeof(cctx));
        cctx.mod = mod;
        cctx.out = out;
        mb_puts(out, "static const ");
        emit_type_c(mod, out, cd->type, cd->struct_id);
        mb_printf(out, " %.*s = ", (int)cd->name_len, cd->name);
        emit_expr(&cctx, cd->value);
        mb_puts(out, ";\n");
    }
    if (mod->const_count > 0) mb_putc(out, '\n');

    /* Enum definitions (C-style enum or tagged union when payloads exist). */
    for (size_t i = 0; i < mod->enum_count; i++) {
        const RsEnumDef *ed = &mod->enums[i];
        if (ed->type_param_count > 0) continue;
        if (!ed->has_any_payload) {
            mb_puts(out, "typedef enum {\n");
            for (size_t j = 0; j < ed->variant_count; j++) {
                const RsEnumVariant *ev = &ed->variants[j];
                mb_printf(out, "    %.*s_%.*s = %zu,\n",
                          (int)ed->name_len, ed->name,
                          (int)ev->name_len, ev->name, j);
            }
            mb_printf(out, "} %.*s;\n\n", (int)ed->name_len, ed->name);
        } else {
            mb_puts(out, "enum {\n");
            for (size_t j = 0; j < ed->variant_count; j++) {
                const RsEnumVariant *ev = &ed->variants[j];
                mb_printf(out, "    %.*s_%.*s = %zu,\n",
                          (int)ed->name_len, ed->name,
                          (int)ev->name_len, ev->name, j);
            }
            mb_puts(out, "};\n");
            mb_puts(out, "typedef struct {\n    int32_t tag;\n    union {\n");
            for (size_t j = 0; j < ed->variant_count; j++) {
                const RsEnumVariant *ev = &ed->variants[j];
                if (!ev->has_payload) continue;
                mb_puts(out, "        ");
                emit_type_c(mod, out, ev->payload_type, ev->payload_struct_id);
                mb_printf(out, " %.*s;\n", (int)ev->name_len, ev->name);
            }
            mb_printf(out, "    } data;\n} %.*s;\n\n", (int)ed->name_len, ed->name);
        }
    }

    /* Tuple struct definitions. */
    for (size_t i = 0; i < mod->tuple_count; i++) {
        const RsTupleDef *td = &mod->tuples[i];
        mb_puts(out, "typedef struct {\n");
        for (size_t j = 0; j < td->count; j++) {
            mb_puts(out, "    ");
            emit_type_c(mod, out, td->types[j], td->struct_ids[j]);
            mb_printf(out, " _%zu;\n", j);
        }
        mb_printf(out, "} RsTup%zu;\n\n", i);
    }

    /* Slice fat-pointer struct definitions. */
    for (size_t i = 0; i < mod->slice_count; i++) {
        const RsSliceDef *sd = &mod->slices[i];
        mb_printf(out, "typedef struct { %s", sd->is_mut ? "" : "const ");
        emit_type_c(mod, out, sd->elem_type, sd->elem_struct_id);
        mb_printf(out, " *ptr; size_t len; } RsSlice%zu;\n", i);
    }
    if (mod->slice_count > 0) mb_putc(out, '\n');

    /* Struct definitions (exact-width fields for Verilog HLS). */
    for (size_t i = 0; i < mod->struct_count; i++) {
        const RsStructDef *sd = &mod->structs[i];
        if (sd->type_param_count > 0) continue;
        mb_puts(out, "typedef struct {\n");
        for (size_t j = 0; j < sd->field_count; j++) {
            const RsStructField *sf = &sd->fields[j];
            mb_puts(out, "    ");
            if (sf->type == RS_TY_ARRAY) {
                emit_type_c(mod, out, sf->elem_type, sf->elem_struct_id);
                mb_printf(out, " %.*s[%zu];\n", (int)sf->name_len, sf->name, sf->array_len);
            } else {
                emit_type_c(mod, out, sf->type, sf->struct_id);
                mb_printf(out, " %.*s;\n", (int)sf->name_len, sf->name);
            }
        }
        mb_printf(out, "} %.*s;\n\n", (int)sd->name_len, sd->name);
    }

    /* Forward declarations so functions can call each other in any order. */
    for (size_t i = 0; i < mod->fn_count; i++) {
        emit_fn_sig(mod, out, &mod->fns[i], true);
        mb_puts(out, ";\n");
    }
    if (mod->fn_count > 0) mb_putc(out, '\n');

    for (size_t i = 0; i < mod->fn_count; i++) {
        const RsFn *fn = &mod->fns[i];
        for (const RsAttr *a = fn->attrs; a; a = a->next) {
            micro_emit_hls_directive(out, a->raw, a->raw_len);
        }
        if (CF_DEBUG) mb_printf(out, CF_DEBUG_MARK, 1u, (unsigned)fn->span.line);
        emit_fn_sig(mod, out, fn, true);
        mb_puts(out, " {\n");

        RsEmitCtx ctx;
        memset(&ctx, 0, sizeof(ctx));
        ctx.mod = mod;
        ctx.out = out;
        ctx.is_main = (fn->name_len == 4 && memcmp(fn->name, "main", 4) == 0);
        ctx.cur_ret = fn->ret_type;
        ctx.cur_ret_sid = fn->ret_struct_id;

        for (size_t j = 0; j < fn->param_count; j++) {
            push_local_ref(&ctx, fn->params[j].name, fn->params[j].name_len,
                           fn->params[j].type, fn->params[j].is_ref);
            if (ctx.local_count > 0) {
                RsLocal *pl = &ctx.locals[ctx.local_count - 1];
                pl->struct_id = fn->params[j].struct_id;
                if (pl->type == RS_TY_SLICE && !pl->is_ref &&
                    pl->struct_id >= 0 && (size_t)pl->struct_id < mod->slice_count) {
                    const RsSliceDef *sd = &mod->slices[pl->struct_id];
                    pl->is_scalar_slice = true;
                    mb_printf(out, "    %s", sd->is_mut ? "" : "const ");
                    emit_type_c(mod, out, sd->elem_type, sd->elem_struct_id);
                    mb_printf(out, " *%s_p = %s.ptr;\n", pl->c_name, pl->c_name);
                    mb_printf(out, "    size_t %s_l = %s.len;\n", pl->c_name, pl->c_name);
                }
            }
        }

        emit_block(&ctx, &fn->body, 1, true);
        if (!fn->body.tail && fn->ret_type == RS_TY_VOID) {
            emit_drops_from(&ctx, 0, 1);
        }

        if (ctx.is_main && fn->ret_type == RS_TY_VOID && !fn->body.tail) {
            mb_puts(out, "    return 0;\n");
        }
        mb_puts(out, "}\n\n");
    }
    if (mod->test_mode) {
        mb_puts(out, "extern int strcmp(const char *, const char *);\n");
        mb_puts(out, "int main(int argc, char **argv) {\n");
        mb_puts(out, "    if (argc < 2 || strcmp(argv[1], \"--list\") == 0) {\n");
        for (size_t i = 0; i < mod->fn_count; i++) {
            const RsFn *fn = &mod->fns[i];
            if (!fn->is_test) continue;
            const char *tn = fn->test_name ? fn->test_name : fn->name;
            size_t tl = fn->test_name ? fn->test_name_len : fn->name_len;
            mb_printf(out, "        printf(\"%.*s\\n\");\n", (int)tl, tn);
        }
        mb_puts(out, "        return 0;\n    }\n");
        mb_puts(out, "    const char *name = argv[1];\n");
        for (size_t i = 0; i < mod->fn_count; i++) {
            const RsFn *fn = &mod->fns[i];
            if (!fn->is_test) continue;
            const char *tn = fn->test_name ? fn->test_name : fn->name;
            size_t tl = fn->test_name ? fn->test_name_len : fn->name_len;
            mb_printf(out, "    if (strcmp(name, \"%.*s\") == 0) { %.*s(); return 0; }\n",
                      (int)tl, tn, (int)fn->name_len, fn->name);
        }
        mb_puts(out, "    printf(\"unknown test: %s\\n\", name);\n");
        mb_puts(out, "    return 2;\n}\n");
    }
}
