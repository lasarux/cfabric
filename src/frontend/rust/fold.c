#include "internal.h"
#include <stdint.h>

/* The checker has already distinguished module constants from lexical
 * bindings, including names shadowed by patterns. */
static void fold_block(RsModule *ctx, RsBlock *blk);

static RsExpr *fold_expr(RsModule *ctx, RsExpr *e) {
    if (!e) return NULL;
    switch (e->kind) {
    case RS_EXPR_VAR:
        if (e->constant) {
            const RsConstDef *cd = &ctx->consts[e->constant - 1];
            const RsExpr *v = cd->value;
            if (v && (v->kind == RS_EXPR_INT || v->kind == RS_EXPR_FLOAT || v->kind == RS_EXPR_BOOL)) {
                RsExpr *c = rs_alloc(&ctx->arena, sizeof(*c));
                *c = *v;
                c->span = e->span;
                if (v->kind == RS_EXPR_INT && cd->type != RS_TY_INFER) {
                    c->type = cd->type;
                    c->u.int_lit.suffix = cd->type;
                }
                return c;
            }
        }
        return e;
    case RS_EXPR_UNARY: {
        e->u.unary.operand = fold_expr(ctx, e->u.unary.operand);
        RsExpr *op = e->u.unary.operand;
        if (op->kind == RS_EXPR_BOOL && e->u.unary.op == RS_UN_NOT) {
            e->kind = RS_EXPR_BOOL;
            e->u.bool_val = !op->u.bool_val;
            e->type = RS_TY_BOOL;
        } else if (op->kind == RS_EXPR_INT && op->type == RS_TY_I64 && e->u.unary.op == RS_UN_NEG) {
            e->kind = RS_EXPR_INT;
            e->u.int_lit.val = 0 - op->u.int_lit.val;
            e->u.int_lit.suffix = op->u.int_lit.suffix;
            e->type = op->type;
        } else if (op->kind == RS_EXPR_INT && op->type == RS_TY_I64 && (e->u.unary.op == RS_UN_BITNOT || e->u.unary.op == RS_UN_NOT)) {
            e->kind = RS_EXPR_INT;
            e->u.int_lit.val = ~op->u.int_lit.val;
            e->u.int_lit.suffix = op->u.int_lit.suffix;
            e->type = op->type;
        }
        return e;
    }
    case RS_EXPR_BINARY: {
        e->u.binary.lhs = fold_expr(ctx, e->u.binary.lhs);
        e->u.binary.rhs = fold_expr(ctx, e->u.binary.rhs);
        RsExpr *l = e->u.binary.lhs;
        RsExpr *r = e->u.binary.rhs;
        if (l->kind == RS_EXPR_BOOL && r->kind == RS_EXPR_BOOL) {
            bool res = false;
            bool ok = true;
            switch (e->u.binary.op) {
            case RS_BIN_AND: res = l->u.bool_val && r->u.bool_val; break;
            case RS_BIN_OR:  res = l->u.bool_val || r->u.bool_val; break;
            case RS_BIN_EQ:  res = l->u.bool_val == r->u.bool_val; break;
            case RS_BIN_NEQ: res = l->u.bool_val != r->u.bool_val; break;
            default: ok = false; break;
            }
            if (ok) {
                e->kind = RS_EXPR_BOOL;
                e->u.bool_val = res;
                e->type = RS_TY_BOOL;
            }
        } else if (l->kind == RS_EXPR_INT && r->kind == RS_EXPR_INT &&
                   l->type == RS_TY_I64 && r->type == RS_TY_I64) {
            /* Leave other widths and signedness to the typed IR operations. */
            int64_t lv = (int64_t)l->u.int_lit.val;
            int64_t rv = (int64_t)r->u.int_lit.val;
            bool is_cmp = false;
            bool cmp_val = false;
            uint64_t iv = 0;
            bool ok = true;
            switch (e->u.binary.op) {
            case RS_BIN_ADD: iv = (uint64_t)lv + rv; break;
            case RS_BIN_SUB: iv = (uint64_t)lv - rv; break;
            case RS_BIN_MUL: iv = (uint64_t)lv * rv; break;
            case RS_BIN_DIV: if (!rv || (lv == INT64_MIN && rv == -1)) ok = false; else iv = lv / rv; break;
            case RS_BIN_MOD: if (!rv || (lv == INT64_MIN && rv == -1)) ok = false; else iv = lv % rv; break;
            case RS_BIN_BITAND: iv = lv & rv; break;
            case RS_BIN_BITOR:  iv = lv | rv; break;
            case RS_BIN_BITXOR: iv = lv ^ rv; break;
            case RS_BIN_SHL: if (rv < 0 || rv >= 64) ok = false; else iv = (int64_t)((uint64_t)lv << rv); break;
            case RS_BIN_SHR: if (rv < 0 || rv >= 64) ok = false; else iv = lv >> rv; break;
            case RS_BIN_EQ:  is_cmp = true; cmp_val = (lv == rv); break;
            case RS_BIN_NEQ: is_cmp = true; cmp_val = (lv != rv); break;
            case RS_BIN_LT:  is_cmp = true; cmp_val = (lv < rv);  break;
            case RS_BIN_LE:  is_cmp = true; cmp_val = (lv <= rv); break;
            case RS_BIN_GT:  is_cmp = true; cmp_val = (lv > rv);  break;
            case RS_BIN_GE:  is_cmp = true; cmp_val = (lv >= rv); break;
            default: ok = false; break;
            }
            if (ok) {
                if (is_cmp) {
                    e->kind = RS_EXPR_BOOL;
                    e->u.bool_val = cmp_val;
                    e->type = RS_TY_BOOL;
                } else {
                    e->kind = RS_EXPR_INT;
                    e->u.int_lit.val = (uint64_t)iv;
                    e->u.int_lit.suffix = l->u.int_lit.suffix ? l->u.int_lit.suffix : r->u.int_lit.suffix;
                    e->type = e->u.int_lit.suffix ? e->u.int_lit.suffix : RS_TY_I64;
                }
            }
        }
        return e;
    }
    case RS_EXPR_CAST:
        e->u.cast.expr = fold_expr(ctx, e->u.cast.expr);
        return e;
    case RS_EXPR_CALL:
        for (size_t i = 0; i < e->u.call.args.count; i++) {
            e->u.call.args.items[i] = fold_expr(ctx, e->u.call.args.items[i]);
        }
        return e;
    case RS_EXPR_PRINTLN:
        for (size_t i = 0; i < e->u.println.args.count; i++) {
            e->u.println.args.items[i] = fold_expr(ctx, e->u.println.args.items[i]);
        }
        return e;
    case RS_EXPR_IF:
        e->u.if_expr.cond = fold_expr(ctx, e->u.if_expr.cond);
        fold_block(ctx, &e->u.if_expr.then_blk);
        if (e->u.if_expr.has_else) fold_block(ctx, &e->u.if_expr.else_blk);
        if (e->u.if_expr.cond->kind == RS_EXPR_BOOL && e->u.if_expr.has_else &&
            e->u.if_expr.then_blk.count == 0 && e->u.if_expr.else_blk.count == 0 &&
            e->u.if_expr.then_blk.tail && e->u.if_expr.else_blk.tail) {
            return e->u.if_expr.cond->u.bool_val ? e->u.if_expr.then_blk.tail
                                                 : e->u.if_expr.else_blk.tail;
        }
        return e;
    case RS_EXPR_STRUCT_LIT:
        for (size_t i = 0; i < e->u.struct_lit.field_count; i++) {
            e->u.struct_lit.fields[i].value = fold_expr(ctx, e->u.struct_lit.fields[i].value);
        }
        return e;
    case RS_EXPR_FIELD:
        e->u.field.base = fold_expr(ctx, e->u.field.base);
        return e;
    case RS_EXPR_ARRAY_LIT:
        for (size_t i = 0; i < e->u.array_lit.elems.count; i++) {
            e->u.array_lit.elems.items[i] = fold_expr(ctx, e->u.array_lit.elems.items[i]);
        }
        return e;
    case RS_EXPR_ARRAY_REPEAT:
        e->u.array_repeat.val = fold_expr(ctx, e->u.array_repeat.val);
        return e;
    case RS_EXPR_INDEX:
        e->u.index.base = fold_expr(ctx, e->u.index.base);
        e->u.index.index = fold_expr(ctx, e->u.index.index);
        e->u.index.hi = fold_expr(ctx, e->u.index.hi);
        return e;
    case RS_EXPR_PATH:
        if (e->u.path.is_call) {
            for (size_t i = 0; i < e->u.path.args.count; i++) {
                e->u.path.args.items[i] = fold_expr(ctx, e->u.path.args.items[i]);
            }
        }
        return e;
    case RS_EXPR_MATCH:
        e->u.match_expr.subject = fold_expr(ctx, e->u.match_expr.subject);
        for (size_t i = 0; i < e->u.match_expr.arm_count; i++) {
            RsMatchArm *arm = &e->u.match_expr.arms[i];
            for (size_t j = 0; j < arm->pat_count; j++) {
                if (!arm->pats[j].is_wildcard) {
                    arm->pats[j].lo = fold_expr(ctx, arm->pats[j].lo);
                    if (arm->pats[j].is_range) arm->pats[j].hi = fold_expr(ctx, arm->pats[j].hi);
                }
            }
            if (arm->guard) arm->guard = fold_expr(ctx, arm->guard);
            arm->body = fold_expr(ctx, arm->body);
        }
        return e;
    case RS_EXPR_METHOD_CALL:
        e->u.method_call.receiver = fold_expr(ctx, e->u.method_call.receiver);
        for (size_t i = 0; i < e->u.method_call.args.count; i++) {
            e->u.method_call.args.items[i] = fold_expr(ctx, e->u.method_call.args.items[i]);
        }
        return e;
    case RS_EXPR_TUPLE_LIT:
        for (size_t i = 0; i < e->u.tuple_lit.elems.count; i++) {
            e->u.tuple_lit.elems.items[i] = fold_expr(ctx, e->u.tuple_lit.elems.items[i]);
        }
        return e;
    case RS_EXPR_TUPLE_INDEX:
        e->u.tuple_index.base = fold_expr(ctx, e->u.tuple_index.base);
        return e;
    case RS_EXPR_BORROW:
        e->u.borrow.expr = fold_expr(ctx, e->u.borrow.expr);
        return e;
    case RS_EXPR_TRY:
        e->u.try_expr.expr = fold_expr(ctx, e->u.try_expr.expr);
        return e;
    case RS_EXPR_ASSERT:
        e->u.assert_expr.cond = fold_expr(ctx, e->u.assert_expr.cond);
        return e;
    case RS_EXPR_SIZEOF:
        return e;
    default:
        return e;
    }
}

static void fold_stmt(RsModule *ctx, RsStmt *s) {
    switch (s->kind) {
    case RS_STMT_LET:
        if (s->u.let_s.init) s->u.let_s.init = fold_expr(ctx, s->u.let_s.init);
        break;
    case RS_STMT_ASSIGN:
        if (s->u.assign_s.is_deref)
            s->u.assign_s.deref_target = fold_expr(ctx, s->u.assign_s.deref_target);
        if (s->u.assign_s.index) s->u.assign_s.index = fold_expr(ctx, s->u.assign_s.index);
        s->u.assign_s.value = fold_expr(ctx, s->u.assign_s.value);
        break;
    case RS_STMT_EXPR:
        s->u.expr = fold_expr(ctx, s->u.expr);
        break;
    case RS_STMT_RETURN:
        if (s->u.ret_expr) s->u.ret_expr = fold_expr(ctx, s->u.ret_expr);
        break;
    case RS_STMT_IF:
        s->u.if_s.cond = fold_expr(ctx, s->u.if_s.cond);
        fold_block(ctx, &s->u.if_s.then_blk);
        if (s->u.if_s.has_else) fold_block(ctx, &s->u.if_s.else_blk);
        break;
    case RS_STMT_WHILE:
        s->u.while_s.cond = fold_expr(ctx, s->u.while_s.cond);
        fold_block(ctx, &s->u.while_s.body);
        break;
    case RS_STMT_FOR: {
        s->u.for_s.start = fold_expr(ctx, s->u.for_s.start);
        s->u.for_s.end = fold_expr(ctx, s->u.for_s.end);
        fold_block(ctx, &s->u.for_s.body);
        break;
    }
    case RS_STMT_LOOP:
        fold_block(ctx, &s->u.loop_s.body);
        break;
    case RS_STMT_BLOCK:
        fold_block(ctx, &s->u.block_s);
        break;
    case RS_STMT_BREAK:
    case RS_STMT_CONTINUE:
        break;
    }
}

static void fold_block(RsModule *ctx, RsBlock *blk) {
    for (size_t i = 0; i < blk->count; i++) {
        fold_stmt(ctx, blk->items[i]);
    }
    if (blk->tail) blk->tail = fold_expr(ctx, blk->tail);
}

void rs_fold_module(RsModule *mod) {
    for (size_t i = 0; i < mod->const_count; i++)
        mod->consts[i].value = fold_expr(mod, mod->consts[i].value);
    for (size_t i = 0; i < mod->fn_count; i++)
        fold_block(mod, &mod->fns[i].body);
}
