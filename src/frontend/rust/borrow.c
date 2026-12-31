#include "internal.h"
#include "diag.h"
#include "driver.h"
#include <string.h>
#include <stdlib.h>
#include <stdio.h>

typedef enum {
    RS_STATE_UNINIT = 0,
    RS_STATE_INIT   = 1,
    RS_STATE_MOVED  = 2
} RsInitState;

typedef struct {
    bool is_mut;
    bool is_copy;
    bool indirect_mut;
    RsInitState state;
    int shared_loans;
    int mut_loans;
    int depth;
} RsBorrowSlot;

static const char *s_borrow_fn = "";
static RsFn *s_borrow_cur_fn;
typedef struct {
    const RsModule *mod;
    RsBorrowSlot slots[256];
    size_t count;
    bool terminated;
    int depth;
} RsBorrowCtx;

/* Use the checker's binding indices for both the live-state table and
 * alias checks. Only the small state table is copied at branch points. */
/* Whether values of this type are Copy: structs need a Copy derive,
 * enums/tuples need every payload/element to be Copy. (Option<T>
 * holding a non-Copy T must move, not copy, or drop counts double.) */
static bool borrow_type_is_copy(const RsModule *mod, RsTypeKind ty, int sid,
                                int depth) {

    if (!mod || depth > 8 || rs_type_is_unresolved(ty)) return true;

    if (ty == RS_TY_STRUCT) {

        if (sid < 0 || (size_t)sid >= mod->struct_count) return false;

        return mod->structs[sid].derive_copy;

    }

    if (ty == RS_TY_ENUM) {

        if (sid < 0 || (size_t)sid >= mod->enum_count) return true;

        const RsEnumDef *ed = &mod->enums[sid];

        for (size_t vi = 0; vi < ed->variant_count; vi++) {

            const RsEnumVariant *ev = &ed->variants[vi];

            if (!ev->has_payload) continue;

            if (ev->payload_type_param) continue;

            if (ev->is_struct_variant) {

                for (size_t fi = 0; fi < ev->field_count; fi++)
                    if (!borrow_type_is_copy(mod, ev->fields[fi].type,
                                             ev->fields[fi].struct_id,
                                             depth + 1))
                        return false;

            } else if (!borrow_type_is_copy(mod, ev->payload_type,
                                            ev->payload_struct_id,
                                            depth + 1))
                return false;

        }

        return true;

    }

    if (ty == RS_TY_TUPLE) {

        if (sid < 0 || (size_t)sid >= mod->tuple_count) return true;

        const RsTupleDef *td = &mod->tuples[sid];

        for (size_t ti = 0; ti < td->count; ti++)
            if (!borrow_type_is_copy(mod, td->types[ti], td->struct_ids[ti],
                                     depth + 1))
                return false;

        return true;

    }

    return true;

}



static void push_slot_full(RsBorrowCtx *ctx, bool is_mut, RsTypeKind ty, int sid,
                           RsInitState state) {
    if (ctx->count >= sizeof(ctx->slots) / sizeof(ctx->slots[0]))
        cf_micro_diag_error_at(0, 0, "too many local bindings in scope");
    bool indirect = rs_type_is_unresolved(ty);
    if (ty == RS_TY_PTR && ctx->mod && sid >= 0 &&
        (size_t)sid < ctx->mod->ptr_count)
        indirect = ctx->mod->ptrs[sid].is_mut;
    else if (ty == RS_TY_SLICE && ctx->mod && sid >= 0 &&
             (size_t)sid < ctx->mod->slice_count)
        indirect = ctx->mod->slices[sid].is_mut;
    bool is_copy = ty != RS_TY_STRUCT;
    if ((ty == RS_TY_STRUCT || ty == RS_TY_ENUM || ty == RS_TY_TUPLE) &&
        ctx->mod)
        is_copy = borrow_type_is_copy(ctx->mod, ty, sid, 0);
    ctx->slots[ctx->count++] = (RsBorrowSlot){
        .is_mut = is_mut, .is_copy = is_copy,
        .indirect_mut = indirect, .state = state,
        .depth = ctx->depth
    };
}

static void push_slot(RsBorrowCtx *ctx, bool is_mut, RsTypeKind ty, RsInitState state) {
    push_slot_full(ctx, is_mut, ty, -1, state);
}

static void check_live(const RsBorrowSlot *s, const char *name, size_t len, RsSpan span) {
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

static bool borrow_root_var(const RsExpr *e, const RsExpr **out) {
    while (e && (e->kind == RS_EXPR_INDEX || e->kind == RS_EXPR_FIELD ||
                 e->kind == RS_EXPR_TUPLE_INDEX))
        e = e->kind == RS_EXPR_INDEX ? e->u.index.base
            : e->kind == RS_EXPR_FIELD ? e->u.field.base
                                       : e->u.tuple_index.base;
    if (e && e->kind == RS_EXPR_VAR && !e->constant &&
        e->binding != (unsigned)-1) {
        if (out) *out = e;
        return true;
    }
    return false;
}

static void borrow_add_loan(RsBorrowCtx *ctx, const RsExpr *borrow, RsSpan span) {
    if (!borrow || borrow->kind != RS_EXPR_BORROW) return;
    /* Track whole-variable loans; disjoint field borrows are handled
     * conservatively as independent places. */
    if (borrow->u.borrow.expr->kind != RS_EXPR_VAR) return;
    const RsExpr *base = NULL;
    if (!borrow_root_var(borrow->u.borrow.expr, &base)) return;
    if (base->binding >= ctx->count) return;
    /* Ignore borrows of function items / explicitly recognized constants. */
    for (size_t fi = 0; fi < ctx->mod->fn_count; fi++) {
        if (rs_slice_eq(ctx->mod->fns[fi].name, ctx->mod->fns[fi].name_len,
                        base->u.var.name, base->u.var.len))
            return;
    }
    RsBorrowSlot *slot = &ctx->slots[base->binding];
    /* Keep scalar/Copy borrows permissive: existing generic code and
     * shims take overlapping scalar references. */
    if (slot->is_copy) return;
    if (borrow->u.borrow.is_mut) {
        if (slot->mut_loans > 0 || slot->shared_loans > 0)
            cf_micro_diag_error_at(span.line, span.col,
                                   "cannot borrow '%.*s' as mutable because it is also borrowed",
                                   (int)base->u.var.len, base->u.var.name);
        slot->mut_loans++;
    } else {
        if (slot->mut_loans > 0)
            cf_micro_diag_error_at(span.line, span.col,
                                   "cannot borrow '%.*s' as immutable because it is also borrowed as mutable",
                                   (int)base->u.var.len, base->u.var.name);
        slot->shared_loans++;
    }
}

static void borrow_record_value(RsBorrowCtx *ctx, const RsExpr *e) {
    if (!e) return;
    if (e->kind == RS_EXPR_BORROW) {
        borrow_add_loan(ctx, e, e->span);
        return;
    }
    if (e->kind == RS_EXPR_TUPLE_LIT) {
        for (size_t i = 0; i < e->u.tuple_lit.elems.count; i++)
            borrow_record_value(ctx, e->u.tuple_lit.elems.items[i]);
        return;
    }
    if (e->kind == RS_EXPR_ARRAY_LIT) {
        for (size_t i = 0; i < e->u.array_lit.elems.count; i++)
            borrow_record_value(ctx, e->u.array_lit.elems.items[i]);
        return;
    }
    if (e->kind == RS_EXPR_STRUCT_LIT) {
        for (size_t i = 0; i < e->u.struct_lit.field_count; i++)
            borrow_record_value(ctx, e->u.struct_lit.fields[i].value);
        return;
    }
    if (e->kind == RS_EXPR_VEC_LIT && !e->u.vec_lit.is_repeat) {
        for (size_t i = 0; i < e->u.vec_lit.elems.count; i++)
            borrow_record_value(ctx, e->u.vec_lit.elems.items[i]);
        return;
    }
    if (e->kind == RS_EXPR_IF) {
        borrow_record_value(ctx, e->u.if_expr.then_blk.tail);
        if (e->u.if_expr.has_else)
            borrow_record_value(ctx, e->u.if_expr.else_blk.tail);
        return;
    }
    if (e->kind == RS_EXPR_MATCH) {
        for (size_t i = 0; i < e->u.match_expr.arm_count; i++)
            borrow_record_value(ctx, e->u.match_expr.arms[i].body);
        return;
    }
    /* Enum constructors (Some/Ok/Err) store their payload. */
    if (e->kind == RS_EXPR_PATH && e->u.path.is_call &&
        e->u.path.member && e->u.path.args.count == 1 &&
        (rs_slice_eq(e->u.path.member, e->u.path.member_len, "Some", 4) ||
         rs_slice_eq(e->u.path.member, e->u.path.member_len, "Ok", 2) ||
         rs_slice_eq(e->u.path.member, e->u.path.member_len, "Err", 3)))
        borrow_record_value(ctx, e->u.path.args.items[0]);
}

static bool expr_mentions_var(const RsExpr *e, unsigned binding) {
    if (!e) return false;
    switch (e->kind) {
    case RS_EXPR_VAR:
        return !e->constant && e->binding == binding;
    case RS_EXPR_UNARY:
        return expr_mentions_var(e->u.unary.operand, binding);
    case RS_EXPR_BINARY:
        return expr_mentions_var(e->u.binary.lhs, binding) ||
               expr_mentions_var(e->u.binary.rhs, binding);
    case RS_EXPR_CAST:
        return expr_mentions_var(e->u.cast.expr, binding);
    case RS_EXPR_RANGE:
        return expr_mentions_var(e->u.range_expr.lo, binding) ||
               expr_mentions_var(e->u.range_expr.hi, binding);
    case RS_EXPR_FIELD:
        return expr_mentions_var(e->u.field.base, binding);
    case RS_EXPR_TUPLE_INDEX:
        return expr_mentions_var(e->u.tuple_index.base, binding);
    case RS_EXPR_INDEX:
        return expr_mentions_var(e->u.index.base, binding) ||
               expr_mentions_var(e->u.index.index, binding) ||
               expr_mentions_var(e->u.index.hi, binding);
    case RS_EXPR_BORROW:
        return expr_mentions_var(e->u.borrow.expr, binding);
    case RS_EXPR_AWAIT:
        return expr_mentions_var(e->u.await_expr.expr, binding);
    case RS_EXPR_TRY:
        return expr_mentions_var(e->u.try_expr.expr, binding);
    case RS_EXPR_METHOD_CALL:
        if (expr_mentions_var(e->u.method_call.receiver, binding)) return true;
        for (size_t i = 0; i < e->u.method_call.args.count; i++) {
            if (expr_mentions_var(e->u.method_call.args.items[i], binding)) return true;
        }
        return false;
    case RS_EXPR_CALL:
        if (expr_mentions_var(e->u.call.callee_expr, binding)) return true;
        for (size_t i = 0; i < e->u.call.args.count; i++) {
            if (expr_mentions_var(e->u.call.args.items[i], binding)) return true;
        }
        return false;
    default:
        return false;
    }
}

static bool expr_conflicts_receiver_borrow(const RsExpr *e, unsigned binding,
                                           const char *rname, size_t rlen) {
    if (!e) return false;
    switch (e->kind) {
    case RS_EXPR_VAR:
        return !e->constant && e->binding == binding &&
               rs_slice_eq(e->u.var.name, e->u.var.len, rname, rlen);
    case RS_EXPR_BORROW:
        return e->u.borrow.is_mut &&
               expr_mentions_var(e->u.borrow.expr, binding);
    case RS_EXPR_CALL:
        for (size_t i = 0; i < e->u.call.args.count; i++)
            if (expr_conflicts_receiver_borrow(e->u.call.args.items[i], binding,
                                               rname, rlen))
                return true;
        return false;
    case RS_EXPR_METHOD_CALL:
        for (size_t i = 0; i < e->u.method_call.args.count; i++)
            if (expr_conflicts_receiver_borrow(e->u.method_call.args.items[i],
                                               binding, rname, rlen))
                return true;
        return false;
    case RS_EXPR_BINARY:
        return expr_conflicts_receiver_borrow(e->u.binary.lhs, binding, rname, rlen) ||
               expr_conflicts_receiver_borrow(e->u.binary.rhs, binding, rname, rlen);
    case RS_EXPR_UNARY:
        return expr_conflicts_receiver_borrow(e->u.unary.operand, binding, rname, rlen);
    case RS_EXPR_CAST:
        return expr_conflicts_receiver_borrow(e->u.cast.expr, binding, rname, rlen);
    case RS_EXPR_RANGE:
        return expr_conflicts_receiver_borrow(e->u.range_expr.lo, binding, rname, rlen) ||
               expr_conflicts_receiver_borrow(e->u.range_expr.hi, binding, rname, rlen);
    case RS_EXPR_IF:
        return expr_conflicts_receiver_borrow(e->u.if_expr.cond, binding, rname, rlen);
    case RS_EXPR_TRY:
        return expr_conflicts_receiver_borrow(e->u.try_expr.expr, binding, rname, rlen);
    default:
        return false;
    }
}

static void pattern_bind_slots(RsBorrowCtx *ctx, const RsExpr *lo,
                               bool is_mut) {
    if (!lo) return;
    if (lo->kind == RS_EXPR_BORROW) {
        pattern_bind_slots(ctx, lo->u.borrow.expr, is_mut || lo->u.borrow.is_mut);
        return;
    }
    if (lo->kind == RS_EXPR_BINARY) {
        pattern_bind_slots(ctx, lo->u.binary.lhs, is_mut);
        pattern_bind_slots(ctx, lo->u.binary.rhs, is_mut);
        return;
    }
    if (lo->kind == RS_EXPR_AT_PATTERN) {
        const char *nm = lo->u.at_pattern.name;
        size_t nl = lo->u.at_pattern.name_len;
        if (!(nl == 1 && nm[0] == '_'))
            push_slot(ctx, is_mut || lo->u.at_pattern.is_mut,
                      RS_TY_INFER, RS_STATE_INIT);
        pattern_bind_slots(ctx, lo->u.at_pattern.subpat,
                           is_mut || lo->u.at_pattern.is_mut);
        return;
    }
    if (lo->kind == RS_EXPR_VAR) {
        if (!(lo->u.var.len == 1 && lo->u.var.name[0] == '_'))
            push_slot(ctx, is_mut || lo->binding_mut,
                      lo->binding_ref ? RS_TY_PTR : RS_TY_INFER, RS_STATE_INIT);
        return;
    }
    if (lo->kind == RS_EXPR_PATH) {
        if (lo->u.path.is_struct_lit) {
            for (size_t k = 0; k < lo->u.path.field_count; k++)
                pattern_bind_slots(ctx, lo->u.path.fields[k].value, is_mut);
        } else if (lo->u.path.is_call) {
            for (size_t k = 0; k < lo->u.path.args.count; k++)
                pattern_bind_slots(ctx, lo->u.path.args.items[k], is_mut);
        }
        return;
    }
    if (lo->kind == RS_EXPR_STRUCT_LIT) {
        for (size_t k = 0; k < lo->u.struct_lit.field_count; k++)
            pattern_bind_slots(ctx, lo->u.struct_lit.fields[k].value, is_mut);
        return;
    }
    if (lo->kind == RS_EXPR_TUPLE_LIT) {
        for (size_t k = 0; k < lo->u.tuple_lit.elems.count; k++)
            pattern_bind_slots(ctx, lo->u.tuple_lit.elems.items[k], is_mut);
        return;
    }
    if (lo->kind == RS_EXPR_ARRAY_LIT) {
        for (size_t k = 0; k < lo->u.array_lit.elems.count; k++)
            pattern_bind_slots(ctx, lo->u.array_lit.elems.items[k], is_mut);
    }
    if (lo->kind == RS_EXPR_VEC_LIT && !lo->u.vec_lit.is_repeat) {
        for (size_t k = 0; k < lo->u.vec_lit.elems.count; k++)
            pattern_bind_slots(ctx, lo->u.vec_lit.elems.items[k], is_mut);
    }
}

static void borrow_block(RsBorrowCtx *ctx, const RsBlock *blk, bool consume);

static void copy_slot_states(RsBorrowCtx *dst, const RsBorrowCtx *src, size_t n) {
    for (size_t i = 0; i < n && i < 256; i++)
        dst->slots[i].state = src->slots[i].state;
}

static void join_states(RsBorrowCtx *dst, const RsBorrowCtx *a, const RsBorrowCtx *b, size_t n) {
    /* One path may terminate via return/break/continue; only reachable paths
     * contribute to the joined state. */
    if (a->terminated || b->terminated) {
        if (a->terminated && b->terminated) {
            copy_slot_states(dst, a, n);
            dst->terminated = true;
        } else {
            const RsBorrowCtx *live = a->terminated ? b : a;
            copy_slot_states(dst, live, n);
            dst->terminated = false;
        }
        return;
    }
    RsBorrowCtx a_copy = *a;
    const RsBorrowCtx *src_a = &a_copy;
    for (size_t i = 0; i < n; i++) {
        if (src_a->slots[i].state == RS_STATE_INIT && b->slots[i].state == RS_STATE_INIT) {
            dst->slots[i].state = RS_STATE_INIT;
        } else if (src_a->slots[i].state == RS_STATE_MOVED || b->slots[i].state == RS_STATE_MOVED) {
            dst->slots[i].state = RS_STATE_MOVED;
        } else {
            dst->slots[i].state = RS_STATE_UNINIT;
        }
    }
    dst->terminated = false;
}

static void borrow_expr(RsBorrowCtx *ctx, RsExpr *e, bool consume) {
    if (!e) return;
    switch (e->kind) {
    case RS_EXPR_INT:
    case RS_EXPR_FLOAT:
    case RS_EXPR_BOOL:
    case RS_EXPR_STR:
    case RS_EXPR_BSTR:
    case RS_EXPR_DEFAULT:
        break;
    case RS_EXPR_AT_PATTERN:
        borrow_expr(ctx, e->u.at_pattern.subpat, false);
        break;
    case RS_EXPR_VAR: {
        if (e->constant) break;
        bool is_fn = false;
        for (size_t fi = 0; fi < ctx->mod->fn_count; fi++) {
            if (rs_slice_eq(ctx->mod->fns[fi].name, ctx->mod->fns[fi].name_len, e->u.var.name, e->u.var.len)) {
                is_fn = true;
                break;
            }
        }
        if (is_fn) break;
        if (e->binding == (unsigned)-1) break;
        if (RS_STR_PREFIX_GT(e->u.var.name, e->u.var.len, "_rs_m"))
            break;
        RsBorrowSlot *slot = &ctx->slots[e->binding];
        check_live(slot, e->u.var.name, e->u.var.len, e->span);
        if (consume && !slot->is_copy) {
            e->moves = true;
            slot->state = RS_STATE_MOVED;
            /* A by-value closure capture moved out of the body makes
             * the closure FnOnce: calling it consumes the closure
             * value, whose capture fields must not drop again. */
            if (s_borrow_cur_fn && s_borrow_cur_fn->closure_cap_count > 0 &&
                e->binding < s_borrow_cur_fn->param_count &&
                e->binding >= s_borrow_cur_fn->param_count -
                                  s_borrow_cur_fn->closure_cap_count &&
                !s_borrow_cur_fn->params[e->binding].is_ref)
                s_borrow_cur_fn->closure_moves_capture = true;
        }
        break;
    }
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
    case RS_EXPR_RANGE:
        borrow_expr(ctx, e->u.range_expr.lo, false);
        borrow_expr(ctx, e->u.range_expr.hi, false);
        break;
    case RS_EXPR_CALL: {
        size_t cap_count = 0;
        size_t call_arity = 0;
        if (e->callee && e->callee->closure_cap_count > 0) {
            cap_count = e->callee->closure_cap_count;
            if (e->callee->param_count >= cap_count)
                call_arity = e->callee->param_count - cap_count;
        }
        for (size_t i = 0; i < e->u.call.args.count; i++) {
            bool consume_arg = !(cap_count > 0 && i >= call_arity);
            /* write! borrows its writer mutably; it is not moved. */
            if (i == 0 && RS_STR_EQ(e->u.call.name, e->u.call.name_len, "__cf_write_fmt"))
                consume_arg = false;
            if (e->callee && i < e->callee->param_count &&
                (e->callee->params[i].is_ref ||
                 e->callee->params[i].is_closure_capture))
                consume_arg = false;
            borrow_expr(ctx, e->u.call.args.items[i], consume_arg);
        }
        if (e->u.call.callee_expr)
            borrow_expr(ctx, e->u.call.callee_expr,
                        e->callee && e->callee->closure_moves_capture);
        if ((e->callee && e->callee->ret_never) ||
            (!e->callee && e->u.call.name &&
             memmem(e->u.call.name, e->u.call.name_len, "panic", 5)))
            ctx->terminated = true;
        break;
    }
    case RS_EXPR_PRINTLN:
        for (size_t i = 0; i < e->u.println.args.count; i++) {
            borrow_expr(ctx, e->u.println.args.items[i], false);
        }
        break;
    case RS_EXPR_IF: {
        if (e->u.if_expr.cond && e->u.if_expr.cond->kind == RS_EXPR_BOOL) {
            if (e->u.if_expr.cond->u.bool_val)
                borrow_block(ctx, &e->u.if_expr.then_blk, consume);
            else if (e->u.if_expr.has_else)
                borrow_block(ctx, &e->u.if_expr.else_blk, consume);
            break;
        }
        borrow_expr(ctx, e->u.if_expr.cond, false);
        size_t base = ctx->count;
        RsBorrowCtx then_ctx = *ctx;
        borrow_block(&then_ctx, &e->u.if_expr.then_blk, consume);
        RsBorrowCtx else_ctx = *ctx;
        if (e->u.if_expr.has_else) {
            borrow_block(&else_ctx, &e->u.if_expr.else_blk, consume);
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
    case RS_EXPR_VEC_LIT:
        if (e->u.vec_lit.is_repeat) {
            borrow_expr(ctx, e->u.vec_lit.repeat_val, false);
            borrow_expr(ctx, e->u.vec_lit.repeat_count, false);
        } else {
            for (size_t i = 0; i < e->u.vec_lit.elems.count; i++)
                borrow_expr(ctx, e->u.vec_lit.elems.items[i], true);
        }
        break;
    case RS_EXPR_INDEX:
        borrow_expr(ctx, e->u.index.base, false);
        borrow_expr(ctx, e->u.index.index, false);
        borrow_expr(ctx, e->u.index.hi, false);
        break;
    case RS_EXPR_PATH:
        if (e->u.path.is_call) {
            bool file_open_call = false;
            if (e->u.path.type_name &&
                (rs_slice_eq(e->u.path.member, e->u.path.member_len, "open", 4) ||
                 rs_slice_eq(e->u.path.member, e->u.path.member_len, "create", 6))) {
                const char *tn = e->u.path.type_name;
                size_t tl = e->u.path.type_len;
                if (tl >= 4 && memcmp(tn + tl - 4, "File", 4) == 0 &&
                    (tl == 4 || (tn[tl - 5] == '_' && tn[tl - 6] == '_')))
                    file_open_call = true;
            }
            for (size_t i = 0; i < e->u.path.args.count; i++) {
                bool consume_arg = !file_open_call;
                if (e->callee && i < e->callee->param_count &&
                    (e->callee->params[i].is_ref ||
                     e->callee->params[i].is_closure_capture))
                    consume_arg = false;
                borrow_expr(ctx, e->u.path.args.items[i], consume_arg);
            }
        }
        if (e->u.path.is_struct_lit) {
            for (size_t i = 0; i < e->u.path.field_count; i++) {
                borrow_expr(ctx, e->u.path.fields[i].value, true);
            }
        }
        if (e->callee && e->callee->ret_never) ctx->terminated = true;
        break;
    case RS_EXPR_MATCH: {
        const RsExpr *subject = e->u.match_expr.subject;
        const RsExpr *subject_base = subject;
        while (subject_base && subject_base->kind == RS_EXPR_UNARY &&
               subject_base->u.unary.op == RS_UN_DEREF)
            subject_base = subject_base->u.unary.operand;
        bool subject_mut_ref = subject_base &&
            ((subject_base->kind == RS_EXPR_BORROW &&
              subject_base->u.borrow.is_mut) ||
             (subject_base->type == RS_TY_PTR && subject_base->struct_id >= 0 &&
              (size_t)subject_base->struct_id < ctx->mod->ptr_count &&
              ctx->mod->ptrs[subject_base->struct_id].is_mut) ||
             (subject_base->kind == RS_EXPR_METHOD_CALL &&
              ((RS_STR_SUFFIX(subject_base->u.method_call.name, subject_base->u.method_call.name_len, "_mut")) ||
               (RS_STR_EQ(subject_base->u.method_call.name, subject_base->u.method_call.name_len, "lock")) ||
               (RS_STR_EQ(subject_base->u.method_call.name, subject_base->u.method_call.name_len, "try_lock")))) ||
             (subject_base->kind == RS_EXPR_VAR &&
              subject_base->binding < ctx->count &&
              ctx->slots[subject_base->binding].is_mut));
        if (subject_mut_ref) RS_SHIM(RS_SHIM_BORROW_MATCH_ERGONOMICS, subject->span);
        borrow_expr(ctx, e->u.match_expr.subject, false);
        size_t base = ctx->count;
        RsBorrowCtx merged = *ctx;
        for (size_t i = 0; i < e->u.match_expr.arm_count; i++) {
            const RsMatchArm *arm = &e->u.match_expr.arms[i];
            RsBorrowCtx arm_ctx = *ctx;
            /* Pattern bindings shadow outer names for the guard and body.
             * Matching through a mutable reference makes the bound inner
             * value usable mutably (match ergonomics). */
            for (size_t j = 0; j < arm->pat_count; j++) {
                const RsMatchPat *pat = &arm->pats[j];
                if (pat->bind_name) {
                    RsTypeKind bty = RS_TY_INFER;
                    int bsid = -1;
                    if (subject->type == RS_TY_ENUM && subject->struct_id >= 0 &&
                        (size_t)subject->struct_id < ctx->mod->enum_count &&
                        pat->lo && pat->lo->kind == RS_EXPR_PATH) {
                        const RsEnumDef *sed = &ctx->mod->enums[subject->struct_id];
                        int vid = rs_find_enum_variant(sed,
                                                       pat->lo->u.path.member,
                                                       pat->lo->u.path.member_len);
                        if (vid >= 0) {
                            bty = sed->variants[vid].payload_type;
                            bsid = sed->variants[vid].payload_struct_id;
                        }
                    }
                    if (pat->bind_ref || e->u.match_expr.subject_ref) {
                        push_slot_full(&arm_ctx, subject_mut_ref || pat->bind_mut,
                                       RS_TY_PTR, -1, RS_STATE_INIT);
                    } else {
                        push_slot_full(&arm_ctx, subject_mut_ref || pat->bind_mut,
                                       bty, bsid, RS_STATE_INIT);
                    }
                } else {
                    pattern_bind_slots(&arm_ctx, pat->lo, subject_mut_ref);
                }
                if (pat->rest_name) push_slot(&arm_ctx, false, RS_TY_SLICE, RS_STATE_INIT);
            }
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
        RsExpr *recv = e->u.method_call.receiver;
        bool is_ref = e->u.method_call.recv_is_ref;
        bool need_mut = is_ref && e->callee && e->callee->params[0].is_mut;
        if (need_mut && recv->kind == RS_EXPR_VAR && !recv->rvalue_temp) {
            bool recv_mut_ptr = (recv->type == RS_TY_PTR && recv->struct_id >= 0 &&
                                 (size_t)recv->struct_id < ctx->mod->ptr_count &&
                                 ctx->mod->ptrs[recv->struct_id].is_mut);
            if (!recv_mut_ptr && (recv->constant || !ctx->slots[recv->binding].is_mut)) {
                cf_micro_diag_error_at(e->span.line, e->span.col,
                                       "cannot borrow immutable variable '%.*s' as mutable (fn=%s type=%d/%d is_mut=%d ptr_mut=%d)",
                                       (int)recv->u.var.len, recv->u.var.name,
                                       s_borrow_fn ? s_borrow_fn : "",
                                       (int)recv->type, recv->struct_id,
                                       recv->binding < ctx->count ?
                                           (int)ctx->slots[recv->binding].is_mut : -1,
                                       recv->type == RS_TY_PTR && recv->struct_id >= 0 &&
                                       (size_t)recv->struct_id < ctx->mod->ptr_count ?
                                           (int)ctx->mod->ptrs[recv->struct_id].is_mut : -1);
            }
            for (size_t i = 0; i < e->u.method_call.args.count; i++) {
                const RsExpr *arg = e->u.method_call.args.items[i];
                if (expr_conflicts_receiver_borrow(arg, recv->binding,
                                                   recv->u.var.name,
                                                   recv->u.var.len)) {
                    cf_micro_diag_error_at(arg->span.line, arg->span.col,
                                           "cannot borrow '%.*s' as mutable because it is also borrowed in argument",
                                           (int)recv->u.var.len, recv->u.var.name);
                }
            }
        }
        borrow_expr(ctx, recv, !is_ref);
        for (size_t i = 0; i < e->u.method_call.args.count; i++) {
            bool consume_arg = true;
            if (e->callee && i + 1 < e->callee->param_count &&
                (e->callee->params[i + 1].is_ref ||
                 e->callee->params[i + 1].is_closure_capture))
                consume_arg = false;
            borrow_expr(ctx, e->u.method_call.args.items[i], consume_arg);
        }
        if (e->callee && e->callee->ret_never) ctx->terminated = true;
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
    case RS_EXPR_BORROW: {
        const RsExpr *base = e->u.borrow.expr;
        while (base->kind == RS_EXPR_INDEX || base->kind == RS_EXPR_FIELD)
            base = base->kind == RS_EXPR_INDEX ? base->u.index.base : base->u.field.base;
        bool base_is_fn = false;
        if (base->kind == RS_EXPR_VAR) {
            for (size_t fi = 0; fi < ctx->mod->fn_count; fi++) {
                if (rs_slice_eq(ctx->mod->fns[fi].name, ctx->mod->fns[fi].name_len, base->u.var.name, base->u.var.len)) {
                    base_is_fn = true;
                    break;
                }
            }
        }
        if (e->u.borrow.is_mut && base->kind == RS_EXPR_VAR && !base_is_fn &&
            base->binding != (unsigned)-1) {
            bool slot_mut = !base->constant && base->binding < ctx->count &&
                            (ctx->slots[base->binding].is_mut ||
                             ctx->slots[base->binding].indirect_mut);
            bool mutable = base->type == RS_TY_SLICE
                               ? (slot_mut || ctx->mod->slices[base->struct_id].is_mut)
                               : base->type == RS_TY_PTR
                                     ? slot_mut || (base->struct_id >= 0 &&
                                                    (size_t)base->struct_id < ctx->mod->ptr_count &&
                                                    ctx->mod->ptrs[base->struct_id].is_mut)
                                     : slot_mut;
            if (!mutable) {
                if (getenv("CF_TRACE_BORROW")) {
                    fprintf(stderr, "TRACE borrow-bad fn=%s var=%.*s binding=%u slots=%zu muts=",
                            s_borrow_fn ? s_borrow_fn : "",
                            (int)base->u.var.len, base->u.var.name,
                            base->binding, ctx->count);
                    for (size_t si9 = 0; si9 < ctx->count; si9++)
                        fprintf(stderr, "%d", ctx->slots[si9].is_mut ? 1 : 0);
                    fprintf(stderr, "\n");
                }
                cf_micro_diag_error_at(e->span.line, e->span.col,
                                       "cannot borrow immutable variable as mutable (fn=%s var=%.*s type=%d/%d slot_mut=%d ptr_mut=%d)",
                                       s_borrow_fn ? s_borrow_fn : "",
                                       (int)base->u.var.len, base->u.var.name,
                                       (int)base->type, base->struct_id,
                                       (int)slot_mut,
                                       base->type == RS_TY_PTR && base->struct_id >= 0 &&
                                       (size_t)base->struct_id < ctx->mod->ptr_count
                                           ? (int)ctx->mod->ptrs[base->struct_id].is_mut : -1);
            }
        }
        borrow_expr(ctx, e->u.borrow.expr, false);
        break;
    }
    case RS_EXPR_AWAIT:
        borrow_expr(ctx, e->u.await_expr.expr, false);
        break;
    case RS_EXPR_TRY:
        borrow_expr(ctx, e->u.try_expr.expr, true);
        break;
    case RS_EXPR_ASSERT:
        borrow_expr(ctx, e->u.assert_expr.cond, false);
        break;
    case RS_EXPR_SIZEOF:
    case RS_EXPR_ALIGNOF:
    case RS_EXPR_OFFSETOF:
        break;
    case RS_EXPR_SIZEOF_VAL:
    case RS_EXPR_ALIGN_VAL:
        borrow_expr(ctx, e->u.sizeof_val.expr, false);
        break;
    }
}

static bool borrow_expr_is_mut_place(const RsExpr *e) {
    if (!e) return false;
    switch (e->kind) {
    case RS_EXPR_METHOD_CALL: {
        const char *mn = e->u.method_call.name;
        size_t ml = e->u.method_call.name_len;
        return (RS_STR_SUFFIX(mn, ml, "_mut")) ||
               (RS_STR_EQ(mn, ml, "lock")) ||
               (RS_STR_EQ(mn, ml, "try_lock")) ||
               (RS_STR_EQ(mn, ml, "get_mut")) ||
               (RS_STR_EQ(mn, ml, "as_mut")) ||
               (RS_STR_EQ(mn, ml, "as_pin_mut")) ||
               (RS_STR_EQ(mn, ml, "project"));
    }
    case RS_EXPR_BORROW:
        return e->u.borrow.is_mut;
    case RS_EXPR_FIELD:
        return borrow_expr_is_mut_place(e->u.field.base);
    case RS_EXPR_TUPLE_INDEX:
        return borrow_expr_is_mut_place(e->u.tuple_index.base);
    case RS_EXPR_INDEX:
        return borrow_expr_is_mut_place(e->u.index.base);
    default:
        return false;
    }
}

/* Conservative scan: any break statement anywhere in the body means
 * the loop may fall through (inner-loop breaks included). */
static bool borrow_block_has_break(const RsBlock *blk) {

    for (size_t i = 0; i < blk->count; i++) {

        const RsStmt *s = blk->items[i];

        if (s->kind == RS_STMT_BREAK) return true;

        if (s->kind == RS_STMT_BLOCK &&
            borrow_block_has_break(&s->u.block_s))
            return true;

        if (s->kind == RS_STMT_IF &&
            (borrow_block_has_break(&s->u.if_s.then_blk) ||
             (s->u.if_s.has_else &&
              borrow_block_has_break(&s->u.if_s.else_blk))))
            return true;

        if (s->kind == RS_STMT_WHILE &&
            borrow_block_has_break(&s->u.while_s.body))
            return true;

        if (s->kind == RS_STMT_FOR &&
            borrow_block_has_break(&s->u.for_s.body))
            return true;

        if (s->kind == RS_STMT_LOOP &&
            borrow_block_has_break(&s->u.loop_s.body))
            return true;

    }

    return false;

}



static void borrow_stmt(RsBorrowCtx *ctx, const RsStmt *s) {
    if (ctx->terminated) return;
    switch (s->kind) {
    case RS_STMT_LET:
        borrow_expr(ctx, s->u.let_s.init, true);
        borrow_record_value(ctx, s->u.let_s.init);
        push_slot_full(ctx, s->u.let_s.is_mut || borrow_expr_is_mut_place(s->u.let_s.init),
                       s->u.let_s.type, s->u.let_s.struct_id,
                       s->u.let_s.init ? RS_STATE_INIT : RS_STATE_UNINIT);
        break;
    case RS_STMT_ASSIGN: {
        borrow_expr(ctx, s->u.assign_s.value, true);
        if (!s->u.assign_s.global_assign && !s->u.assign_s.generic_target &&
            !s->u.assign_s.is_deref && (s->u.assign_s.field || s->u.assign_s.index)) {
            /* Place assignment: leave loan tracking to explicit borrows below. */
        }
        if (!s->u.assign_s.global_assign && s->u.assign_s.value &&
            s->u.assign_s.value->kind == RS_EXPR_BORROW &&
            s->binding < ctx->count) {
            const RsExpr *base = NULL;
            if (borrow_root_var(s->u.assign_s.value->u.borrow.expr, &base) &&
                base->binding < ctx->count &&
                base->type != RS_TY_SLICE && base->type != RS_TY_PTR &&
                ctx->slots[base->binding].depth > ctx->slots[s->binding].depth)
                cf_micro_diag_error_at(s->span.line, s->span.col,
                                       "borrowed value does not live long enough");
        }
        if (!s->u.assign_s.global_assign && s->u.assign_s.value)
            borrow_record_value(ctx, s->u.assign_s.value);
        if (s->u.assign_s.global_assign) break;
        if (s->u.assign_s.generic_target) {
            borrow_expr(ctx, s->u.assign_s.target, false);
            if (s->binding < ctx->count) {
                RsBorrowSlot *slot = &ctx->slots[s->binding];
                if (s->u.assign_s.op != RS_ASSIGN_EQ)
                    check_live(slot, s->u.assign_s.name,
                               s->u.assign_s.name_len, s->span);
            }
            break;
        }
        if (s->u.assign_s.is_deref) {
            borrow_expr(ctx, s->u.assign_s.deref_target, false);
            break;
        }
        if (s->u.assign_s.index) borrow_expr(ctx, s->u.assign_s.index, false);
        RsBorrowSlot *slot = &ctx->slots[s->binding];
        if (s->u.assign_s.field || s->u.assign_s.index || s->u.assign_s.op != RS_ASSIGN_EQ) {
            check_live(slot, s->u.assign_s.name, s->u.assign_s.name_len, s->span);
        } else {
            if (!slot->is_mut && !slot->indirect_mut &&
                slot->state != RS_STATE_UNINIT) {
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
        if (s->u.ret_expr) {
            if (s->u.ret_expr->kind == RS_EXPR_BORROW) {
                const RsExpr *base = NULL;
                if (borrow_root_var(s->u.ret_expr->u.borrow.expr, &base) &&
                    base->binding < ctx->count && s_borrow_cur_fn &&
                    base->binding >= s_borrow_cur_fn->param_count &&
                    base->type != RS_TY_SLICE && base->type != RS_TY_PTR)
                    cf_micro_diag_error_at(s->u.ret_expr->span.line,
                                           s->u.ret_expr->span.col,
                                           "cannot return reference to local variable '%.*s'",
                                           (int)base->u.var.len, base->u.var.name);
            }
            borrow_expr(ctx, s->u.ret_expr, true);
        }
        RS_SHIM(RS_SHIM_BORROW_TERMINATED_FLOW, s->span);
        ctx->terminated = true;
        break;
    case RS_STMT_IF: {
        borrow_expr(ctx, s->u.if_s.cond, false);
        size_t base = ctx->count;
        RsBorrowCtx then_ctx = *ctx;
        borrow_block(&then_ctx, &s->u.if_s.then_blk, false);
        RsBorrowCtx else_ctx = *ctx;
        if (s->u.if_s.has_else) {
            borrow_block(&else_ctx, &s->u.if_s.else_blk, false);
        }
        join_states(ctx, &then_ctx, &else_ctx, base);
        break;
    }
    case RS_STMT_WHILE: {
        borrow_expr(ctx, s->u.while_s.cond, false);
        size_t base = ctx->count;
        RsBorrowCtx body_ctx = *ctx;
        borrow_block(&body_ctx, &s->u.while_s.body, false);
        join_states(ctx, ctx, &body_ctx, base);
        if (s->u.while_s.cond && s->u.while_s.cond->kind == RS_EXPR_BOOL &&
            s->u.while_s.cond->u.bool_val &&
            !borrow_block_has_break(&s->u.while_s.body))
            ctx->terminated = true;
        break;
    }
    case RS_STMT_FOR: {
        borrow_expr(ctx, s->u.for_s.start, false);
        borrow_expr(ctx, s->u.for_s.end, false);
        size_t base = ctx->count;
        RsBorrowCtx body_ctx = *ctx;
        push_slot(&body_ctx, false, RS_TY_I64, RS_STATE_INIT);
        borrow_block(&body_ctx, &s->u.for_s.body, false);
        join_states(ctx, ctx, &body_ctx, base);
        break;
    }
    case RS_STMT_LOOP: {
        size_t base = ctx->count;
        RsBorrowCtx body_ctx = *ctx;
        borrow_block(&body_ctx, &s->u.loop_s.body, false);
        copy_slot_states(ctx, &body_ctx, base);
        /* A loop with no break never falls through: following code
         * is unreachable (liveness-assign-imm-local-after-loop). */
        ctx->terminated = !borrow_block_has_break(&s->u.loop_s.body);
        break;
    }
    case RS_STMT_BLOCK:
        borrow_block(ctx, &s->u.block_s, false);
        break;
    case RS_STMT_BREAK:
    case RS_STMT_CONTINUE:
        RS_SHIM(RS_SHIM_BORROW_TERMINATED_FLOW, s->span);
        ctx->terminated = true;
        break;
    }
}

static void borrow_block(RsBorrowCtx *ctx, const RsBlock *blk, bool consume) {
    size_t saved = ctx->count;
    int saved_shared[256];
    int saved_mut[256];
    for (size_t i = 0; i < saved && i < 256; i++) {
        saved_shared[i] = ctx->slots[i].shared_loans;
        saved_mut[i] = ctx->slots[i].mut_loans;
    }
    ctx->depth++;
    for (size_t i = 0; i < blk->count; i++) {
        if (ctx->terminated) break;
        borrow_stmt(ctx, blk->items[i]);
    }
    if (blk->tail && !ctx->terminated) {
        borrow_expr(ctx, blk->tail, consume);
    }
    ctx->depth--;
    for (size_t i = 0; i < saved && i < 256; i++) {
        ctx->slots[i].shared_loans = saved_shared[i];
        ctx->slots[i].mut_loans = saved_mut[i];
    }
    ctx->count = saved;
}

static void borrow_check_fn(RsModule *mod, const RsFn *fn) {
    CfDiagSourceContext saved_source;
    cf_diag_source_get(&saved_source);
    if (fn->source_path && fn->source)
        cf_micro_diag_set_source("rust", fn->source_path, fn->source);
    CfDiagContext saved_diag_ctx;
    char diag_unit[128];
    char diag_symbol[512];
    diag_unit[0] = '\0';
    diag_symbol[0] = '\0';
    bool diag_json = cf_driver_json_diag();
    if (diag_json) {
        cf_diag_context_get(&saved_diag_ctx);
        int ci = fn->module_id >= 0 ? rs_module_crate_index(fn->module_id) : -1;
        if (ci >= 0) {
            size_t cl = 0;
            const char *cn = rs_module_crate_name(ci, &cl);
            if (cn) snprintf(diag_unit, sizeof(diag_unit), "%.*s",
                             (int)(cl < sizeof(diag_unit) - 1 ? cl : sizeof(diag_unit) - 1), cn);
        }
        snprintf(diag_symbol, sizeof(diag_symbol), "%.*s",
                 (int)(fn->name_len < sizeof(diag_symbol) - 1 ? fn->name_len : sizeof(diag_symbol) - 1),
                 fn->name);
        cf_diag_set_context("check", diag_unit, diag_symbol);
    }
    s_borrow_fn = fn->name;
    s_borrow_cur_fn = (RsFn *)fn;
    RsBorrowCtx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.mod = mod;
    for (size_t j = 0; j < fn->param_count; j++) {
        const RsParam *p = &fn->params[j];
        push_slot_full(&ctx, p->is_mut, p->is_ref ? RS_TY_PTR : p->type,
                       p->struct_id, RS_STATE_INIT);
        if (p->iter_item) ctx.slots[ctx.count - 1].is_copy = true;
    }
    if (fn->body.tail && fn->body.tail->kind == RS_EXPR_BORROW) {
        const RsExpr *base = NULL;
        if (borrow_root_var(fn->body.tail->u.borrow.expr, &base)) {
            /* Reject returning a reference to a function-local binding. */
            for (size_t j = 0; j < fn->param_count; j++) {
                const RsParam *p = &fn->params[j];
                if (rs_slice_eq(p->name, p->name_len, base->u.var.name,
                                base->u.var.len))
                    goto tail_ok;
            }
            if (base->type == RS_TY_SLICE || base->type == RS_TY_PTR)
                goto tail_ok;
            cf_micro_diag_error_at(fn->body.tail->span.line,
                                   fn->body.tail->span.col,
                                   "cannot return reference to local variable '%.*s'",
                                   (int)base->u.var.len, base->u.var.name);
        }
    }
tail_ok:;
    borrow_block(&ctx, &fn->body, true);
    if (diag_json)
        cf_diag_context_restore(&saved_diag_ctx);
    cf_diag_source_restore(&saved_source);
}

static bool borrow_is_closure_fn(const RsFn *fn) {
    return RS_STR_PREFIX(fn->name, fn->name_len, "_rs_closure_");
}

void rs_borrow_check_crate(RsModule *mod, int crate) {
    /* Closures first so closure_moves_capture is known at call sites. */
    for (int pass = 0; pass < 2; pass++) {
        for (size_t i = 0; i < mod->fn_count; i++) {
            const RsFn *fn = &mod->fns[i];
            if ((pass == 0) != borrow_is_closure_fn(fn)) continue;
            if (fn->is_test && !mod->test_mode) continue;
            if (fn->type_param_count > 0) continue;
            if (!rs_module_crate_active(fn->module_id)) continue;
            if (rs_module_crate_index(fn->module_id) != crate) continue;
            if (rs_virtual_active() && !fn->checked) continue;
            if (cf_driver_filter_active() && !fn->checked &&
                !rs_fn_filter_matches(mod, fn))
                continue;
            borrow_check_fn(mod, fn);
        }
    }
}

void rs_borrow_check_module(RsModule *mod) {
    /* Closures first so closure_moves_capture is known at call sites. */
    for (int pass = 0; pass < 2; pass++) {
        for (size_t i = 0; i < mod->fn_count; i++) {
            if ((pass == 0) != borrow_is_closure_fn(&mod->fns[i])) continue;
            if (mod->fns[i].is_test && !mod->test_mode) continue;
            if (mod->fns[i].type_param_count > 0) continue;
            if (!rs_module_crate_active(mod->fns[i].module_id)) continue;
            if (mod->fns[i].promoted_helper) continue;
            if (rs_virtual_active() && !mod->fns[i].checked) continue;
            if (cf_driver_filter_active() &&
                !mod->fns[i].checked &&
                !rs_fn_filter_matches(mod, &mod->fns[i]))
                continue;
            borrow_check_fn(mod, &mod->fns[i]);
        }
    }
}
