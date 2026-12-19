#include "internal.h"
#include "diag.h"
#include <string.h>

typedef enum {
    RS_STATE_UNINIT = 0,
    RS_STATE_INIT   = 1,
    RS_STATE_MOVED  = 2
} RsInitState;

typedef struct {
    bool is_mut;
    bool is_copy;
    RsInitState state;
} RsBorrowSlot;

typedef struct {
    const RsModule *mod;
    RsBorrowSlot slots[256];
    size_t count;
} RsBorrowCtx;

/* Use the checker's binding indices for both the live-state table and
 * alias checks. Only the small state table is copied at branch points. */
static void push_slot(RsBorrowCtx *ctx, bool is_mut, RsTypeKind ty, RsInitState state) {
    if (ctx->count >= sizeof(ctx->slots) / sizeof(ctx->slots[0]))
        cf_micro_diag_error_at(0, 0, "too many local bindings in scope");
    ctx->slots[ctx->count++] = (RsBorrowSlot){
        .is_mut = is_mut, .is_copy = ty != RS_TY_STRUCT, .state = state
    };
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
    case RS_EXPR_TRY:
        return expr_mentions_var(e->u.try_expr.expr, binding);
    case RS_EXPR_METHOD_CALL:
        if (expr_mentions_var(e->u.method_call.receiver, binding)) return true;
        for (size_t i = 0; i < e->u.method_call.args.count; i++) {
            if (expr_mentions_var(e->u.method_call.args.items[i], binding)) return true;
        }
        return false;
    case RS_EXPR_CALL:
        for (size_t i = 0; i < e->u.call.args.count; i++) {
            if (expr_mentions_var(e->u.call.args.items[i], binding)) return true;
        }
        return false;
    default:
        return false;
    }
}

static void borrow_block(RsBorrowCtx *ctx, const RsBlock *blk, bool consume);

static void join_states(RsBorrowCtx *dst, const RsBorrowCtx *a, const RsBorrowCtx *b, size_t n) {
    for (size_t i = 0; i < n; i++) {
        if (a->slots[i].state == RS_STATE_INIT && b->slots[i].state == RS_STATE_INIT) {
            dst->slots[i].state = RS_STATE_INIT;
        } else if (a->slots[i].state == RS_STATE_MOVED || b->slots[i].state == RS_STATE_MOVED) {
            dst->slots[i].state = RS_STATE_MOVED;
        } else {
            dst->slots[i].state = RS_STATE_UNINIT;
        }
    }
}

static void borrow_expr(RsBorrowCtx *ctx, RsExpr *e, bool consume) {
    if (!e) return;
    switch (e->kind) {
    case RS_EXPR_INT:
    case RS_EXPR_FLOAT:
    case RS_EXPR_BOOL:
    case RS_EXPR_STR:
    case RS_EXPR_BSTR:
        break;
    case RS_EXPR_VAR: {
        if (e->constant) break;
        RsBorrowSlot *slot = &ctx->slots[e->binding];
        check_live(slot, e->u.var.name, e->u.var.len, e->span);
        if (consume && !slot->is_copy) {
            e->moves = true;
            slot->state = RS_STATE_MOVED;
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
            /* Pattern bindings shadow outer names for the guard and body. */
            for (size_t j = 0; j < arm->pat_count; j++) {
                const RsMatchPat *pat = &arm->pats[j];
                if (pat->bind_name)
                    push_slot(&arm_ctx, false, RS_TY_INFER, RS_STATE_INIT);
                if (pat->lo && pat->lo->kind == RS_EXPR_TUPLE_LIT) {
                    const RsExprList *items = &pat->lo->u.tuple_lit.elems;
                    for (size_t k = 0; k < items->count; k++) {
                        const RsExpr *el = items->items[k];
                        if (el->kind == RS_EXPR_VAR && !(el->u.var.len == 1 && el->u.var.name[0] == '_'))
                            push_slot(&arm_ctx, false, RS_TY_INFER, RS_STATE_INIT);
                    }
                }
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
        if (need_mut && recv->kind == RS_EXPR_VAR) {
            if (recv->constant || !ctx->slots[recv->binding].is_mut) {
                cf_micro_diag_error_at(e->span.line, e->span.col,
                                       "cannot borrow immutable variable '%.*s' as mutable",
                                       (int)recv->u.var.len, recv->u.var.name);
            }
            for (size_t i = 0; i < e->u.method_call.args.count; i++) {
                const RsExpr *arg = e->u.method_call.args.items[i];
                if (expr_mentions_var(arg, recv->binding)) {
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
    case RS_EXPR_BORROW: {
        const RsExpr *base = e->u.borrow.expr;
        while (base->kind == RS_EXPR_INDEX || base->kind == RS_EXPR_FIELD)
            base = base->kind == RS_EXPR_INDEX ? base->u.index.base : base->u.field.base;
        if (e->u.borrow.is_mut && base->kind == RS_EXPR_VAR) {
            bool mutable = base->type == RS_TY_SLICE ? ctx->mod->slices[base->struct_id].is_mut :
                           !base->constant && ctx->slots[base->binding].is_mut;
            if (!mutable)
                cf_micro_diag_error_at(e->span.line, e->span.col, "cannot borrow immutable variable as mutable");
        }
        borrow_expr(ctx, e->u.borrow.expr, false);
        break;
    }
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
        borrow_expr(ctx, s->u.let_s.init, true);
        push_slot(ctx, s->u.let_s.is_mut, s->u.let_s.type,
                  s->u.let_s.init ? RS_STATE_INIT : RS_STATE_UNINIT);
        break;
    case RS_STMT_ASSIGN: {
        borrow_expr(ctx, s->u.assign_s.value, true);
        if (s->u.assign_s.is_deref) {
            borrow_expr(ctx, s->u.assign_s.deref_target, false);
            break;
        }
        if (s->u.assign_s.index) borrow_expr(ctx, s->u.assign_s.index, false);
        RsBorrowSlot *slot = &ctx->slots[s->binding];
        if (s->u.assign_s.field || s->u.assign_s.index || s->u.assign_s.op != RS_ASSIGN_EQ) {
            check_live(slot, s->u.assign_s.name, s->u.assign_s.name_len, s->span);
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
        join_states(ctx, ctx, &body_ctx, base);
        break;
    }
    case RS_STMT_BLOCK:
        borrow_block(ctx, &s->u.block_s, false);
        break;
    case RS_STMT_BREAK:
    case RS_STMT_CONTINUE:
        break;
    }
}

static void borrow_block(RsBorrowCtx *ctx, const RsBlock *blk, bool consume) {
    size_t saved = ctx->count;
    for (size_t i = 0; i < blk->count; i++) {
        borrow_stmt(ctx, blk->items[i]);
    }
    if (blk->tail) {
        borrow_expr(ctx, blk->tail, consume);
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
            push_slot(&ctx, p->is_mut, p->type, RS_STATE_INIT);
        }
        borrow_block(&ctx, &fn->body, true);
    }
}
