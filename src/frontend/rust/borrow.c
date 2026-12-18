#include "internal.h"
#include "diag.h"
#include <string.h>

typedef enum {
    RS_STATE_UNINIT = 0,
    RS_STATE_INIT   = 1,
    RS_STATE_MOVED  = 2
} RsInitState;

typedef struct {
    const char *name;
    size_t len;
    bool is_mut;
    bool is_copy;
    RsInitState state;
    RsSpan moved_at;
} RsBorrowSlot;

typedef struct {
    const RsModule *mod;
    RsBorrowSlot slots[256];
    size_t count;
} RsBorrowCtx;

static bool is_copy_type(RsTypeKind ty) {
    /* Structs are move-only in our subset; all scalars, enums, and fixed arrays are Copy. */
    return ty != RS_TY_STRUCT;
}

static RsBorrowSlot *find_slot(RsBorrowCtx *ctx, const char *name, size_t len) {
    for (size_t i = ctx->count; i > 0; i--) {
        RsBorrowSlot *s = &ctx->slots[i - 1];
        if (s->len == len && memcmp(s->name, name, len) == 0) return s;
    }
    return NULL;
}

static void push_slot(RsBorrowCtx *ctx, const char *name, size_t len,
                      bool is_mut, RsTypeKind ty, RsInitState state) {
    if (ctx->count >= 256) return;
    ctx->slots[ctx->count++] = (RsBorrowSlot){
        .name = name,
        .len = len,
        .is_mut = is_mut,
        .is_copy = is_copy_type(ty),
        .state = state,
        .moved_at = {0}
    };
}

static const RsFn *find_fn(const RsModule *mod, const char *name, size_t len) {
    for (size_t i = 0; i < mod->fn_count; i++) {
        const RsFn *fn = &mod->fns[i];
        if (fn->name_len == len && memcmp(fn->name, name, len) == 0) return fn;
    }
    return NULL;
}

static void check_live(RsBorrowCtx *ctx, const char *name, size_t len, RsSpan span) {
    RsBorrowSlot *s = find_slot(ctx, name, len);
    if (!s) return; /* top-level const */
    if (s->state == RS_STATE_UNINIT) {
        cf_micro_diag_error_at(span.line, span.col,
                               "use of possibly uninitialized variable '%.*s'",
                               (int)len, name);
    }
    if (s->state == RS_STATE_MOVED) {
        cf_micro_diag_error_at(span.line, span.col,
                               "use of moved variable '%.*s'",
                               (int)len, name);
    }
}

static void maybe_move(RsBorrowCtx *ctx, const RsExpr *e) {
    if (!e || e->kind != RS_EXPR_VAR) return;
    RsBorrowSlot *s = find_slot(ctx, e->u.var.name, e->u.var.len);
    if (!s || s->is_copy) return;
    s->state = RS_STATE_MOVED;
    s->moved_at = e->span;
}

static bool expr_mentions_var(const RsExpr *e, const char *name, size_t len) {
    if (!e) return false;
    switch (e->kind) {
    case RS_EXPR_VAR:
        return e->u.var.len == len && memcmp(e->u.var.name, name, len) == 0;
    case RS_EXPR_UNARY:
        return expr_mentions_var(e->u.unary.operand, name, len);
    case RS_EXPR_BINARY:
        return expr_mentions_var(e->u.binary.lhs, name, len) ||
               expr_mentions_var(e->u.binary.rhs, name, len);
    case RS_EXPR_CAST:
        return expr_mentions_var(e->u.cast.expr, name, len);
    case RS_EXPR_FIELD:
        return expr_mentions_var(e->u.field.base, name, len);
    case RS_EXPR_TUPLE_INDEX:
        return expr_mentions_var(e->u.tuple_index.base, name, len);
    case RS_EXPR_INDEX:
        return expr_mentions_var(e->u.index.base, name, len) ||
               expr_mentions_var(e->u.index.index, name, len);
    case RS_EXPR_BORROW:
        return expr_mentions_var(e->u.borrow.expr, name, len);
    case RS_EXPR_TRY:
        return expr_mentions_var(e->u.try_expr.expr, name, len);
    case RS_EXPR_METHOD_CALL:
        if (expr_mentions_var(e->u.method_call.receiver, name, len)) return true;
        for (size_t i = 0; i < e->u.method_call.args.count; i++) {
            if (expr_mentions_var(e->u.method_call.args.items[i], name, len)) return true;
        }
        return false;
    case RS_EXPR_CALL:
        for (size_t i = 0; i < e->u.call.args.count; i++) {
            if (expr_mentions_var(e->u.call.args.items[i], name, len)) return true;
        }
        return false;
    default:
        return false;
    }
}

static void borrow_block(RsBorrowCtx *ctx, const RsBlock *blk);

static void join_states(RsBorrowCtx *dst, const RsBorrowCtx *a, const RsBorrowCtx *b, size_t n) {
    for (size_t i = 0; i < n; i++) {
        if (a->slots[i].state == RS_STATE_INIT && b->slots[i].state == RS_STATE_INIT) {
            dst->slots[i].state = RS_STATE_INIT;
        } else if (a->slots[i].state == RS_STATE_MOVED || b->slots[i].state == RS_STATE_MOVED) {
            dst->slots[i].state = RS_STATE_MOVED;
            dst->slots[i].moved_at = a->slots[i].state == RS_STATE_MOVED
                ? a->slots[i].moved_at : b->slots[i].moved_at;
        } else {
            dst->slots[i].state = RS_STATE_UNINIT;
        }
    }
}

static void borrow_expr(RsBorrowCtx *ctx, const RsExpr *e, bool consume) {
    if (!e) return;
    switch (e->kind) {
    case RS_EXPR_INT:
    case RS_EXPR_FLOAT:
    case RS_EXPR_BOOL:
    case RS_EXPR_STR:
    case RS_EXPR_BSTR:
        break;
    case RS_EXPR_VAR:
        check_live(ctx, e->u.var.name, e->u.var.len, e->span);
        if (consume) maybe_move(ctx, e);
        break;
    case RS_EXPR_UNARY:
        borrow_expr(ctx, e->u.unary.operand, false);
        break;
    case RS_EXPR_BINARY:
        borrow_expr(ctx, e->u.binary.lhs, false);
        borrow_expr(ctx, e->u.binary.rhs, false);
        break;
    case RS_EXPR_CAST:
        borrow_expr(ctx, e->u.cast.expr, false);
        break;
    case RS_EXPR_CALL:
        for (size_t i = 0; i < e->u.call.args.count; i++) {
            borrow_expr(ctx, e->u.call.args.items[i], true);
        }
        break;
    case RS_EXPR_PRINTLN:
        for (size_t i = 0; i < e->u.println.args.count; i++) {
            borrow_expr(ctx, e->u.println.args.items[i], false);
        }
        break;
    case RS_EXPR_IF: {
        borrow_expr(ctx, e->u.if_expr.cond, false);
        size_t base = ctx->count;
        RsBorrowCtx then_ctx = *ctx;
        borrow_block(&then_ctx, &e->u.if_expr.then_blk);
        RsBorrowCtx else_ctx = *ctx;
        if (e->u.if_expr.has_else) {
            borrow_block(&else_ctx, &e->u.if_expr.else_blk);
        }
        join_states(ctx, &then_ctx, &else_ctx, base);
        break;
    }
    case RS_EXPR_STRUCT_LIT:
        for (size_t i = 0; i < e->u.struct_lit.field_count; i++) {
            borrow_expr(ctx, e->u.struct_lit.fields[i].value, true);
        }
        break;
    case RS_EXPR_FIELD:
        /* Reading a field borrows the base without moving it. */
        borrow_expr(ctx, e->u.field.base, false);
        break;
    case RS_EXPR_ARRAY_LIT:
        for (size_t i = 0; i < e->u.array_lit.elems.count; i++) {
            borrow_expr(ctx, e->u.array_lit.elems.items[i], true);
        }
        break;
    case RS_EXPR_ARRAY_REPEAT:
        borrow_expr(ctx, e->u.array_repeat.val, false);
        break;
    case RS_EXPR_INDEX:
        borrow_expr(ctx, e->u.index.base, false);
        borrow_expr(ctx, e->u.index.index, false);
        borrow_expr(ctx, e->u.index.hi, false);
        break;
    case RS_EXPR_PATH:
        if (e->u.path.is_call) {
            for (size_t i = 0; i < e->u.path.args.count; i++) {
                borrow_expr(ctx, e->u.path.args.items[i], true);
            }
        }
        break;
    case RS_EXPR_MATCH: {
        borrow_expr(ctx, e->u.match_expr.subject, false);
        size_t base = ctx->count;
        RsBorrowCtx merged = *ctx;
        for (size_t i = 0; i < e->u.match_expr.arm_count; i++) {
            const RsMatchArm *arm = &e->u.match_expr.arms[i];
            RsBorrowCtx arm_ctx = *ctx;
            if (arm->guard) borrow_expr(&arm_ctx, arm->guard, false);
            borrow_expr(&arm_ctx, arm->body, consume);
            if (i == 0) merged = arm_ctx;
            else join_states(&merged, &merged, &arm_ctx, base);
        }
        if (e->u.match_expr.arm_count > 0) {
            for (size_t i = 0; i < base; i++) ctx->slots[i] = merged.slots[i];
        }
        break;
    }
    case RS_EXPR_METHOD_CALL: {
        const RsExpr *recv = e->u.method_call.receiver;
        const char *tname = NULL;
        size_t tlen = 0;
        if (recv->type == RS_TY_STRUCT && recv->struct_id >= 0 &&
            (size_t)recv->struct_id < ctx->mod->struct_count) {
            tname = ctx->mod->structs[recv->struct_id].name;
            tlen = ctx->mod->structs[recv->struct_id].name_len;
        } else if (recv->type == RS_TY_ENUM && recv->struct_id >= 0 &&
                   (size_t)recv->struct_id < ctx->mod->enum_count) {
            tname = ctx->mod->enums[recv->struct_id].name;
            tlen = ctx->mod->enums[recv->struct_id].name_len;
        }
        bool need_mut = false;
        bool is_ref = e->u.method_call.recv_is_ref;
        if (tname) {
            char mangled[192];
            size_t ctlen = tlen < 80 ? tlen : 80;
            size_t mlen = e->u.method_call.name_len < 80 ? e->u.method_call.name_len : 80;
            memcpy(mangled, tname, ctlen);
            mangled[ctlen] = '_';
            mangled[ctlen + 1] = '_';
            memcpy(mangled + ctlen + 2, e->u.method_call.name, mlen);
            const RsFn *fn = find_fn(ctx->mod, mangled, ctlen + 2 + mlen);
            if (fn && fn->param_count > 0) {
                is_ref = fn->params[0].is_ref;
                need_mut = fn->params[0].is_ref && fn->params[0].is_mut;
            }
        }
        if (need_mut && recv->kind == RS_EXPR_VAR) {
            RsBorrowSlot *s = find_slot(ctx, recv->u.var.name, recv->u.var.len);
            if (s && !s->is_mut) {
                cf_micro_diag_error_at(e->span.line, e->span.col,
                                       "cannot borrow immutable variable '%.*s' as mutable",
                                       (int)recv->u.var.len, recv->u.var.name);
            }
            for (size_t i = 0; i < e->u.method_call.args.count; i++) {
                const RsExpr *arg = e->u.method_call.args.items[i];
                if (expr_mentions_var(arg, recv->u.var.name, recv->u.var.len)) {
                    cf_micro_diag_error_at(arg->span.line, arg->span.col,
                                           "cannot borrow '%.*s' as mutable because it is also borrowed in argument",
                                           (int)recv->u.var.len, recv->u.var.name);
                }
            }
        }
        borrow_expr(ctx, recv, !is_ref);
        for (size_t i = 0; i < e->u.method_call.args.count; i++) {
            borrow_expr(ctx, e->u.method_call.args.items[i], true);
        }
        break;
    }
    case RS_EXPR_TUPLE_LIT:
        for (size_t i = 0; i < e->u.tuple_lit.elems.count; i++) {
            borrow_expr(ctx, e->u.tuple_lit.elems.items[i], true);
        }
        break;
    case RS_EXPR_TUPLE_INDEX:
        borrow_expr(ctx, e->u.tuple_index.base, false);
        break;
    case RS_EXPR_BORROW:
        borrow_expr(ctx, e->u.borrow.expr, false);
        break;
    case RS_EXPR_TRY:
        borrow_expr(ctx, e->u.try_expr.expr, true);
        break;
    case RS_EXPR_ASSERT:
        borrow_expr(ctx, e->u.assert_expr.cond, false);
        break;
    case RS_EXPR_SIZEOF:
        break;
    }
}

static void borrow_stmt(RsBorrowCtx *ctx, const RsStmt *s) {
    switch (s->kind) {
    case RS_STMT_LET:
        if (s->u.let_s.init) {
            borrow_expr(ctx, s->u.let_s.init, true);
            push_slot(ctx, s->u.let_s.name, s->u.let_s.name_len,
                      s->u.let_s.is_mut, s->u.let_s.type, RS_STATE_INIT);
        } else {
            push_slot(ctx, s->u.let_s.name, s->u.let_s.name_len,
                      s->u.let_s.is_mut, s->u.let_s.type, RS_STATE_UNINIT);
        }
        break;
    case RS_STMT_ASSIGN: {
        borrow_expr(ctx, s->u.assign_s.value, true);
        if (s->u.assign_s.is_deref) {
            borrow_expr(ctx, s->u.assign_s.deref_target, false);
            break;
        }
        if (s->u.assign_s.index) borrow_expr(ctx, s->u.assign_s.index, false);
        RsBorrowSlot *slot = find_slot(ctx, s->u.assign_s.name, s->u.assign_s.name_len);
        if (!slot) break;
        if (s->u.assign_s.field || s->u.assign_s.index || s->u.assign_s.op != RS_ASSIGN_EQ) {
            check_live(ctx, s->u.assign_s.name, s->u.assign_s.name_len, s->span);
        } else {
            if (!slot->is_mut && slot->state != RS_STATE_UNINIT) {
                cf_micro_diag_error_at(s->span.line, s->span.col,
                                       "cannot assign to immutable variable '%.*s'",
                                       (int)s->u.assign_s.name_len, s->u.assign_s.name);
            }
            /* Plain assignment initializes/re-initializes the binding. */
            slot->state = RS_STATE_INIT;
        }
        break;
    }
    case RS_STMT_EXPR:
        borrow_expr(ctx, s->u.expr, false);
        break;
    case RS_STMT_RETURN:
        if (s->u.ret_expr) borrow_expr(ctx, s->u.ret_expr, true);
        break;
    case RS_STMT_IF: {
        borrow_expr(ctx, s->u.if_s.cond, false);
        size_t base = ctx->count;
        RsBorrowCtx then_ctx = *ctx;
        borrow_block(&then_ctx, &s->u.if_s.then_blk);
        RsBorrowCtx else_ctx = *ctx;
        if (s->u.if_s.has_else) {
            borrow_block(&else_ctx, &s->u.if_s.else_blk);
        }
        join_states(ctx, &then_ctx, &else_ctx, base);
        break;
    }
    case RS_STMT_WHILE: {
        borrow_expr(ctx, s->u.while_s.cond, false);
        size_t base = ctx->count;
        RsBorrowCtx body_ctx = *ctx;
        borrow_block(&body_ctx, &s->u.while_s.body);
        join_states(ctx, ctx, &body_ctx, base);
        break;
    }
    case RS_STMT_FOR: {
        borrow_expr(ctx, s->u.for_s.start, false);
        borrow_expr(ctx, s->u.for_s.end, false);
        size_t base = ctx->count;
        RsBorrowCtx body_ctx = *ctx;
        push_slot(&body_ctx, s->u.for_s.var, s->u.for_s.var_len, false, RS_TY_I64, RS_STATE_INIT);
        borrow_block(&body_ctx, &s->u.for_s.body);
        join_states(ctx, ctx, &body_ctx, base);
        break;
    }
    case RS_STMT_LOOP: {
        size_t base = ctx->count;
        RsBorrowCtx body_ctx = *ctx;
        borrow_block(&body_ctx, &s->u.loop_s.body);
        join_states(ctx, ctx, &body_ctx, base);
        break;
    }
    case RS_STMT_BLOCK:
        borrow_block(ctx, &s->u.block_s);
        break;
    case RS_STMT_BREAK:
    case RS_STMT_CONTINUE:
        break;
    }
}

static void borrow_block(RsBorrowCtx *ctx, const RsBlock *blk) {
    size_t saved = ctx->count;
    for (size_t i = 0; i < blk->count; i++) {
        borrow_stmt(ctx, blk->items[i]);
    }
    if (blk->tail) {
        borrow_expr(ctx, blk->tail, false);
    }
    ctx->count = saved;
}

void rs_borrow_check_module(RsModule *mod) {
    for (size_t i = 0; i < mod->fn_count; i++) {
        const RsFn *fn = &mod->fns[i];
        RsBorrowCtx ctx;
        memset(&ctx, 0, sizeof(ctx));
        ctx.mod = mod;
        for (size_t j = 0; j < fn->param_count; j++) {
            const RsParam *p = &fn->params[j];
            push_slot(&ctx, p->name, p->name_len, p->is_mut, p->type, RS_STATE_INIT);
        }
        borrow_block(&ctx, &fn->body);
    }
}
