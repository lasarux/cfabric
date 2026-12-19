#include "internal.h"
#include "diag.h"
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const RsTok *cur(const RsParser *p) {
    return &p->lex.cur;
}

static void advance(RsParser *p) {
    rs_lex_next(&p->lex);
}

static bool match(RsParser *p, RsTokKind kind) {
    if (cur(p)->kind == kind) {
        advance(p);
        return true;
    }
    return false;
}

static RsTok expect(RsParser *p, RsTokKind kind) {
    RsTok tok = *cur(p);
    if (tok.kind != kind) {
        cf_micro_diag_error_at(tok.span.line, tok.span.col,
                               "expected %s, got %s",
                               rs_tok_name(kind), rs_tok_name(tok.kind));
    }
    advance(p);
    return tok;
}

static void push_struct(RsModule *mod, RsStructDef sd);
static void push_enum(RsModule *mod, RsEnumDef ed);
typedef struct {
    const char *name;
    size_t len;
    RsTypeKind type;
    int struct_id;
    RsTypeKind elem_type;
    int elem_struct_id;
    size_t array_len;
} RsTypeAlias;

static RsTypeAlias s_type_aliases[64];
static size_t s_type_alias_count = 0;
static const char *s_impl_self_name = NULL;
static size_t s_impl_self_len = 0;
static void push_const(RsModule *mod, RsConstDef cd);

static RsTypeKind parse_type_full(RsParser *p, int *out_struct_id,
                                  RsTypeKind *out_elem_type, int *out_elem_sid,
                                  size_t *out_arr_len);

static int mangle_type_suffix(const RsModule *mod, char *buf, size_t cap,
                              RsTypeKind ty, int sid) {
    if ((ty == RS_TY_STRUCT || ty == RS_TY_ENUM) && sid >= 0) {
        const char *n = (ty == RS_TY_STRUCT) ? mod->structs[sid].name : mod->enums[sid].name;
        size_t l = (ty == RS_TY_STRUCT) ? mod->structs[sid].name_len : mod->enums[sid].name_len;
        return snprintf(buf, cap, "__%.*s", (int)l, n);
    }
    return snprintf(buf, cap, "__%s", rs_type_name(ty));
}

static size_t parse_type_arg_list(RsParser *p, RsTypeKind out_types[4],
                                  int out_sids[4], size_t out_consts[4]) {
    expect(p, RS_TOK_LT);
    size_t count = 0;
    while (cur(p)->kind != RS_TOK_GT && cur(p)->kind != RS_TOK_EOF) {
        if (count >= 4) {
            cf_micro_diag_error_at(cur(p)->span.line, cur(p)->span.col,
                                   "too many generic type arguments (max 4)");
        }
        out_sids[count] = -1;
        if (out_consts) out_consts[count] = 0;
        if (cur(p)->kind == RS_TOK_INT) {
            if (out_consts) out_consts[count] = (size_t)cur(p)->int_val;
            out_types[count] = RS_TY_USIZE;
            advance(p);
        } else {
            out_types[count] = parse_type_full(p, &out_sids[count], NULL, NULL, NULL);
        }
        count++;
        if (!match(p, RS_TOK_COMMA)) break;
    }
    expect(p, RS_TOK_GT);
    return count;
}

static int instantiate_generic_struct(RsModule *mod, int tpl_sid,
                                      const RsTypeKind *args, const int *arg_sids,
                                      const size_t *const_args,
                                      size_t arg_count, RsSpan span) {
    const RsStructDef *tpl = &mod->structs[tpl_sid];
    if (arg_count != tpl->type_param_count) {
        cf_micro_diag_error_at(span.line, span.col,
                               "generic struct '%.*s' expects %zu type arg(s), got %zu",
                               (int)tpl->name_len, tpl->name,
                               tpl->type_param_count, arg_count);
    }
    char buf[256];
    int n = snprintf(buf, sizeof(buf), "%.*s", (int)tpl->name_len, tpl->name);
    for (size_t i = 0; i < arg_count && n < (int)sizeof(buf) - 16; i++) {
        if (tpl->type_params[i].is_const) {
            n += snprintf(buf + n, sizeof(buf) - (size_t)n, "__%zu",
                          const_args ? const_args[i] : 0);
        } else {
            n += mangle_type_suffix(mod, buf + n, sizeof(buf) - (size_t)n, args[i], arg_sids[i]);
        }
    }
    size_t mlen = (size_t)n;
    int existing = rs_find_struct(mod, buf, mlen);
    if (existing >= 0) return existing;

    char *mangled = (char *)rs_alloc(&mod->arena, mlen + 1);
    memcpy(mangled, buf, mlen + 1);

    RsStructDef inst;
    memset(&inst, 0, sizeof(inst));
    inst.name = mangled;
    inst.name_len = mlen;
    inst.field_count = tpl->field_count;
    inst.span = tpl->span;
    if (tpl->field_count > 0) {
        inst.fields = (RsStructField *)rs_alloc(&mod->arena, tpl->field_count * sizeof(RsStructField));
        for (size_t i = 0; i < tpl->field_count; i++) {
            inst.fields[i] = tpl->fields[i];
            if (tpl->fields[i].type_param) {
                for (size_t k = 0; k < tpl->type_param_count; k++) {
                    if (!tpl->type_params[k].is_const &&
                        tpl->type_params[k].len == tpl->fields[i].type_param_len &&
                        memcmp(tpl->type_params[k].name, tpl->fields[i].type_param,
                               tpl->fields[i].type_param_len) == 0) {
                        inst.fields[i].type = args[k];
                        inst.fields[i].struct_id = arg_sids[k];
                        inst.fields[i].type_param = NULL;
                        inst.fields[i].type_param_len = 0;
                        break;
                    }
                }
            }
            if (tpl->fields[i].elem_type_param) {
                for (size_t k = 0; k < tpl->type_param_count; k++) {
                    if (!tpl->type_params[k].is_const &&
                        tpl->type_params[k].len == tpl->fields[i].elem_type_param_len &&
                        memcmp(tpl->type_params[k].name, tpl->fields[i].elem_type_param,
                               tpl->fields[i].elem_type_param_len) == 0) {
                        inst.fields[i].elem_type = args[k];
                        inst.fields[i].elem_struct_id = arg_sids[k];
                        inst.fields[i].elem_type_param = NULL;
                        inst.fields[i].elem_type_param_len = 0;
                        break;
                    }
                }
            }
            if (tpl->fields[i].array_len_param) {
                for (size_t k = 0; k < tpl->type_param_count; k++) {
                    if (tpl->type_params[k].is_const &&
                        tpl->type_params[k].len == tpl->fields[i].array_len_param_len &&
                        memcmp(tpl->type_params[k].name, tpl->fields[i].array_len_param,
                               tpl->fields[i].array_len_param_len) == 0) {
                        inst.fields[i].array_len = const_args ? const_args[k] : 0;
                        inst.fields[i].array_len_param = NULL;
                        inst.fields[i].array_len_param_len = 0;
                        break;
                    }
                }
            }
        }
    }
    int idx = (int)mod->struct_count;
    push_struct(mod, inst);
    return idx;
}

static int instantiate_generic_enum(RsModule *mod, int tpl_eid,
                                    const RsTypeKind *args, const int *arg_sids,
                                    size_t arg_count, RsSpan span) {
    const RsEnumDef *tpl = &mod->enums[tpl_eid];
    if (arg_count != tpl->type_param_count) {
        cf_micro_diag_error_at(span.line, span.col,
                               "generic enum '%.*s' expects %zu type arg(s), got %zu",
                               (int)tpl->name_len, tpl->name,
                               tpl->type_param_count, arg_count);
    }
    char buf[256];
    int n = snprintf(buf, sizeof(buf), "%.*s", (int)tpl->name_len, tpl->name);
    for (size_t i = 0; i < arg_count && n < (int)sizeof(buf) - 16; i++) {
        n += mangle_type_suffix(mod, buf + n, sizeof(buf) - (size_t)n, args[i], arg_sids[i]);
    }
    size_t mlen = (size_t)n;
    int existing = rs_find_enum(mod, buf, mlen);
    if (existing >= 0) return existing;

    char *mangled = (char *)rs_alloc(&mod->arena, mlen + 1);
    memcpy(mangled, buf, mlen + 1);

    RsEnumDef inst;
    memset(&inst, 0, sizeof(inst));
    inst.name = mangled;
    inst.name_len = mlen;
    inst.variant_count = tpl->variant_count;
    inst.has_any_payload = tpl->has_any_payload;
    inst.span = tpl->span;
    if (tpl->variant_count > 0) {
        inst.variants = (RsEnumVariant *)rs_alloc(&mod->arena, tpl->variant_count * sizeof(RsEnumVariant));
        for (size_t i = 0; i < tpl->variant_count; i++) {
            inst.variants[i] = tpl->variants[i];
            if (tpl->variants[i].payload_type_param) {
                for (size_t k = 0; k < tpl->type_param_count; k++) {
                    if (tpl->type_params[k].len == tpl->variants[i].payload_type_param_len &&
                        memcmp(tpl->type_params[k].name, tpl->variants[i].payload_type_param,
                               tpl->variants[i].payload_type_param_len) == 0) {
                        inst.variants[i].payload_type = args[k];
                        inst.variants[i].payload_struct_id = arg_sids[k];
                        inst.variants[i].payload_type_param = NULL;
                        inst.variants[i].payload_type_param_len = 0;
                        break;
                    }
                }
            }
        }
    }
    int idx = (int)mod->enum_count;
    push_enum(mod, inst);
    return idx;
}

static RsTypeKind parse_type_full(RsParser *p, int *out_struct_id,
                                  RsTypeKind *out_elem_type, int *out_elem_sid,
                                  size_t *out_arr_len) {
    if (out_struct_id) *out_struct_id = -1;
    if (out_elem_type) *out_elem_type = RS_TY_INFER;
    if (out_elem_sid) *out_elem_sid = -1;
    if (out_arr_len) *out_arr_len = 0;

    if (cur(p)->kind == RS_TOK_LPAREN) {
        advance(p);
        if (match(p, RS_TOK_RPAREN)) return RS_TY_VOID;
        RsTypeKind types[8];
        int sids[8];
        size_t count = 0;
        for (;;) {
            if (count >= 8) {
                cf_micro_diag_error_at(cur(p)->span.line, cur(p)->span.col,
                                       "too many tuple elements (max 8)");
            }
            sids[count] = -1;
            types[count] = parse_type_full(p, &sids[count], NULL, NULL, NULL);
            count++;
            if (!match(p, RS_TOK_COMMA)) break;
            if (cur(p)->kind == RS_TOK_RPAREN) break;
        }
        expect(p, RS_TOK_RPAREN);
        if (count == 1) {
            if (out_struct_id) *out_struct_id = sids[0];
            return types[0];
        }
        if (out_struct_id) *out_struct_id = rs_intern_tuple(p->mod, types, sids, count);
        return RS_TY_TUPLE;
    }
    if (match(p, RS_TOK_AMP)) {
        bool is_mut_slice = match(p, RS_TOK_MUT);
        if (match(p, RS_TOK_LBRACKET)) {
            int esid = -1;
            RsTypeKind ety = parse_type_full(p, &esid, NULL, NULL, NULL);
            expect(p, RS_TOK_RBRACKET);
            if (out_elem_type) *out_elem_type = ety;
            if (out_elem_sid) *out_elem_sid = esid;
            int sl_id = rs_intern_slice(p->mod, ety, esid, is_mut_slice);
            if (out_struct_id) *out_struct_id = sl_id;
            return RS_TY_SLICE;
        }
        cf_micro_diag_error_at(cur(p)->span.line, cur(p)->span.col,
                               "expected '[' after '&' in slice type");
    }
    if (match(p, RS_TOK_STAR)) {
        bool is_mut_ptr = false;
        if (match(p, RS_TOK_MUT)) {
            is_mut_ptr = true;
        } else if (cur(p)->kind == RS_TOK_CONST) {
            advance(p);
        } else {
            cf_micro_diag_error_at(cur(p)->span.line, cur(p)->span.col,
                                   "expected 'const' or 'mut' after '*' in raw pointer type");
        }
        int esid = -1;
        RsTypeKind ety = parse_type_full(p, &esid, NULL, NULL, NULL);
        if (out_elem_type) *out_elem_type = ety;
        if (out_elem_sid) *out_elem_sid = esid;
        if (out_struct_id) *out_struct_id = rs_intern_ptr(p->mod, ety, esid, is_mut_ptr);
        return RS_TY_PTR;
    }
    if (match(p, RS_TOK_LBRACKET)) {
        int esid = -1;
        RsTypeKind ety = parse_type_full(p, &esid, NULL, NULL, NULL);
        expect(p, RS_TOK_SEMI);
        RsTok len_tok = expect(p, RS_TOK_INT);
        expect(p, RS_TOK_RBRACKET);
        if (out_elem_type) *out_elem_type = ety;
        if (out_elem_sid) *out_elem_sid = esid;
        if (out_arr_len) *out_arr_len = (size_t)len_tok.int_val;
        return RS_TY_ARRAY;
    }
    RsTok id = expect(p, RS_TOK_ID);
    if (s_impl_self_name && id.text_len == 4 && memcmp(id.text, "Self", 4) == 0) {
        id.text = s_impl_self_name;
        id.text_len = s_impl_self_len;
    }
    for (size_t ai = 0; ai < s_type_alias_count; ai++) {
        if (s_type_aliases[ai].len == id.text_len &&
            memcmp(s_type_aliases[ai].name, id.text, id.text_len) == 0) {
            if (out_struct_id) *out_struct_id = s_type_aliases[ai].struct_id;
            if (out_elem_type) *out_elem_type = s_type_aliases[ai].elem_type;
            if (out_elem_sid) *out_elem_sid = s_type_aliases[ai].elem_struct_id;
            if (out_arr_len) *out_arr_len = s_type_aliases[ai].array_len;
            return s_type_aliases[ai].type;
        }
    }
    RsTypeKind kind = rs_parse_type_name(id.text, id.text_len);
    if (kind != RS_TY_INFER) return kind;
    int sid = rs_find_struct(p->mod, id.text, id.text_len);
    if (sid >= 0) {
        if (p->mod->structs[sid].type_param_count > 0) {
            RsTypeKind args[4];
            int arg_sids[4];
            size_t const_args[4] = {0};
            size_t ac = parse_type_arg_list(p, args, arg_sids, const_args);
            sid = instantiate_generic_struct(p->mod, sid, args, arg_sids, const_args, ac, id.span);
        }
        if (out_struct_id) *out_struct_id = sid;
        return RS_TY_STRUCT;
    }
    int eid = rs_find_enum(p->mod, id.text, id.text_len);
    if (eid >= 0) {
        if (p->mod->enums[eid].type_param_count > 0) {
            RsTypeKind args[4];
            int arg_sids[4];
            size_t ac = parse_type_arg_list(p, args, arg_sids, NULL);
            eid = instantiate_generic_enum(p->mod, eid, args, arg_sids, ac, id.span);
        }
        if (out_struct_id) *out_struct_id = eid;
        return RS_TY_ENUM;
    }
    cf_micro_diag_error_at(id.span.line, id.span.col,
                           "unknown type '%.*s'",
                           (int)id.text_len, id.text);
}

static RsTypeKind parse_type(RsParser *p, int *out_struct_id) {
    return parse_type_full(p, out_struct_id, NULL, NULL, NULL);
}

static RsExpr *parse_expr(RsParser *p);
static void parse_block(RsParser *p, RsBlock *blk);

static void push_fn(RsModule *mod, RsFn fn);

typedef struct {
    const char *name;
    size_t len;
    RsTypeKind type;
    int struct_id;
} RsParseLocal;

static RsParseLocal s_parse_locals[128];
static size_t s_parse_local_count = 0;

static const RsParseLocal *find_parse_local(const char *name, size_t len) {
    for (size_t i = s_parse_local_count; i > 0; i--) {
        if (s_parse_locals[i - 1].len == len &&
            memcmp(s_parse_locals[i - 1].name, name, len) == 0) {
            return &s_parse_locals[i - 1];
        }
    }
    return NULL;
}

typedef struct {
    const char *local_name;
    size_t local_len;
    const char *fn_name;
    size_t fn_len;
    const char *cap_names[4];
    size_t cap_lens[4];
    size_t cap_count;
} RsClosureAlias;

static RsClosureAlias s_closures[64];
static size_t s_closure_count = 0;
static size_t s_closure_seq = 0;

static void collect_captures(const RsExpr *e, const RsParam *params, size_t pcount,
                             const char *cap_names[4], size_t cap_lens[4],
                             RsTypeKind cap_types[4], int cap_sids[4], size_t *cap_count) {
    if (!e || *cap_count >= 4) return;
    switch (e->kind) {
    case RS_EXPR_VAR: {
        for (size_t i = 0; i < pcount; i++) {
            if (params[i].name_len == e->u.var.len &&
                memcmp(params[i].name, e->u.var.name, e->u.var.len) == 0) return;
        }
        for (size_t i = 0; i < *cap_count; i++) {
            if (cap_lens[i] == e->u.var.len &&
                memcmp(cap_names[i], e->u.var.name, e->u.var.len) == 0) return;
        }
        const RsParseLocal *pl = find_parse_local(e->u.var.name, e->u.var.len);
        if (pl && *cap_count < 4) {
            cap_names[*cap_count] = e->u.var.name;
            cap_lens[*cap_count] = e->u.var.len;
            cap_types[*cap_count] = pl->type;
            cap_sids[*cap_count] = pl->struct_id;
            (*cap_count)++;
        }
        break;
    }
    case RS_EXPR_UNARY: collect_captures(e->u.unary.operand, params, pcount, cap_names, cap_lens, cap_types, cap_sids, cap_count); break;
    case RS_EXPR_BINARY:
        collect_captures(e->u.binary.lhs, params, pcount, cap_names, cap_lens, cap_types, cap_sids, cap_count);
        collect_captures(e->u.binary.rhs, params, pcount, cap_names, cap_lens, cap_types, cap_sids, cap_count);
        break;
    case RS_EXPR_CAST: collect_captures(e->u.cast.expr, params, pcount, cap_names, cap_lens, cap_types, cap_sids, cap_count); break;
    case RS_EXPR_CALL:
        for (size_t i = 0; i < e->u.call.args.count; i++)
            collect_captures(e->u.call.args.items[i], params, pcount, cap_names, cap_lens, cap_types, cap_sids, cap_count);
        break;
    case RS_EXPR_FIELD: collect_captures(e->u.field.base, params, pcount, cap_names, cap_lens, cap_types, cap_sids, cap_count); break;
    case RS_EXPR_INDEX:
        collect_captures(e->u.index.base, params, pcount, cap_names, cap_lens, cap_types, cap_sids, cap_count);
        collect_captures(e->u.index.index, params, pcount, cap_names, cap_lens, cap_types, cap_sids, cap_count);
        break;
    case RS_EXPR_TRY: collect_captures(e->u.try_expr.expr, params, pcount, cap_names, cap_lens, cap_types, cap_sids, cap_count); break;
    default: break;
    }
}

static void collect_captures_block(const RsBlock *blk, const RsParam *params, size_t pcount,
                                   const char *cap_names[4], size_t cap_lens[4],
                                   RsTypeKind cap_types[4], int cap_sids[4], size_t *cap_count) {
    for (size_t i = 0; i < blk->count; i++) {
        const RsStmt *s = blk->items[i];
        if (s->kind == RS_STMT_LET) collect_captures(s->u.let_s.init, params, pcount, cap_names, cap_lens, cap_types, cap_sids, cap_count);
        else if (s->kind == RS_STMT_EXPR) collect_captures(s->u.expr, params, pcount, cap_names, cap_lens, cap_types, cap_sids, cap_count);
        else if (s->kind == RS_STMT_RETURN) collect_captures(s->u.ret_expr, params, pcount, cap_names, cap_lens, cap_types, cap_sids, cap_count);
    }
    collect_captures(blk->tail, params, pcount, cap_names, cap_lens, cap_types, cap_sids, cap_count);
}

static const RsClosureAlias *find_closure_alias(const char *name, size_t len) {
    for (size_t i = s_closure_count; i > 0; i--) {
        if (s_closures[i - 1].local_len == len &&
            memcmp(s_closures[i - 1].local_name, name, len) == 0) {
            return &s_closures[i - 1];
        }
    }
    return NULL;
}

static void parse_closure_let(RsParser *p, RsBlock *blk, RsTok let_tok,
                              const char *var_name, size_t var_len) {
    RsParam tmp[16];
    size_t pcount = 0;
    if (match(p, RS_TOK_OROR)) {
        /* zero-arg closure: || expr */
    } else {
        expect(p, RS_TOK_PIPE);
        if (cur(p)->kind != RS_TOK_PIPE) {
            for (;;) {
                if (pcount >= 16) {
                    cf_micro_diag_error_at(cur(p)->span.line, cur(p)->span.col,
                                           "too many closure parameters (max 16)");
                }
                bool is_mut = match(p, RS_TOK_MUT);
                RsTok pname = expect(p, RS_TOK_ID);
                int psid = -1;
                RsTypeKind pty = RS_TY_I64;
                if (match(p, RS_TOK_COLON)) {
                    pty = parse_type(p, &psid);
                }
                tmp[pcount++] = (RsParam){
                    .name = pname.text,
                    .name_len = pname.text_len,
                    .is_mut = is_mut,
                    .type = pty,
                    .struct_id = psid,
                    .span = pname.span
                };
                if (!match(p, RS_TOK_COMMA)) break;
                if (cur(p)->kind == RS_TOK_PIPE) break;
            }
        }
        expect(p, RS_TOK_PIPE);
    }

    RsTypeKind ret_ty = RS_TY_I64;
    int ret_sid = -1;
    if (match(p, RS_TOK_ARROW)) {
        ret_ty = parse_type(p, &ret_sid);
    }

    RsFn fn;
    memset(&fn, 0, sizeof(fn));
    char *mangled = (char *)rs_alloc(&p->mod->arena, 40);
    size_t mlen = (size_t)snprintf(mangled, 40, "_rs_closure_%zu", ++s_closure_seq);
    fn.name = mangled;
    fn.name_len = mlen;
    fn.ret_type = ret_ty;
    fn.ret_struct_id = ret_sid;
    fn.span = let_tok.span;
    const char *cap_names[4] = {0};
    size_t cap_lens[4] = {0};
    RsTypeKind cap_types[4] = {0};
    int cap_sids[4] = {0};
    size_t cap_count = 0;
    if (cur(p)->kind == RS_TOK_LBRACE) {
        parse_block(p, &fn.body);
    } else {
        fn.body.tail = parse_expr(p);
    }
    expect(p, RS_TOK_SEMI);
    collect_captures_block(&fn.body, tmp, pcount, cap_names, cap_lens, cap_types, cap_sids, &cap_count);
    for (size_t ci = 0; ci < cap_count && pcount < 16; ci++) {
        tmp[pcount++] = (RsParam){
            .name = cap_names[ci],
            .name_len = cap_lens[ci],
            .type = (cap_types[ci] == RS_TY_INFER) ? RS_TY_I64 : cap_types[ci],
            .struct_id = cap_sids[ci],
            .span = let_tok.span
        };
    }
    fn.param_count = pcount;
    if (pcount > 0) {
        fn.params = (RsParam *)rs_alloc(&p->mod->arena, pcount * sizeof(RsParam));
        memcpy(fn.params, tmp, pcount * sizeof(RsParam));
    }
    push_fn(p->mod, fn);

    if (s_closure_count < 64) {
        RsClosureAlias ca;
        memset(&ca, 0, sizeof(ca));
        ca.local_name = var_name;
        ca.local_len = var_len;
        ca.fn_name = mangled;
        ca.fn_len = mlen;
        ca.cap_count = cap_count;
        for (size_t ci = 0; ci < cap_count; ci++) {
            ca.cap_names[ci] = cap_names[ci];
            ca.cap_lens[ci] = cap_lens[ci];
        }
        s_closures[s_closure_count++] = ca;
    }
    (void)blk;
}

static RsExpr *parse_struct_lit_body(RsParser *p, int sid, const char *tname,
                                     size_t tlen, RsSpan span) {
    advance(p); /* '{' */
    RsFieldInit tmp[64];
    size_t count = 0;
    RsExpr *update_base = NULL;
    while (cur(p)->kind != RS_TOK_RBRACE && cur(p)->kind != RS_TOK_EOF) {
        if (match(p, RS_TOK_DOTDOT)) {
            update_base = parse_expr(p);
            (void)match(p, RS_TOK_COMMA);
            break;
        }
        if (count >= 64) {
            cf_micro_diag_error_at(cur(p)->span.line, cur(p)->span.col,
                                   "too many struct field initializers (max 64)");
        }
        RsTok fname = expect(p, RS_TOK_ID);
        RsExpr *fval = NULL;
        if (match(p, RS_TOK_COLON)) {
            fval = parse_expr(p);
        } else {
            fval = rs_new_expr(&p->mod->arena, RS_EXPR_VAR, fname.span);
            fval->u.var.name = fname.text;
            fval->u.var.len = fname.text_len;
            fval->struct_id = -1;
        }
        tmp[count++] = (RsFieldInit){
            .name = fname.text,
            .name_len = fname.text_len,
            .value = fval,
            .span = fname.span
        };
        if (!match(p, RS_TOK_COMMA)) break;
    }
    expect(p, RS_TOK_RBRACE);
    if (update_base && sid >= 0 && (size_t)sid < p->mod->struct_count) {
        const RsStructDef *sd = &p->mod->structs[sid];
        for (size_t fi = 0; fi < sd->field_count && count < 64; fi++) {
            const RsStructField *sf = &sd->fields[fi];
            bool found = false;
            for (size_t k = 0; k < count; k++) {
                if (tmp[k].name_len == sf->name_len &&
                    memcmp(tmp[k].name, sf->name, sf->name_len) == 0) {
                    found = true;
                    break;
                }
            }
            if (!found) {
                RsExpr *fe = rs_new_expr(&p->mod->arena, RS_EXPR_FIELD, span);
                fe->u.field.base = update_base;
                fe->u.field.name = sf->name;
                fe->u.field.name_len = sf->name_len;
                fe->struct_id = -1;
                tmp[count++] = (RsFieldInit){
                    .name = sf->name,
                    .name_len = sf->name_len,
                    .value = fe,
                    .span = span
                };
            }
        }
    }
    RsExpr *e = rs_new_expr(&p->mod->arena, RS_EXPR_STRUCT_LIT, span);
    e->type = RS_TY_STRUCT;
    e->struct_id = sid;
    e->u.struct_lit.name = tname;
    e->u.struct_lit.name_len = tlen;
    e->u.struct_lit.struct_id = sid;
    e->u.struct_lit.field_count = count;
    if (count > 0) {
        e->u.struct_lit.fields = (RsFieldInit *)rs_alloc(
            &p->mod->arena, count * sizeof(RsFieldInit));
        memcpy(e->u.struct_lit.fields, tmp, count * sizeof(RsFieldInit));
    }
    return e;
}

static RsExpr *parse_primary(RsParser *p) {
    RsTok tok = *cur(p);
    if (tok.kind == RS_TOK_INT) {
        advance(p);
        RsExpr *e = rs_new_expr(&p->mod->arena, RS_EXPR_INT, tok.span);
        e->u.int_lit.val = tok.int_val;
        e->u.int_lit.suffix = tok.suffix_type;
        e->type = tok.suffix_type;
        return e;
    }
    if (tok.kind == RS_TOK_FLOAT) {
        advance(p);
        RsExpr *e = rs_new_expr(&p->mod->arena, RS_EXPR_FLOAT, tok.span);
        e->u.float_lit.val = tok.float_val;
        e->u.float_lit.suffix = tok.suffix_type ? tok.suffix_type : RS_TY_F64;
        e->type = e->u.float_lit.suffix;
        return e;
    }
    if (tok.kind == RS_TOK_TRUE || tok.kind == RS_TOK_FALSE) {
        advance(p);
        RsExpr *e = rs_new_expr(&p->mod->arena, RS_EXPR_BOOL, tok.span);
        e->u.bool_val = (tok.kind == RS_TOK_TRUE);
        e->type = RS_TY_BOOL;
        return e;
    }
    if (tok.kind == RS_TOK_BSTR) {
        advance(p);
        RsExpr *e = rs_new_expr(&p->mod->arena, RS_EXPR_BSTR, tok.span);
        e->u.bstr_lit.ptr = tok.text;
        e->u.bstr_lit.len = tok.text_len;
        e->u.bstr_lit.byte_len = (size_t)tok.int_val;
        e->type = RS_TY_SLICE;
        e->elem_type = RS_TY_U8;
        e->elem_struct_id = -1;
        e->struct_id = rs_intern_slice(p->mod, RS_TY_U8, -1, false);
        return e;
    }
    if (tok.kind == RS_TOK_STR) {
        advance(p);
        RsExpr *e = rs_new_expr(&p->mod->arena, RS_EXPR_STR, tok.span);
        e->u.str_lit.ptr = tok.text;
        e->u.str_lit.len = tok.text_len;
        return e;
    }
    if (tok.kind == RS_TOK_LBRACKET) {
        advance(p);
        if (cur(p)->kind == RS_TOK_RBRACKET) {
            advance(p);
            RsExpr *e = rs_new_expr(&p->mod->arena, RS_EXPR_ARRAY_LIT, tok.span);
            e->type = RS_TY_ARRAY;
            return e;
        }
        RsExpr *first = parse_expr(p);
        if (match(p, RS_TOK_SEMI)) {
            RsTok cnt = expect(p, RS_TOK_INT);
            expect(p, RS_TOK_RBRACKET);
            RsExpr *e = rs_new_expr(&p->mod->arena, RS_EXPR_ARRAY_REPEAT, tok.span);
            e->type = RS_TY_ARRAY;
            e->array_len = (size_t)cnt.int_val;
            e->u.array_repeat.val = first;
            e->u.array_repeat.count = (size_t)cnt.int_val;
            return e;
        }
        RsExpr *e = rs_new_expr(&p->mod->arena, RS_EXPR_ARRAY_LIT, tok.span);
        e->type = RS_TY_ARRAY;
        rs_expr_list_push(&p->mod->arena, &e->u.array_lit.elems, first);
        while (match(p, RS_TOK_COMMA)) {
            if (cur(p)->kind == RS_TOK_RBRACKET) break;
            rs_expr_list_push(&p->mod->arena, &e->u.array_lit.elems, parse_expr(p));
        }
        e->array_len = e->u.array_lit.elems.count;
        expect(p, RS_TOK_RBRACKET);
        return e;
    }
    if (tok.kind == RS_TOK_MATCH) {
        advance(p);
        RsExpr *e = rs_new_expr(&p->mod->arena, RS_EXPR_MATCH, tok.span);
        e->u.match_expr.subject = parse_expr(p);
        expect(p, RS_TOK_LBRACE);
        RsMatchArm tmp_arms[64];
        size_t arm_count = 0;
        while (cur(p)->kind != RS_TOK_RBRACE && cur(p)->kind != RS_TOK_EOF) {
            if (arm_count >= 64) {
                cf_micro_diag_error_at(cur(p)->span.line, cur(p)->span.col,
                                       "too many match arms (max 64)");
            }
            RsSpan aspan = cur(p)->span;
            RsMatchPat tmp_pats[16];
            size_t pat_count = 0;
            for (;;) {
                if (pat_count >= 16) {
                    cf_micro_diag_error_at(cur(p)->span.line, cur(p)->span.col,
                                           "too many patterns in match arm (max 16)");
                }
                RsMatchPat pat;
                memset(&pat, 0, sizeof(pat));
                if (cur(p)->kind == RS_TOK_ID &&
                    cur(p)->text_len == 1 && cur(p)->text[0] == '_') {
                    advance(p);
                    pat.is_wildcard = true;
                } else {
                    pat.lo = parse_primary(p);
                    if (pat.lo->kind == RS_EXPR_PATH && pat.lo->u.path.is_call &&
                        pat.lo->u.path.args.count == 1 &&
                        pat.lo->u.path.args.items[0]->kind == RS_EXPR_VAR) {
                        pat.bind_name = pat.lo->u.path.args.items[0]->u.var.name;
                        pat.bind_len = pat.lo->u.path.args.items[0]->u.var.len;
                    } else if (match(p, RS_TOK_DOTDOTEQ)) {
                        pat.is_range = true;
                        pat.hi = parse_primary(p);
                    }
                }
                tmp_pats[pat_count++] = pat;
                if (!match(p, RS_TOK_PIPE)) break;
            }
            RsExpr *guard = NULL;
            if (match(p, RS_TOK_IF)) {
                guard = parse_expr(p);
            }
            expect(p, RS_TOK_FATARROW);
            RsExpr *body = parse_expr(p);
            RsMatchArm arm;
            memset(&arm, 0, sizeof(arm));
            arm.span = aspan;
            arm.pat_count = pat_count;
            arm.pats = (RsMatchPat *)rs_alloc(&p->mod->arena, pat_count * sizeof(RsMatchPat));
            memcpy(arm.pats, tmp_pats, pat_count * sizeof(RsMatchPat));
            arm.guard = guard;
            arm.body = body;
            tmp_arms[arm_count++] = arm;
            if (!match(p, RS_TOK_COMMA)) break;
        }
        expect(p, RS_TOK_RBRACE);
        e->u.match_expr.arm_count = arm_count;
        if (arm_count > 0) {
            e->u.match_expr.arms = (RsMatchArm *)rs_alloc(
                &p->mod->arena, arm_count * sizeof(RsMatchArm));
            memcpy(e->u.match_expr.arms, tmp_arms, arm_count * sizeof(RsMatchArm));
        }
        return e;
    }
    if (tok.kind == RS_TOK_LPAREN) {
        advance(p);
        RsExpr *first = parse_expr(p);
        if (match(p, RS_TOK_COMMA)) {
            RsExpr *t = rs_new_expr(&p->mod->arena, RS_EXPR_TUPLE_LIT, tok.span);
            t->type = RS_TY_TUPLE;
            t->struct_id = -1;
            rs_expr_list_push(&p->mod->arena, &t->u.tuple_lit.elems, first);
            if (cur(p)->kind != RS_TOK_RPAREN) {
                for (;;) {
                    rs_expr_list_push(&p->mod->arena, &t->u.tuple_lit.elems, parse_expr(p));
                    if (!match(p, RS_TOK_COMMA)) break;
                    if (cur(p)->kind == RS_TOK_RPAREN) break;
                }
            }
            expect(p, RS_TOK_RPAREN);
            return t;
        }
        expect(p, RS_TOK_RPAREN);
        return first;
    }
    if (tok.kind == RS_TOK_IF) {
        advance(p);
        RsExpr *e = rs_new_expr(&p->mod->arena, RS_EXPR_IF, tok.span);
        e->u.if_expr.cond = parse_expr(p);
        parse_block(p, &e->u.if_expr.then_blk);
        if (match(p, RS_TOK_ELSE)) {
            e->u.if_expr.has_else = true;
            if (cur(p)->kind == RS_TOK_IF) {
                RsExpr *nested = parse_primary(p);
                e->u.if_expr.else_blk.tail = nested;
            } else {
                parse_block(p, &e->u.if_expr.else_blk);
            }
        }
        return e;
    }
    if (tok.kind == RS_TOK_ID) {
        advance(p);
        if (tok.text_len == 7 && memcmp(tok.text, "size_of", 7) == 0 &&
            cur(p)->kind == RS_TOK_COLONCOLON) {
            advance(p);
            expect(p, RS_TOK_LT);
            int tsid = -1;
            RsTypeKind tety = RS_TY_INFER;
            int tesid = -1;
            size_t talen = 0;
            RsTypeKind tty = parse_type_full(p, &tsid, &tety, &tesid, &talen);
            expect(p, RS_TOK_GT);
            expect(p, RS_TOK_LPAREN);
            expect(p, RS_TOK_RPAREN);
            RsExpr *sz = rs_new_expr(&p->mod->arena, RS_EXPR_SIZEOF, tok.span);
            sz->type = RS_TY_USIZE;
            sz->struct_id = tsid;
            sz->u.sizeof_elem = tety;
            sz->elem_type = tty;
            sz->elem_struct_id = tesid;
            sz->array_len = talen;
            return sz;
        }
        if (match(p, RS_TOK_COLONCOLON)) {
            const char *tname = tok.text;
            size_t tlen = tok.text_len;
            if (cur(p)->kind == RS_TOK_LT) {
                RsTypeKind args[4];
                int arg_sids[4];
                size_t const_args[4] = {0};
                size_t ac = parse_type_arg_list(p, args, arg_sids, const_args);
                int gsid = rs_find_struct(p->mod, tname, tlen);
                int geid = rs_find_enum(p->mod, tname, tlen);
                if (gsid >= 0 && p->mod->structs[gsid].type_param_count > 0) {
                    int sid = instantiate_generic_struct(p->mod, gsid, args, arg_sids, const_args, ac, tok.span);
                    tname = p->mod->structs[sid].name;
                    tlen = p->mod->structs[sid].name_len;
                    if (cur(p)->kind == RS_TOK_LBRACE) {
                        return parse_struct_lit_body(p, sid, tname, tlen, tok.span);
                    }
                } else if (geid >= 0 && p->mod->enums[geid].type_param_count > 0) {
                    int eid = instantiate_generic_enum(p->mod, geid, args, arg_sids, ac, tok.span);
                    tname = p->mod->enums[eid].name;
                    tlen = p->mod->enums[eid].name_len;
                } else {
                    cf_micro_diag_error_at(tok.span.line, tok.span.col,
                                           "'%.*s' is not a generic struct or enum",
                                           (int)tlen, tname);
                }
                expect(p, RS_TOK_COLONCOLON);
            }
            RsTok member = expect(p, RS_TOK_ID);
            RsExpr *e = rs_new_expr(&p->mod->arena, RS_EXPR_PATH, tok.span);
            e->struct_id = -1;
            e->u.path.type_name = tname;
            e->u.path.type_len = tlen;
            e->u.path.member = member.text;
            e->u.path.member_len = member.text_len;
            if (match(p, RS_TOK_LPAREN)) {
                e->u.path.is_call = true;
                if (cur(p)->kind != RS_TOK_RPAREN) {
                    for (;;) {
                        rs_expr_list_push(&p->mod->arena, &e->u.path.args, parse_expr(p));
                        if (!match(p, RS_TOK_COMMA)) break;
                        if (cur(p)->kind == RS_TOK_RPAREN) break;
                    }
                }
                expect(p, RS_TOK_RPAREN);
            }
            return e;
        }
        if (cur(p)->kind == RS_TOK_BANG &&
            ((tok.text_len == 7 && memcmp(tok.text, "println", 7) == 0) ||
             (tok.text_len == 5 && memcmp(tok.text, "print", 5) == 0))) {
            bool no_nl = (tok.text_len == 5);
            advance(p);
            expect(p, RS_TOK_LPAREN);
            RsExpr *e = rs_new_expr(&p->mod->arena, RS_EXPR_PRINTLN, tok.span);
            e->type = RS_TY_VOID;
            RsTok fmt = expect(p, RS_TOK_STR);
            e->u.println.fmt = fmt.text;
            e->u.println.fmt_len = fmt.text_len;
            e->u.println.no_newline = no_nl;
            while (match(p, RS_TOK_COMMA)) {
                if (cur(p)->kind == RS_TOK_RPAREN) break;
                rs_expr_list_push(&p->mod->arena, &e->u.println.args, parse_expr(p));
            }
            expect(p, RS_TOK_RPAREN);
            return e;
        }
        if (cur(p)->kind == RS_TOK_BANG &&
            tok.text_len == 7 && memcmp(tok.text, "matches", 7) == 0) {
            advance(p);
            expect(p, RS_TOK_LPAREN);
            RsExpr *subj = parse_expr(p);
            expect(p, RS_TOK_COMMA);
            RsMatchPat pats[16];
            size_t pc = 0;
            for (;;) {
                if (pc >= 16) {
                    cf_micro_diag_error_at(cur(p)->span.line, cur(p)->span.col,
                                           "too many patterns in matches! (max 16)");
                }
                if (cur(p)->kind == RS_TOK_ID &&
                    cur(p)->text_len == 1 && cur(p)->text[0] == '_') {
                    advance(p);
                    pats[pc++] = (RsMatchPat){ .is_wildcard = true };
                } else {
                    RsExpr *lo = parse_expr(p);
                    if (match(p, RS_TOK_DOTDOTEQ)) {
                        RsExpr *hi = parse_expr(p);
                        pats[pc++] = (RsMatchPat){ .is_range = true, .lo = lo, .hi = hi };
                    } else {
                        pats[pc++] = (RsMatchPat){ .lo = lo };
                    }
                }
                if (!match(p, RS_TOK_PIPE)) break;
            }
            (void)match(p, RS_TOK_COMMA);
            expect(p, RS_TOK_RPAREN);
            RsExpr *me = rs_new_expr(&p->mod->arena, RS_EXPR_MATCH, tok.span);
            me->type = RS_TY_BOOL;
            me->struct_id = -1;
            me->u.match_expr.subject = subj;
            me->u.match_expr.arm_count = 2;
            me->u.match_expr.arms = (RsMatchArm *)rs_alloc(&p->mod->arena, 2 * sizeof(RsMatchArm));
            RsMatchPat *ap = (RsMatchPat *)rs_alloc(&p->mod->arena, pc * sizeof(RsMatchPat));
            memcpy(ap, pats, pc * sizeof(RsMatchPat));
            RsExpr *tv = rs_new_expr(&p->mod->arena, RS_EXPR_BOOL, tok.span);
            tv->type = RS_TY_BOOL; tv->u.bool_val = true;
            RsExpr *fv = rs_new_expr(&p->mod->arena, RS_EXPR_BOOL, tok.span);
            fv->type = RS_TY_BOOL; fv->u.bool_val = false;
            RsMatchPat *wp = (RsMatchPat *)rs_alloc(&p->mod->arena, sizeof(RsMatchPat));
            *wp = (RsMatchPat){ .is_wildcard = true };
            me->u.match_expr.arms[0] = (RsMatchArm){ .pats = ap, .pat_count = pc, .body = tv, .span = tok.span };
            me->u.match_expr.arms[1] = (RsMatchArm){ .pats = wp, .pat_count = 1, .body = fv, .span = tok.span };
            return me;
        }
        if (cur(p)->kind == RS_TOK_BANG &&
            tok.text_len == 6 && memcmp(tok.text, "assert", 6) == 0) {
            advance(p);
            expect(p, RS_TOK_LPAREN);
            RsExpr *cond = parse_expr(p);
            expect(p, RS_TOK_RPAREN);
            RsExpr *e = rs_new_expr(&p->mod->arena, RS_EXPR_ASSERT, tok.span);
            e->type = RS_TY_VOID;
            e->u.assert_expr.cond = cond;
            return e;
        }
        if (cur(p)->kind == RS_TOK_BANG &&
            tok.text_len == 9 && memcmp(tok.text, "assert_eq", 9) == 0) {
            advance(p);
            expect(p, RS_TOK_LPAREN);
            RsExpr *lhs = parse_expr(p);
            expect(p, RS_TOK_COMMA);
            RsExpr *rhs = parse_expr(p);
            (void)match(p, RS_TOK_COMMA);
            expect(p, RS_TOK_RPAREN);
            RsExpr *eq = rs_new_expr(&p->mod->arena, RS_EXPR_BINARY, tok.span);
            eq->u.binary.op = RS_BIN_EQ;
            eq->u.binary.lhs = lhs;
            eq->u.binary.rhs = rhs;
            RsExpr *e = rs_new_expr(&p->mod->arena, RS_EXPR_ASSERT, tok.span);
            e->type = RS_TY_VOID;
            e->u.assert_expr.cond = eq;
            return e;
        }
        if (cur(p)->kind == RS_TOK_BANG &&
            tok.text_len == 9 && memcmp(tok.text, "assert_ne", 9) == 0) {
            advance(p);
            expect(p, RS_TOK_LPAREN);
            RsExpr *lhs = parse_expr(p);
            expect(p, RS_TOK_COMMA);
            RsExpr *rhs = parse_expr(p);
            (void)match(p, RS_TOK_COMMA);
            expect(p, RS_TOK_RPAREN);
            RsExpr *ne = rs_new_expr(&p->mod->arena, RS_EXPR_BINARY, tok.span);
            ne->u.binary.op = RS_BIN_NEQ;
            ne->u.binary.lhs = lhs;
            ne->u.binary.rhs = rhs;
            RsExpr *e = rs_new_expr(&p->mod->arena, RS_EXPR_ASSERT, tok.span);
            e->type = RS_TY_VOID;
            e->u.assert_expr.cond = ne;
            return e;
        }
        if (cur(p)->kind == RS_TOK_BANG &&
            ((tok.text_len == 5 && memcmp(tok.text, "panic", 5) == 0) ||
             (tok.text_len == 4 && memcmp(tok.text, "todo", 4) == 0) ||
             (tok.text_len == 13 && memcmp(tok.text, "unimplemented", 13) == 0))) {
            advance(p);
            expect(p, RS_TOK_LPAREN);
            while (cur(p)->kind != RS_TOK_RPAREN && cur(p)->kind != RS_TOK_EOF) advance(p);
            expect(p, RS_TOK_RPAREN);
            RsExpr *f = rs_new_expr(&p->mod->arena, RS_EXPR_BOOL, tok.span);
            f->type = RS_TY_BOOL;
            f->u.bool_val = false;
            RsExpr *e = rs_new_expr(&p->mod->arena, RS_EXPR_ASSERT, tok.span);
            e->type = RS_TY_VOID;
            e->u.assert_expr.cond = f;
            return e;
        }
        if (match(p, RS_TOK_LPAREN)) {
            RsExpr *e = rs_new_expr(&p->mod->arena, RS_EXPR_CALL, tok.span);
            const RsClosureAlias *ca = find_closure_alias(tok.text, tok.text_len);
            if (ca) {
                e->u.call.name = ca->fn_name;
                e->u.call.name_len = ca->fn_len;
            } else {
                e->u.call.name = tok.text;
                e->u.call.name_len = tok.text_len;
            }
            if (cur(p)->kind != RS_TOK_RPAREN) {
                for (;;) {
                    rs_expr_list_push(&p->mod->arena, &e->u.call.args, parse_expr(p));
                    if (!match(p, RS_TOK_COMMA)) break;
                    if (cur(p)->kind == RS_TOK_RPAREN) break;
                }
            }
            expect(p, RS_TOK_RPAREN);
            if (ca) {
                for (size_t ci = 0; ci < ca->cap_count; ci++) {
                    RsExpr *ce = rs_new_expr(&p->mod->arena, RS_EXPR_VAR, tok.span);
                    ce->u.var.name = ca->cap_names[ci];
                    ce->u.var.len = ca->cap_lens[ci];
                    ce->struct_id = -1;
                    rs_expr_list_push(&p->mod->arena, &e->u.call.args, ce);
                }
            }
            return e;
        }
        if (cur(p)->kind == RS_TOK_LBRACE &&
            s_impl_self_name && tok.text_len == 4 && memcmp(tok.text, "Self", 4) == 0 &&
            rs_find_struct(p->mod, s_impl_self_name, s_impl_self_len) >= 0) {
            int sid = rs_find_struct(p->mod, s_impl_self_name, s_impl_self_len);
            return parse_struct_lit_body(p, sid, s_impl_self_name, s_impl_self_len, tok.span);
        }
        if (cur(p)->kind == RS_TOK_LBRACE &&
            rs_find_struct(p->mod, tok.text, tok.text_len) >= 0) {
            int sid = rs_find_struct(p->mod, tok.text, tok.text_len);
            return parse_struct_lit_body(p, sid, tok.text, tok.text_len, tok.span);
        }
        RsExpr *e = rs_new_expr(&p->mod->arena, RS_EXPR_VAR, tok.span);
        e->u.var.name = tok.text;
        e->u.var.len = tok.text_len;
        e->struct_id = -1;
        return e;
    }

    cf_micro_diag_error_at(tok.span.line, tok.span.col,
                           "expected expression, got %s", rs_tok_name(tok.kind));
}

static RsExpr *parse_postfix(RsParser *p) {
    RsExpr *e = parse_primary(p);
    for (;;) {
        if (match(p, RS_TOK_DOT)) {
            if (cur(p)->kind == RS_TOK_INT) {
                RsTok idx = *cur(p);
                advance(p);
                RsExpr *ti = rs_new_expr(&p->mod->arena, RS_EXPR_TUPLE_INDEX, idx.span);
                ti->u.tuple_index.base = e;
                ti->u.tuple_index.index = (size_t)idx.int_val;
                ti->struct_id = -1;
                e = ti;
                continue;
            }
            RsTok fname = expect(p, RS_TOK_ID);
            if (match(p, RS_TOK_LPAREN)) {
                RsExpr *mc = rs_new_expr(&p->mod->arena, RS_EXPR_METHOD_CALL, fname.span);
                mc->u.method_call.receiver = e;
                mc->u.method_call.name = fname.text;
                mc->u.method_call.name_len = fname.text_len;
                mc->u.method_call.recv_struct_id = -1;
                mc->struct_id = -1;
                if (cur(p)->kind != RS_TOK_RPAREN) {
                    for (;;) {
                        rs_expr_list_push(&p->mod->arena, &mc->u.method_call.args, parse_expr(p));
                        if (!match(p, RS_TOK_COMMA)) break;
                        if (cur(p)->kind == RS_TOK_RPAREN) break;
                    }
                }
                expect(p, RS_TOK_RPAREN);
                e = mc;
            } else {
                RsExpr *f = rs_new_expr(&p->mod->arena, RS_EXPR_FIELD, fname.span);
                f->u.field.base = e;
                f->u.field.name = fname.text;
                f->u.field.name_len = fname.text_len;
                f->struct_id = -1;
                e = f;
            }
        } else if (match(p, RS_TOK_LBRACKET)) {
            RsSpan ispan = cur(p)->span;
            RsExpr *lo = NULL, *hi = NULL;
            bool is_range = false;
            if (match(p, RS_TOK_DOTDOT)) {
                is_range = true;
                if (cur(p)->kind != RS_TOK_RBRACKET) hi = parse_expr(p);
            } else {
                lo = parse_expr(p);
                if (match(p, RS_TOK_DOTDOT)) {
                    is_range = true;
                    if (cur(p)->kind != RS_TOK_RBRACKET) hi = parse_expr(p);
                }
            }
            expect(p, RS_TOK_RBRACKET);
            RsExpr *ie = rs_new_expr(&p->mod->arena, RS_EXPR_INDEX, ispan);
            ie->u.index.base = e;
            ie->u.index.index = lo;
            ie->u.index.hi = hi;
            ie->u.index.is_range = is_range;
            ie->struct_id = -1;
            e = ie;
        } else if (match(p, RS_TOK_QUESTION)) {
            RsExpr *te = rs_new_expr(&p->mod->arena, RS_EXPR_TRY, cur(p)->span);
            te->u.try_expr.expr = e;
            te->u.try_expr.ok_variant = -1;
            te->struct_id = -1;
            e = te;
        } else {
            break;
        }
    }
    return e;
}

static RsExpr *parse_unary(RsParser *p) {
    RsTok tok = *cur(p);
    if (tok.kind == RS_TOK_AMP) {
        advance(p);
        bool is_mut = match(p, RS_TOK_MUT);
        RsExpr *e = rs_new_expr(&p->mod->arena, RS_EXPR_BORROW, tok.span);
        e->struct_id = -1;
        e->u.borrow.is_mut = is_mut;
        e->u.borrow.expr = parse_unary(p);
        return e;
    }
    if (tok.kind == RS_TOK_STAR) {
        advance(p);
        RsExpr *e = rs_new_expr(&p->mod->arena, RS_EXPR_UNARY, tok.span);
        e->u.unary.op = RS_UN_DEREF;
        e->u.unary.operand = parse_unary(p);
        e->struct_id = -1;
        return e;
    }
    if (tok.kind == RS_TOK_MINUS || tok.kind == RS_TOK_BANG || tok.kind == RS_TOK_TILDE) {
        advance(p);
        RsExpr *e = rs_new_expr(&p->mod->arena, RS_EXPR_UNARY, tok.span);
        e->u.unary.op = (tok.kind == RS_TOK_MINUS) ? RS_UN_NEG :
                        (tok.kind == RS_TOK_BANG)  ? RS_UN_NOT : RS_UN_BITNOT;
        e->u.unary.operand = parse_unary(p);
        return e;
    }
    RsExpr *e = parse_postfix(p);
    while (cur(p)->kind == RS_TOK_AS) {
        RsSpan span = cur(p)->span;
        advance(p);
        RsExpr *cast = rs_new_expr(&p->mod->arena, RS_EXPR_CAST, span);
        cast->u.cast.expr = e;
        int tsid = -1;
        cast->u.cast.target = parse_type(p, &tsid);
        cast->u.cast.target_struct_id = tsid;
        cast->type = cast->u.cast.target;
        cast->struct_id = tsid;
        e = cast;
    }
    return e;
}

static int bin_prec(RsTokKind kind, RsBinaryOp *out_op) {
    switch (kind) {
    case RS_TOK_OROR:    *out_op = RS_BIN_OR;     return 1;
    case RS_TOK_ANDAND:  *out_op = RS_BIN_AND;    return 2;
    case RS_TOK_EQEQ:    *out_op = RS_BIN_EQ;     return 3;
    case RS_TOK_NEQ:     *out_op = RS_BIN_NEQ;    return 3;
    case RS_TOK_LT:      *out_op = RS_BIN_LT;     return 3;
    case RS_TOK_LE:      *out_op = RS_BIN_LE;     return 3;
    case RS_TOK_GT:      *out_op = RS_BIN_GT;     return 3;
    case RS_TOK_GE:      *out_op = RS_BIN_GE;     return 3;
    case RS_TOK_PIPE:    *out_op = RS_BIN_BITOR;  return 4;
    case RS_TOK_CARET:   *out_op = RS_BIN_BITXOR; return 5;
    case RS_TOK_AMP:     *out_op = RS_BIN_BITAND; return 6;
    case RS_TOK_SHL:     *out_op = RS_BIN_SHL;    return 7;
    case RS_TOK_SHR:     *out_op = RS_BIN_SHR;    return 7;
    case RS_TOK_PLUS:    *out_op = RS_BIN_ADD;    return 8;
    case RS_TOK_MINUS:   *out_op = RS_BIN_SUB;    return 8;
    case RS_TOK_STAR:    *out_op = RS_BIN_MUL;    return 9;
    case RS_TOK_SLASH:   *out_op = RS_BIN_DIV;    return 9;
    case RS_TOK_PERCENT: *out_op = RS_BIN_MOD;    return 9;
    default: return -1;
    }
}

static RsExpr *parse_bin(RsParser *p, int min_prec) {
    RsExpr *lhs = parse_unary(p);
    for (;;) {
        RsBinaryOp op;
        int prec = bin_prec(cur(p)->kind, &op);
        if (prec < min_prec) break;
        RsSpan span = cur(p)->span;
        advance(p);
        RsExpr *rhs = parse_bin(p, prec + 1);
        RsExpr *bin = rs_new_expr(&p->mod->arena, RS_EXPR_BINARY, span);
        bin->u.binary.op = op;
        bin->u.binary.lhs = lhs;
        bin->u.binary.rhs = rhs;
        lhs = bin;
    }
    return lhs;
}

static RsExpr *parse_expr(RsParser *p) {
    return parse_bin(p, 1);
}

static bool tok_to_assign_op(RsTokKind kind, RsAssignOp *out) {
    switch (kind) {
    case RS_TOK_EQ:        *out = RS_ASSIGN_EQ;     return true;
    case RS_TOK_PLUSEQ:    *out = RS_ASSIGN_ADD;    return true;
    case RS_TOK_MINUSEQ:   *out = RS_ASSIGN_SUB;    return true;
    case RS_TOK_STAREQ:    *out = RS_ASSIGN_MUL;    return true;
    case RS_TOK_SLASHEQ:   *out = RS_ASSIGN_DIV;    return true;
    case RS_TOK_PERCENTEQ: *out = RS_ASSIGN_MOD;    return true;
    case RS_TOK_AMPEQ:     *out = RS_ASSIGN_BITAND; return true;
    case RS_TOK_PIPEEQ:    *out = RS_ASSIGN_BITOR;  return true;
    case RS_TOK_CARETEQ:   *out = RS_ASSIGN_BITXOR; return true;
    case RS_TOK_SHLEQ:     *out = RS_ASSIGN_SHL;    return true;
    case RS_TOK_SHREQ:     *out = RS_ASSIGN_SHR;    return true;
    default: return false;
    }
}

static RsExpr *make_match_test_expr(RsParser *p, const char *tmp_name, size_t tmp_len,
                                    RsExpr *pat_path, RsSpan span) {
    RsExpr *subj = rs_new_expr(&p->mod->arena, RS_EXPR_VAR, span);
    subj->u.var.name = tmp_name;
    subj->u.var.len = tmp_len;
    subj->struct_id = -1;

    RsExpr *me = rs_new_expr(&p->mod->arena, RS_EXPR_MATCH, span);
    me->u.match_expr.subject = subj;
    me->u.match_expr.arm_count = 2;
    me->u.match_expr.arms = (RsMatchArm *)rs_alloc(&p->mod->arena, 2 * sizeof(RsMatchArm));

    RsExpr *t_lit = rs_new_expr(&p->mod->arena, RS_EXPR_BOOL, span);
    t_lit->type = RS_TY_BOOL;
    t_lit->u.bool_val = true;
    RsMatchPat *p0 = (RsMatchPat *)rs_alloc(&p->mod->arena, sizeof(RsMatchPat));
    *p0 = (RsMatchPat){ .lo = pat_path };
    me->u.match_expr.arms[0] = (RsMatchArm){ .pats = p0, .pat_count = 1, .body = t_lit, .span = span };

    RsExpr *f_lit = rs_new_expr(&p->mod->arena, RS_EXPR_BOOL, span);
    f_lit->type = RS_TY_BOOL;
    f_lit->u.bool_val = false;
    RsMatchPat *p1 = (RsMatchPat *)rs_alloc(&p->mod->arena, sizeof(RsMatchPat));
    *p1 = (RsMatchPat){ .is_wildcard = true };
    me->u.match_expr.arms[1] = (RsMatchArm){ .pats = p1, .pat_count = 1, .body = f_lit, .span = span };
    return me;
}

static RsStmt *make_bind_extract_stmt(RsParser *p, const char *tmp_name, size_t tmp_len,
                                      RsExpr *pat_path, const char *bind_name, size_t bind_len,
                                      RsTypeKind bind_ty, int bind_sid, RsSpan span) {
    RsExpr *subj = rs_new_expr(&p->mod->arena, RS_EXPR_VAR, span);
    subj->u.var.name = tmp_name;
    subj->u.var.len = tmp_len;
    subj->struct_id = -1;

    RsExpr *bvar = rs_new_expr(&p->mod->arena, RS_EXPR_VAR, span);
    bvar->u.var.name = bind_name;
    bvar->u.var.len = bind_len;
    bvar->struct_id = -1;

    RsExpr *zero = rs_new_expr(&p->mod->arena, RS_EXPR_INT, span);
    zero->type = (bind_ty == RS_TY_BOOL) ? RS_TY_BOOL : RS_TY_I64;
    zero->u.int_lit.val = 0;

    RsExpr *me = rs_new_expr(&p->mod->arena, RS_EXPR_MATCH, span);
    me->u.match_expr.subject = subj;
    me->u.match_expr.arm_count = 2;
    me->u.match_expr.arms = (RsMatchArm *)rs_alloc(&p->mod->arena, 2 * sizeof(RsMatchArm));

    RsMatchPat *p0 = (RsMatchPat *)rs_alloc(&p->mod->arena, sizeof(RsMatchPat));
    *p0 = (RsMatchPat){ .lo = pat_path, .bind_name = bind_name, .bind_len = bind_len };
    me->u.match_expr.arms[0] = (RsMatchArm){ .pats = p0, .pat_count = 1, .body = bvar, .span = span };

    RsMatchPat *p1 = (RsMatchPat *)rs_alloc(&p->mod->arena, sizeof(RsMatchPat));
    *p1 = (RsMatchPat){ .is_wildcard = true };
    me->u.match_expr.arms[1] = (RsMatchArm){ .pats = p1, .pat_count = 1, .body = zero, .span = span };

    RsStmt *ls = rs_new_stmt(&p->mod->arena, RS_STMT_LET, span);
    ls->u.let_s.name = bind_name;
    ls->u.let_s.name_len = bind_len;
    ls->u.let_s.type = bind_ty;
    ls->u.let_s.struct_id = bind_sid;
    ls->u.let_s.init = me;
    return ls;
}

static void prepend_stmt(RsArena *arena, RsBlock *blk, RsStmt *s) {
    RsBlock nb;
    memset(&nb, 0, sizeof(nb));
    rs_block_push(arena, &nb, s);
    for (size_t i = 0; i < blk->count; i++) rs_block_push(arena, &nb, blk->items[i]);
    nb.tail = blk->tail;
    *blk = nb;
}

static RsExpr *parse_let_pat_path(RsParser *p, const char **out_bind, size_t *out_bind_len,
                                  RsTypeKind *out_bty, int *out_bsid) {
    *out_bind = NULL;
    *out_bind_len = 0;
    *out_bty = RS_TY_I64;
    *out_bsid = -1;
    RsTok id = expect(p, RS_TOK_ID);
    if (s_impl_self_name && id.text_len == 4 && memcmp(id.text, "Self", 4) == 0) {
        id.text = s_impl_self_name;
        id.text_len = s_impl_self_len;
    }
    const char *tname = id.text;
    size_t tlen = id.text_len;
    expect(p, RS_TOK_COLONCOLON);
    if (cur(p)->kind == RS_TOK_LT) {
        RsTypeKind args[4];
        int arg_sids[4];
        size_t ac = parse_type_arg_list(p, args, arg_sids, NULL);
        int geid = rs_find_enum(p->mod, tname, tlen);
        if (geid >= 0 && p->mod->enums[geid].type_param_count > 0) {
            int eid = instantiate_generic_enum(p->mod, geid, args, arg_sids, ac, id.span);
            tname = p->mod->enums[eid].name;
            tlen = p->mod->enums[eid].name_len;
        }
        expect(p, RS_TOK_COLONCOLON);
    }
    RsTok member = expect(p, RS_TOK_ID);
    RsExpr *path = rs_new_expr(&p->mod->arena, RS_EXPR_PATH, id.span);
    path->struct_id = -1;
    path->u.path.type_name = tname;
    path->u.path.type_len = tlen;
    path->u.path.member = member.text;
    path->u.path.member_len = member.text_len;
    if (match(p, RS_TOK_LPAREN)) {
        RsTok b = expect(p, RS_TOK_ID);
        expect(p, RS_TOK_RPAREN);
        if (!(b.text_len == 1 && b.text[0] == '_')) {
            *out_bind = b.text;
            *out_bind_len = b.text_len;
            int eid = rs_find_enum(p->mod, tname, tlen);
            if (eid >= 0) {
                int vid = rs_find_enum_variant(&p->mod->enums[eid], member.text, member.text_len);
                if (vid >= 0 && p->mod->enums[eid].variants[vid].has_payload) {
                    *out_bty = p->mod->enums[eid].variants[vid].payload_type;
                    *out_bsid = p->mod->enums[eid].variants[vid].payload_struct_id;
                }
            }
        }
    }
    return path;
}

static void rewrite_loop_breaks(RsArena *arena, RsBlock *blk,
                                const char *var_name, size_t var_len) {
    RsBlock nb;
    memset(&nb, 0, sizeof(nb));
    for (size_t i = 0; i < blk->count; i++) {
        RsStmt *st = blk->items[i];
        if (st->kind == RS_STMT_BREAK && st->u.ret_expr) {
            RsStmt *as = rs_new_stmt(arena, RS_STMT_ASSIGN, st->span);
            as->u.assign_s.name = var_name;
            as->u.assign_s.name_len = var_len;
            as->u.assign_s.op = RS_ASSIGN_EQ;
            as->u.assign_s.value = st->u.ret_expr;
            rs_block_push(arena, &nb, as);
            st->u.ret_expr = NULL;
            rs_block_push(arena, &nb, st);
        } else {
            if (st->kind == RS_STMT_IF) {
                rewrite_loop_breaks(arena, &st->u.if_s.then_blk, var_name, var_len);
                if (st->u.if_s.has_else)
                    rewrite_loop_breaks(arena, &st->u.if_s.else_blk, var_name, var_len);
            } else if (st->kind == RS_STMT_BLOCK) {
                rewrite_loop_breaks(arena, &st->u.block_s, var_name, var_len);
            } else if (st->kind == RS_STMT_WHILE) {
                rewrite_loop_breaks(arena, &st->u.while_s.body, var_name, var_len);
            } else if (st->kind == RS_STMT_FOR) {
                rewrite_loop_breaks(arena, &st->u.for_s.body, var_name, var_len);
            }
            rs_block_push(arena, &nb, st);
        }
    }
    nb.tail = blk->tail;
    *blk = nb;
}

static void parse_block(RsParser *p, RsBlock *blk) {
    size_t saved_locals = s_parse_local_count;
    expect(p, RS_TOK_LBRACE);
    memset(blk, 0, sizeof(*blk));

    while (cur(p)->kind != RS_TOK_RBRACE && cur(p)->kind != RS_TOK_EOF) {
        RsTok tok = *cur(p);
        if (tok.kind == RS_TOK_LET) {
            advance(p);
            if (match(p, RS_TOK_LPAREN)) {
                const char *bnames[8];
                size_t blens[8];
                bool bmut[8];
                size_t bcount = 0;
                while (cur(p)->kind != RS_TOK_RPAREN && cur(p)->kind != RS_TOK_EOF) {
                    if (bcount >= 8) {
                        cf_micro_diag_error_at(cur(p)->span.line, cur(p)->span.col,
                                               "too many tuple bindings (max 8)");
                    }
                    bmut[bcount] = match(p, RS_TOK_MUT);
                    RsTok btok = expect(p, RS_TOK_ID);
                    bnames[bcount] = btok.text;
                    blens[bcount] = btok.text_len;
                    bcount++;
                    if (!match(p, RS_TOK_COMMA)) break;
                }
                expect(p, RS_TOK_RPAREN);
                expect(p, RS_TOK_EQ);
                RsExpr *init = parse_expr(p);
                expect(p, RS_TOK_SEMI);
                char *tbuf = (char *)rs_alloc(&p->mod->arena, 32);
                int tlen = snprintf(tbuf, 32, "_rs_tup_%zu", ++s_closure_seq);
                RsStmt *ts = rs_new_stmt(&p->mod->arena, RS_STMT_LET, tok.span);
                ts->u.let_s.name = tbuf;
                ts->u.let_s.name_len = (size_t)tlen;
                ts->u.let_s.type = RS_TY_INFER;
                ts->u.let_s.struct_id = -1;
                ts->u.let_s.init = init;
                rs_block_push(&p->mod->arena, blk, ts);
                for (size_t bi = 0; bi < bcount; bi++) {
                    if (blens[bi] == 1 && bnames[bi][0] == '_') continue;
                    RsExpr *tref = rs_new_expr(&p->mod->arena, RS_EXPR_VAR, tok.span);
                    tref->u.var.name = tbuf;
                    tref->u.var.len = (size_t)tlen;
                    tref->struct_id = -1;
                    RsExpr *idx = rs_new_expr(&p->mod->arena, RS_EXPR_TUPLE_INDEX, tok.span);
                    idx->u.tuple_index.base = tref;
                    idx->u.tuple_index.index = bi;
                    idx->struct_id = -1;
                    RsStmt *bs = rs_new_stmt(&p->mod->arena, RS_STMT_LET, tok.span);
                    bs->u.let_s.is_mut = bmut[bi];
                    bs->u.let_s.name = bnames[bi];
                    bs->u.let_s.name_len = blens[bi];
                    bs->u.let_s.type = RS_TY_INFER;
                    bs->u.let_s.struct_id = -1;
                    bs->u.let_s.init = idx;
                    rs_block_push(&p->mod->arena, blk, bs);
                    if (s_parse_local_count < 128) {
                        s_parse_locals[s_parse_local_count++] = (RsParseLocal){
                            bnames[bi], blens[bi], RS_TY_INFER, -1
                        };
                    }
                }
                continue;
            }
            RsStmt *s = rs_new_stmt(&p->mod->arena, RS_STMT_LET, tok.span);
            s->u.let_s.is_mut = match(p, RS_TOK_MUT);
            RsTok name = expect(p, RS_TOK_ID);
            s->u.let_s.name = name.text;
            s->u.let_s.name_len = name.text_len;
            s->u.let_s.type = RS_TY_INFER;
            s->u.let_s.struct_id = -1;
            s->u.let_s.elem_type = RS_TY_INFER;
            s->u.let_s.elem_struct_id = -1;
            if (match(p, RS_TOK_COLON)) {
                s->u.let_s.type = parse_type_full(p, &s->u.let_s.struct_id,
                                                  &s->u.let_s.elem_type,
                                                  &s->u.let_s.elem_struct_id,
                                                  &s->u.let_s.array_len);
            }
            if (match(p, RS_TOK_EQ)) {
                if (cur(p)->kind == RS_TOK_PIPE || cur(p)->kind == RS_TOK_OROR) {
                    parse_closure_let(p, blk, tok, name.text, name.text_len);
                    continue;
                }
                if (match(p, RS_TOK_LOOP)) {
                    RsStmt *ls = rs_new_stmt(&p->mod->arena, RS_STMT_LOOP, tok.span);
                    parse_block(p, &ls->u.loop_s.body);
                    expect(p, RS_TOK_SEMI);
                    rewrite_loop_breaks(&p->mod->arena, &ls->u.loop_s.body,
                                        name.text, name.text_len);
                    RsExpr *zero = rs_new_expr(&p->mod->arena, RS_EXPR_INT, tok.span);
                    zero->type = (s->u.let_s.type == RS_TY_INFER) ? RS_TY_I64 : s->u.let_s.type;
                    zero->u.int_lit.val = 0;
                    s->u.let_s.is_mut = true;
                    s->u.let_s.init = zero;
                    rs_block_push(&p->mod->arena, blk, s);
                    rs_block_push(&p->mod->arena, blk, ls);
                    if (s_parse_local_count < 128) {
                        s_parse_locals[s_parse_local_count++] = (RsParseLocal){
                            s->u.let_s.name, s->u.let_s.name_len,
                            s->u.let_s.type, s->u.let_s.struct_id
                        };
                    }
                    continue;
                }
                s->u.let_s.init = parse_expr(p);
            }
            expect(p, RS_TOK_SEMI);
            if (s_parse_local_count < 128) {
                s_parse_locals[s_parse_local_count++] = (RsParseLocal){
                    s->u.let_s.name, s->u.let_s.name_len,
                    s->u.let_s.type, s->u.let_s.struct_id
                };
            }
            rs_block_push(&p->mod->arena, blk, s);
            continue;
        }
        if (tok.kind == RS_TOK_RETURN) {
            advance(p);
            RsStmt *s = rs_new_stmt(&p->mod->arena, RS_STMT_RETURN, tok.span);
            if (cur(p)->kind != RS_TOK_SEMI) {
                s->u.ret_expr = parse_expr(p);
            }
            expect(p, RS_TOK_SEMI);
            if (s_parse_local_count < 128) {
                s_parse_locals[s_parse_local_count++] = (RsParseLocal){
                    s->u.let_s.name, s->u.let_s.name_len,
                    s->u.let_s.type, s->u.let_s.struct_id
                };
            }
            rs_block_push(&p->mod->arena, blk, s);
            continue;
        }
        const char *stmt_label = NULL;
        size_t stmt_label_len = 0;
        if (tok.kind == RS_TOK_LABEL) {
            stmt_label = tok.text;
            stmt_label_len = tok.text_len;
            advance(p);
            expect(p, RS_TOK_COLON);
            tok = *cur(p);
        }
        if (tok.kind == RS_TOK_BREAK) {
            advance(p);
            RsStmt *bs = rs_new_stmt(&p->mod->arena, RS_STMT_BREAK, tok.span);
            if (cur(p)->kind == RS_TOK_LABEL) {
                bs->label = cur(p)->text;
                bs->label_len = cur(p)->text_len;
                advance(p);
            }
            if (cur(p)->kind != RS_TOK_SEMI) {
                bs->u.ret_expr = parse_expr(p);
            }
            expect(p, RS_TOK_SEMI);
            rs_block_push(&p->mod->arena, blk, bs);
            continue;
        }
        if (tok.kind == RS_TOK_CONTINUE) {
            advance(p);
            RsStmt *cs = rs_new_stmt(&p->mod->arena, RS_STMT_CONTINUE, tok.span);
            if (cur(p)->kind == RS_TOK_LABEL) {
                cs->label = cur(p)->text;
                cs->label_len = cur(p)->text_len;
                advance(p);
            }
            expect(p, RS_TOK_SEMI);
            rs_block_push(&p->mod->arena, blk, cs);
            continue;
        }
        if (tok.kind == RS_TOK_WHILE) {
            advance(p);
            if (match(p, RS_TOK_LET)) {
                const char *bind_name = NULL;
                size_t bind_len = 0;
                RsTypeKind bty = RS_TY_I64;
                int bsid = -1;
                RsExpr *pat_path = parse_let_pat_path(p, &bind_name, &bind_len, &bty, &bsid);
                expect(p, RS_TOK_EQ);
                RsExpr *subj_expr = parse_expr(p);
                char *tbuf = (char *)rs_alloc(&p->mod->arena, 32);
                int tlen = snprintf(tbuf, 32, "_rs_wl_%zu", ++s_closure_seq);
                RsStmt *ls = rs_new_stmt(&p->mod->arena, RS_STMT_LET, tok.span);
                ls->u.let_s.name = tbuf;
                ls->u.let_s.name_len = (size_t)tlen;
                ls->u.let_s.type = RS_TY_INFER;
                ls->u.let_s.struct_id = -1;
                ls->u.let_s.init = subj_expr;

                RsStmt *ifs = rs_new_stmt(&p->mod->arena, RS_STMT_IF, tok.span);
                ifs->u.if_s.cond = make_match_test_expr(p, tbuf, (size_t)tlen, pat_path, tok.span);
                parse_block(p, &ifs->u.if_s.then_blk);
                if (bind_name) {
                    prepend_stmt(&p->mod->arena, &ifs->u.if_s.then_blk,
                                 make_bind_extract_stmt(p, tbuf, (size_t)tlen, pat_path,
                                                        bind_name, bind_len, bty, bsid, tok.span));
                }
                ifs->u.if_s.has_else = true;
                memset(&ifs->u.if_s.else_blk, 0, sizeof(ifs->u.if_s.else_blk));
                rs_block_push(&p->mod->arena, &ifs->u.if_s.else_blk,
                              rs_new_stmt(&p->mod->arena, RS_STMT_BREAK, tok.span));

                RsStmt *loop_s = rs_new_stmt(&p->mod->arena, RS_STMT_LOOP, tok.span);
                rs_block_push(&p->mod->arena, &loop_s->u.loop_s.body, ls);
                rs_block_push(&p->mod->arena, &loop_s->u.loop_s.body, ifs);
                rs_block_push(&p->mod->arena, blk, loop_s);
                continue;
            }
            RsStmt *s = rs_new_stmt(&p->mod->arena, RS_STMT_WHILE, tok.span);
            s->label = stmt_label;
            s->label_len = stmt_label_len;
            s->u.while_s.cond = parse_expr(p);
            parse_block(p, &s->u.while_s.body);
            rs_block_push(&p->mod->arena, blk, s);
            continue;
        }
        if (tok.kind == RS_TOK_LOOP) {
            advance(p);
            RsStmt *s = rs_new_stmt(&p->mod->arena, RS_STMT_LOOP, tok.span);
            s->label = stmt_label;
            s->label_len = stmt_label_len;
            parse_block(p, &s->u.loop_s.body);
            rs_block_push(&p->mod->arena, blk, s);
            continue;
        }
        if (tok.kind == RS_TOK_FOR) {
            advance(p);
            RsStmt *s = rs_new_stmt(&p->mod->arena, RS_STMT_FOR, tok.span);
            s->label = stmt_label;
            s->label_len = stmt_label_len;
            RsTok var = expect(p, RS_TOK_ID);
            expect(p, RS_TOK_IN);
            RsExpr *start_e = parse_expr(p);
            if (cur(p)->kind == RS_TOK_LBRACE) {
                char *ibuf = (char *)rs_alloc(&p->mod->arena, 32);
                int ilen = snprintf(ibuf, 32, "_rs_fi_%zu", ++s_closure_seq);
                s->u.for_s.var = ibuf;
                s->u.for_s.var_len = (size_t)ilen;
                s->u.for_s.inclusive = false;
                RsExpr *zero = rs_new_expr(&p->mod->arena, RS_EXPR_INT, tok.span);
                zero->type = RS_TY_USIZE;
                zero->u.int_lit.val = 0;
                s->u.for_s.start = zero;
                RsExpr *len_call = rs_new_expr(&p->mod->arena, RS_EXPR_METHOD_CALL, tok.span);
                len_call->u.method_call.receiver = start_e;
                len_call->u.method_call.name = "len";
                len_call->u.method_call.name_len = 3;
                len_call->u.method_call.recv_struct_id = -1;
                s->u.for_s.end = len_call;
                parse_block(p, &s->u.for_s.body);
                RsExpr *iref = rs_new_expr(&p->mod->arena, RS_EXPR_VAR, tok.span);
                iref->u.var.name = ibuf;
                iref->u.var.len = (size_t)ilen;
                iref->struct_id = -1;
                RsExpr *idx_e = rs_new_expr(&p->mod->arena, RS_EXPR_INDEX, tok.span);
                idx_e->u.index.base = start_e;
                idx_e->u.index.index = iref;
                idx_e->struct_id = -1;
                RsStmt *ls = rs_new_stmt(&p->mod->arena, RS_STMT_LET, tok.span);
                ls->u.let_s.name = var.text;
                ls->u.let_s.name_len = var.text_len;
                ls->u.let_s.type = RS_TY_INFER;
                ls->u.let_s.struct_id = -1;
                ls->u.let_s.init = idx_e;
                prepend_stmt(&p->mod->arena, &s->u.for_s.body, ls);
                rs_block_push(&p->mod->arena, blk, s);
                continue;
            }
            s->u.for_s.var = var.text;
            s->u.for_s.var_len = var.text_len;
            s->u.for_s.start = start_e;
            if (match(p, RS_TOK_DOTDOTEQ)) {
                s->u.for_s.inclusive = true;
            } else {
                expect(p, RS_TOK_DOTDOT);
                s->u.for_s.inclusive = false;
            }
            s->u.for_s.end = parse_expr(p);
            parse_block(p, &s->u.for_s.body);
            rs_block_push(&p->mod->arena, blk, s);
            continue;
        }
        if (tok.kind == RS_TOK_ID && tok.text_len == 6 &&
            memcmp(tok.text, "unsafe", 6) == 0) {
            advance(p);
            RsStmt *s = rs_new_stmt(&p->mod->arena, RS_STMT_BLOCK, tok.span);
            parse_block(p, &s->u.block_s);
            rs_block_push(&p->mod->arena, blk, s);
            continue;
        }
        if (tok.kind == RS_TOK_LBRACE) {
            RsStmt *s = rs_new_stmt(&p->mod->arena, RS_STMT_BLOCK, tok.span);
            parse_block(p, &s->u.block_s);
            rs_block_push(&p->mod->arena, blk, s);
            continue;
        }
        if (tok.kind == RS_TOK_IF) {
            advance(p);
            if (match(p, RS_TOK_LET)) {
                const char *bind_name = NULL;
                size_t bind_len = 0;
                RsTypeKind bty = RS_TY_I64;
                int bsid = -1;
                RsExpr *pat_path = parse_let_pat_path(p, &bind_name, &bind_len, &bty, &bsid);
                expect(p, RS_TOK_EQ);
                RsExpr *subj_expr = parse_expr(p);
                char *tbuf = (char *)rs_alloc(&p->mod->arena, 32);
                int tlen = snprintf(tbuf, 32, "_rs_il_%zu", ++s_closure_seq);
                RsStmt *ls = rs_new_stmt(&p->mod->arena, RS_STMT_LET, tok.span);
                ls->u.let_s.name = tbuf;
                ls->u.let_s.name_len = (size_t)tlen;
                ls->u.let_s.type = RS_TY_INFER;
                ls->u.let_s.struct_id = -1;
                ls->u.let_s.init = subj_expr;
                rs_block_push(&p->mod->arena, blk, ls);

                RsStmt *ifs = rs_new_stmt(&p->mod->arena, RS_STMT_IF, tok.span);
                ifs->u.if_s.cond = make_match_test_expr(p, tbuf, (size_t)tlen, pat_path, tok.span);
                parse_block(p, &ifs->u.if_s.then_blk);
                if (bind_name) {
                    prepend_stmt(&p->mod->arena, &ifs->u.if_s.then_blk,
                                 make_bind_extract_stmt(p, tbuf, (size_t)tlen, pat_path,
                                                        bind_name, bind_len, bty, bsid, tok.span));
                }
                if (match(p, RS_TOK_ELSE)) {
                    ifs->u.if_s.has_else = true;
                    parse_block(p, &ifs->u.if_s.else_blk);
                }
                rs_block_push(&p->mod->arena, blk, ifs);
                continue;
            }
            RsExpr *cond = parse_expr(p);
            RsExpr *ife = rs_new_expr(&p->mod->arena, RS_EXPR_IF, tok.span);
            ife->u.if_expr.cond = cond;
            parse_block(p, &ife->u.if_expr.then_blk);
            if (match(p, RS_TOK_ELSE)) {
                ife->u.if_expr.has_else = true;
                if (cur(p)->kind == RS_TOK_IF) {
                    RsExpr *nested = parse_primary(p);
                    ife->u.if_expr.else_blk.tail = nested;
                } else {
                    parse_block(p, &ife->u.if_expr.else_blk);
                }
            }
            if (match(p, RS_TOK_SEMI)) {
                RsStmt *s = rs_new_stmt(&p->mod->arena, RS_STMT_EXPR, tok.span);
                s->u.expr = ife;
                rs_block_push(&p->mod->arena, blk, s);
            } else if (cur(p)->kind == RS_TOK_RBRACE && ife->u.if_expr.has_else) {
                blk->tail = ife;
                break;
            } else {
                RsStmt *s = rs_new_stmt(&p->mod->arena, RS_STMT_IF, tok.span);
                s->u.if_s.cond = ife->u.if_expr.cond;
                s->u.if_s.then_blk = ife->u.if_expr.then_blk;
                s->u.if_s.else_blk = ife->u.if_expr.else_blk;
                s->u.if_s.has_else = ife->u.if_expr.has_else;
                rs_block_push(&p->mod->arena, blk, s);
            }
            continue;
        }

        /* Assignment or expression statement / tail expression. */
        RsExpr *expr = parse_expr(p);
        RsAssignOp aop;
        if ((expr->kind == RS_EXPR_VAR ||
             (expr->kind == RS_EXPR_UNARY && expr->u.unary.op == RS_UN_DEREF) ||
             (expr->kind == RS_EXPR_FIELD && expr->u.field.base->kind == RS_EXPR_VAR) ||
             (expr->kind == RS_EXPR_INDEX &&
              (expr->u.index.base->kind == RS_EXPR_VAR ||
               (expr->u.index.base->kind == RS_EXPR_FIELD &&
                expr->u.index.base->u.field.base->kind == RS_EXPR_VAR)))) &&
            tok_to_assign_op(cur(p)->kind, &aop)) {
            RsSpan aspan = cur(p)->span;
            advance(p);
            RsStmt *s = rs_new_stmt(&p->mod->arena, RS_STMT_ASSIGN, aspan);
            if (expr->kind == RS_EXPR_UNARY && expr->u.unary.op == RS_UN_DEREF) {
                s->u.assign_s.is_deref = true;
                s->u.assign_s.deref_target = expr->u.unary.operand;
            } else if (expr->kind == RS_EXPR_VAR) {
                s->u.assign_s.name = expr->u.var.name;
                s->u.assign_s.name_len = expr->u.var.len;
            } else if (expr->kind == RS_EXPR_FIELD) {
                s->u.assign_s.name = expr->u.field.base->u.var.name;
                s->u.assign_s.name_len = expr->u.field.base->u.var.len;
                s->u.assign_s.field = expr->u.field.name;
                s->u.assign_s.field_len = expr->u.field.name_len;
            } else if (expr->u.index.base->kind == RS_EXPR_VAR) {
                s->u.assign_s.name = expr->u.index.base->u.var.name;
                s->u.assign_s.name_len = expr->u.index.base->u.var.len;
                s->u.assign_s.index = expr->u.index.index;
            } else {
                s->u.assign_s.name = expr->u.index.base->u.field.base->u.var.name;
                s->u.assign_s.name_len = expr->u.index.base->u.field.base->u.var.len;
                s->u.assign_s.field = expr->u.index.base->u.field.name;
                s->u.assign_s.field_len = expr->u.index.base->u.field.name_len;
                s->u.assign_s.index = expr->u.index.index;
            }
            s->u.assign_s.op = aop;
            s->u.assign_s.value = parse_expr(p);
            expect(p, RS_TOK_SEMI);
            if (s_parse_local_count < 128) {
                s_parse_locals[s_parse_local_count++] = (RsParseLocal){
                    s->u.let_s.name, s->u.let_s.name_len,
                    s->u.let_s.type, s->u.let_s.struct_id
                };
            }
            rs_block_push(&p->mod->arena, blk, s);
            continue;
        }
        if (match(p, RS_TOK_SEMI)) {
            RsStmt *s = rs_new_stmt(&p->mod->arena, RS_STMT_EXPR, tok.span);
            s->u.expr = expr;
            rs_block_push(&p->mod->arena, blk, s);
            continue;
        }
        if (cur(p)->kind == RS_TOK_RBRACE) {
            blk->tail = expr;
            break;
        }
        cf_micro_diag_error_at(cur(p)->span.line, cur(p)->span.col,
                               "expected ';' or '}', got %s", rs_tok_name(cur(p)->kind));
    }

    expect(p, RS_TOK_RBRACE);
    s_parse_local_count = saved_locals;
}

static RsAttr *parse_attrs(RsParser *p) {
    RsAttr *head = NULL;
    RsAttr **tail = &head;
    while (match(p, RS_TOK_HASH)) {
        expect(p, RS_TOK_LBRACKET);
        RsTok id = expect(p, RS_TOK_ID);
    if (s_impl_self_name && id.text_len == 4 && memcmp(id.text, "Self", 4) == 0) {
        id.text = s_impl_self_name;
        id.text_len = s_impl_self_len;
    }
        RsAttr *attr = (RsAttr *)rs_alloc(&p->mod->arena, sizeof(RsAttr));
        if (id.text_len == 2 && memcmp(id.text, "hw", 2) == 0) attr->kind = RS_ATTR_HW;
        else if (id.text_len == 8 && memcmp(id.text, "pipeline", 8) == 0) attr->kind = RS_ATTR_PIPELINE;
        else if (id.text_len == 6 && memcmp(id.text, "unroll", 6) == 0) attr->kind = RS_ATTR_UNROLL;
        else if (id.text_len == 6 && memcmp(id.text, "stream", 6) == 0) attr->kind = RS_ATTR_STREAM;
        else if ((id.text_len == 5 && memcmp(id.text, "allow", 5) == 0) ||
                 (id.text_len == 4 && memcmp(id.text, "warn", 4) == 0) ||
                 (id.text_len == 4 && memcmp(id.text, "deny", 4) == 0) ||
                 (id.text_len == 6 && memcmp(id.text, "derive", 6) == 0) ||
                 (id.text_len == 6 && memcmp(id.text, "inline", 6) == 0) ||
                 (id.text_len == 4 && memcmp(id.text, "cold", 4) == 0) ||
                 (id.text_len == 8 && memcmp(id.text, "must_use", 8) == 0) ||
                 (id.text_len == 3 && memcmp(id.text, "cfg", 3) == 0)) {
            int depth_b = 1;
            while (depth_b > 0 && cur(p)->kind != RS_TOK_EOF) {
                if (cur(p)->kind == RS_TOK_LBRACKET) depth_b++;
                else if (cur(p)->kind == RS_TOK_RBRACKET) depth_b--;
                if (depth_b > 0) advance(p);
            }
            expect(p, RS_TOK_RBRACKET);
            continue;
        }
        else {
            cf_micro_diag_error_at(id.span.line, id.span.col,
                                   "unknown attribute '#[%.*s]'",
                                   (int)id.text_len, id.text);
        }
        if (match(p, RS_TOK_LPAREN)) {
            RsTok arg = expect(p, RS_TOK_INT);
            attr->has_arg = true;
            attr->arg = (int)arg.int_val;
            expect(p, RS_TOK_RPAREN);
        } else if (match(p, RS_TOK_EQ)) {
            RsTok arg = expect(p, RS_TOK_INT);
            attr->has_arg = true;
            attr->arg = (int)arg.int_val;
        }
        expect(p, RS_TOK_RBRACKET);
        *tail = attr;
        tail = &attr->next;
    }
    return head;
}

static void push_struct(RsModule *mod, RsStructDef sd) {
    if (mod->struct_count == mod->struct_cap) {
        size_t ncap = mod->struct_cap ? mod->struct_cap * 2 : 4;
        mod->structs = (RsStructDef *)realloc(mod->structs, ncap * sizeof(RsStructDef));
        mod->struct_cap = ncap;
    }
    mod->structs[mod->struct_count++] = sd;
}

static size_t parse_type_param_list(RsParser *p, RsTypeParam out[4]) {
    size_t count = 0;
    if (!match(p, RS_TOK_LT)) return 0;
    while (cur(p)->kind != RS_TOK_GT && cur(p)->kind != RS_TOK_EOF) {
        if (count >= 4) {
            cf_micro_diag_error_at(cur(p)->span.line, cur(p)->span.col,
                                   "too many generic type parameters (max 4)");
        }
        memset(&out[count], 0, sizeof(out[count]));
        if (match(p, RS_TOK_CONST)) {
            RsTok np = expect(p, RS_TOK_ID);
            expect(p, RS_TOK_COLON);
            (void)parse_type(p, NULL);
            out[count].name = np.text;
            out[count].len = np.text_len;
            out[count].is_const = true;
        } else {
            RsTok tp = expect(p, RS_TOK_ID);
            out[count].name = tp.text;
            out[count].len = tp.text_len;
        }
        count++;
        if (!match(p, RS_TOK_COMMA)) break;
    }
    expect(p, RS_TOK_GT);
    return count;
}

static bool is_const_param_name(const RsTypeParam *tps, size_t tp_count,
                                const char *name, size_t len) {
    for (size_t i = 0; i < tp_count; i++) {
        if (tps[i].is_const && tps[i].len == len && memcmp(tps[i].name, name, len) == 0)
            return true;
    }
    return false;
}

static bool is_type_param_name(const RsTypeParam *tps, size_t tp_count,
                               const char *name, size_t len) {
    for (size_t i = 0; i < tp_count; i++) {
        if (!tps[i].is_const && tps[i].len == len && memcmp(tps[i].name, name, len) == 0)
            return true;
    }
    return false;
}

static void parse_struct(RsParser *p) {
    RsTok stok = expect(p, RS_TOK_STRUCT);
    RsTok name = expect(p, RS_TOK_ID);
    RsTypeParam tps[4];
    size_t tp_count = parse_type_param_list(p, tps);
    expect(p, RS_TOK_LBRACE);

    RsStructField tmp[64];
    size_t count = 0;
    while (cur(p)->kind != RS_TOK_RBRACE && cur(p)->kind != RS_TOK_EOF) {
        if (count >= 64) {
            cf_micro_diag_error_at(cur(p)->span.line, cur(p)->span.col,
                                   "too many struct fields (max 64)");
        }
        RsTok fname = expect(p, RS_TOK_ID);
        expect(p, RS_TOK_COLON);
        int fsid = -1;
        RsTypeKind fety = RS_TY_INFER;
        int fesid = -1;
        size_t falen = 0;
        const char *ftp = NULL;
        size_t ftp_len = 0;
        const char *fetp = NULL;
        size_t fetp_len = 0;
        const char *falp = NULL;
        size_t falp_len = 0;
        RsTypeKind fty = RS_TY_INFER;
        if (cur(p)->kind == RS_TOK_LBRACKET && tp_count > 0) {
            advance(p);
            fty = RS_TY_ARRAY;
            if (cur(p)->kind == RS_TOK_ID &&
                is_type_param_name(tps, tp_count, cur(p)->text, cur(p)->text_len)) {
                fetp = cur(p)->text;
                fetp_len = cur(p)->text_len;
                advance(p);
            } else {
                fety = parse_type(p, &fesid);
            }
            expect(p, RS_TOK_SEMI);
            if (cur(p)->kind == RS_TOK_ID &&
                is_const_param_name(tps, tp_count, cur(p)->text, cur(p)->text_len)) {
                falp = cur(p)->text;
                falp_len = cur(p)->text_len;
                advance(p);
            } else {
                RsTok len_tok = expect(p, RS_TOK_INT);
                falen = (size_t)len_tok.int_val;
            }
            expect(p, RS_TOK_RBRACKET);
        } else if (cur(p)->kind == RS_TOK_ID &&
                   is_type_param_name(tps, tp_count, cur(p)->text, cur(p)->text_len)) {
            ftp = cur(p)->text;
            ftp_len = cur(p)->text_len;
            advance(p);
        } else {
            fty = parse_type_full(p, &fsid, &fety, &fesid, &falen);
        }
        tmp[count++] = (RsStructField){
            .name = fname.text,
            .name_len = fname.text_len,
            .type = fty,
            .struct_id = fsid,
            .elem_type = fety,
            .elem_struct_id = fesid,
            .array_len = falen,
            .array_len_param = falp,
            .array_len_param_len = falp_len,
            .elem_type_param = fetp,
            .elem_type_param_len = fetp_len,
            .type_param = ftp,
            .type_param_len = ftp_len,
            .span = fname.span
        };
        if (!match(p, RS_TOK_COMMA)) break;
    }
    expect(p, RS_TOK_RBRACE);

    RsStructDef sd;
    memset(&sd, 0, sizeof(sd));
    sd.name = name.text;
    sd.name_len = name.text_len;
    memcpy(sd.type_params, tps, tp_count * sizeof(RsTypeParam));
    sd.type_param_count = tp_count;
    sd.field_count = count;
    sd.span = stok.span;
    if (count > 0) {
        sd.fields = (RsStructField *)rs_alloc(&p->mod->arena, count * sizeof(RsStructField));
        memcpy(sd.fields, tmp, count * sizeof(RsStructField));
    }
    push_struct(p->mod, sd);
}

static void push_const(RsModule *mod, RsConstDef cd) {
    if (mod->const_count == mod->const_cap) {
        size_t ncap = mod->const_cap ? mod->const_cap * 2 : 8;
        mod->consts = (RsConstDef *)realloc(mod->consts, ncap * sizeof(RsConstDef));
        mod->const_cap = ncap;
    }
    mod->consts[mod->const_count++] = cd;
}

static void push_enum(RsModule *mod, RsEnumDef ed) {
    if (mod->enum_count == mod->enum_cap) {
        size_t ncap = mod->enum_cap ? mod->enum_cap * 2 : 4;
        mod->enums = (RsEnumDef *)realloc(mod->enums, ncap * sizeof(RsEnumDef));
        mod->enum_cap = ncap;
    }
    mod->enums[mod->enum_count++] = ed;
}

static void parse_enum(RsParser *p) {
    RsTok etok = expect(p, RS_TOK_ENUM);
    RsTok name = expect(p, RS_TOK_ID);
    RsTypeParam tps[4];
    size_t tp_count = parse_type_param_list(p, tps);
    expect(p, RS_TOK_LBRACE);

    RsEnumVariant tmp[64];
    size_t count = 0;
    bool has_any_payload = false;
    while (cur(p)->kind != RS_TOK_RBRACE && cur(p)->kind != RS_TOK_EOF) {
        if (count >= 64) {
            cf_micro_diag_error_at(cur(p)->span.line, cur(p)->span.col,
                                   "too many enum variants (max 64)");
        }
        RsTok vname = expect(p, RS_TOK_ID);
        bool has_payload = false;
        RsTypeKind pty = RS_TY_INFER;
        int psid = -1;
        const char *ptp = NULL;
        size_t ptp_len = 0;
        if (match(p, RS_TOK_LPAREN)) {
            has_payload = true;
            has_any_payload = true;
            if (cur(p)->kind == RS_TOK_ID &&
                is_type_param_name(tps, tp_count, cur(p)->text, cur(p)->text_len)) {
                ptp = cur(p)->text;
                ptp_len = cur(p)->text_len;
                advance(p);
            } else {
                pty = parse_type(p, &psid);
            }
            expect(p, RS_TOK_RPAREN);
        }
        tmp[count++] = (RsEnumVariant){
            .name = vname.text,
            .name_len = vname.text_len,
            .has_payload = has_payload,
            .payload_type = pty,
            .payload_struct_id = psid,
            .payload_type_param = ptp,
            .payload_type_param_len = ptp_len,
            .span = vname.span
        };
        if (!match(p, RS_TOK_COMMA)) break;
    }
    expect(p, RS_TOK_RBRACE);

    RsEnumDef ed;
    memset(&ed, 0, sizeof(ed));
    ed.name = name.text;
    ed.name_len = name.text_len;
    memcpy(ed.type_params, tps, tp_count * sizeof(RsTypeParam));
    ed.type_param_count = tp_count;
    ed.variant_count = count;
    ed.has_any_payload = has_any_payload;
    ed.span = etok.span;
    if (count > 0) {
        ed.variants = (RsEnumVariant *)rs_alloc(&p->mod->arena, count * sizeof(RsEnumVariant));
        memcpy(ed.variants, tmp, count * sizeof(RsEnumVariant));
    }
    push_enum(p->mod, ed);
}

static void parse_fn_with_prefix(RsParser *p, RsAttr *attrs, bool is_public,
                                 const char *prefix, size_t prefix_len);

static void push_trait(RsModule *mod, RsTraitDef td) {
    if (mod->trait_count == mod->trait_cap) {
        size_t ncap = mod->trait_cap ? mod->trait_cap * 2 : 4;
        mod->traits = (RsTraitDef *)realloc(mod->traits, ncap * sizeof(RsTraitDef));
        mod->trait_cap = ncap;
    }
    mod->traits[mod->trait_count++] = td;
}

static void push_trait_impl(RsModule *mod, RsTraitImpl ti) {
    if (mod->trait_impl_count == mod->trait_impl_cap) {
        size_t ncap = mod->trait_impl_cap ? mod->trait_impl_cap * 2 : 8;
        mod->trait_impls = (RsTraitImpl *)realloc(mod->trait_impls, ncap * sizeof(RsTraitImpl));
        mod->trait_impl_cap = ncap;
    }
    mod->trait_impls[mod->trait_impl_count++] = ti;
}

static void parse_trait(RsParser *p) {
    RsTok ttok = expect(p, RS_TOK_TRAIT);
    RsTok name = expect(p, RS_TOK_ID);
    expect(p, RS_TOK_LBRACE);

    RsTraitMethodSig tmp[32];
    size_t count = 0;
    while (cur(p)->kind != RS_TOK_RBRACE && cur(p)->kind != RS_TOK_EOF) {
        if (count >= 32) {
            cf_micro_diag_error_at(cur(p)->span.line, cur(p)->span.col,
                                   "too many trait methods (max 32)");
        }
        RsTok fn_tok = expect(p, RS_TOK_FN);
        RsTok mname = expect(p, RS_TOK_ID);
        expect(p, RS_TOK_LPAREN);
        size_t pcount = 0;
        if (cur(p)->kind != RS_TOK_RPAREN) {
            for (;;) {
                (void)match(p, RS_TOK_AMP);
                (void)match(p, RS_TOK_MUT);
                RsTok pname = expect(p, RS_TOK_ID);
                if (!(pcount == 0 && pname.text_len == 4 && memcmp(pname.text, "self", 4) == 0)) {
                    expect(p, RS_TOK_COLON);
                    (void)parse_type(p, NULL);
                }
                pcount++;
                if (!match(p, RS_TOK_COMMA)) break;
                if (cur(p)->kind == RS_TOK_RPAREN) break;
            }
        }
        expect(p, RS_TOK_RPAREN);
        if (match(p, RS_TOK_ARROW)) (void)parse_type(p, NULL);
        expect(p, RS_TOK_SEMI);
        tmp[count++] = (RsTraitMethodSig){
            .name = mname.text,
            .name_len = mname.text_len,
            .param_count = pcount,
            .span = fn_tok.span
        };
    }
    expect(p, RS_TOK_RBRACE);

    RsTraitDef td;
    memset(&td, 0, sizeof(td));
    td.name = name.text;
    td.name_len = name.text_len;
    td.method_count = count;
    td.span = ttok.span;
    if (count > 0) {
        td.methods = (RsTraitMethodSig *)rs_alloc(&p->mod->arena, count * sizeof(RsTraitMethodSig));
        memcpy(td.methods, tmp, count * sizeof(RsTraitMethodSig));
    }
    push_trait(p->mod, td);
}

static void parse_impl(RsParser *p) {
    RsTok itok = expect(p, RS_TOK_IMPL);
    RsTok first = expect(p, RS_TOK_ID);
    const char *tname_ptr = first.text;
    size_t tname_len = first.text_len;
    bool is_trait_impl = false;
    if (match(p, RS_TOK_FOR)) {
        is_trait_impl = true;
        RsTok target = expect(p, RS_TOK_ID);
        tname_ptr = target.text;
        tname_len = target.text_len;
    }
    if (cur(p)->kind == RS_TOK_LT) {
        RsTypeKind args[4];
        int arg_sids[4];
        size_t const_args[4] = {0};
        size_t ac = parse_type_arg_list(p, args, arg_sids, const_args);
        int gsid = rs_find_struct(p->mod, tname_ptr, tname_len);
        int geid = rs_find_enum(p->mod, tname_ptr, tname_len);
        if (gsid >= 0 && p->mod->structs[gsid].type_param_count > 0) {
            int sid = instantiate_generic_struct(p->mod, gsid, args, arg_sids, const_args, ac, itok.span);
            tname_ptr = p->mod->structs[sid].name;
            tname_len = p->mod->structs[sid].name_len;
        } else if (geid >= 0 && p->mod->enums[geid].type_param_count > 0) {
            int eid = instantiate_generic_enum(p->mod, geid, args, arg_sids, ac, itok.span);
            tname_ptr = p->mod->enums[eid].name;
            tname_len = p->mod->enums[eid].name_len;
        } else {
            cf_micro_diag_error_at(itok.span.line, itok.span.col,
                                   "'%.*s' is not a generic struct or enum",
                                   (int)tname_len, tname_ptr);
        }
    }
    if (is_trait_impl) {
        push_trait_impl(p->mod, (RsTraitImpl){
            .trait_name = first.text,
            .trait_len = first.text_len,
            .type_name = tname_ptr,
            .type_len = tname_len,
            .span = itok.span
        });
    }
    const char *saved_self_name = s_impl_self_name;
    size_t saved_self_len = s_impl_self_len;
    s_impl_self_name = tname_ptr;
    s_impl_self_len = tname_len;
    expect(p, RS_TOK_LBRACE);
    while (cur(p)->kind != RS_TOK_RBRACE && cur(p)->kind != RS_TOK_EOF) {
        RsAttr *attrs = parse_attrs(p);
        bool is_public = match(p, RS_TOK_PUB);
        if (cur(p)->kind == RS_TOK_CONST) {
            RsTok ctok = *cur(p);
            advance(p);
            if (cur(p)->kind == RS_TOK_FN) {
                parse_fn_with_prefix(p, attrs, is_public, tname_ptr, tname_len);
                continue;
            }
            RsTok cname = expect(p, RS_TOK_ID);
            expect(p, RS_TOK_COLON);
            int csid = -1;
            RsTypeKind cty = parse_type(p, &csid);
            expect(p, RS_TOK_EQ);
            RsExpr *cval = parse_expr(p);
            expect(p, RS_TOK_SEMI);
            size_t mlen = tname_len + 2 + cname.text_len;
            char *mangled = (char *)rs_alloc(&p->mod->arena, mlen + 1);
            memcpy(mangled, tname_ptr, tname_len);
            mangled[tname_len] = '_';
            mangled[tname_len + 1] = '_';
            memcpy(mangled + tname_len + 2, cname.text, cname.text_len);
            mangled[mlen] = '\0';
            push_const(p->mod, (RsConstDef){
                .name = mangled,
                .name_len = mlen,
                .type = cty,
                .struct_id = csid,
                .value = cval,
                .span = ctok.span
            });
            continue;
        }
        parse_fn_with_prefix(p, attrs, is_public, tname_ptr, tname_len);
    }
    expect(p, RS_TOK_RBRACE);
    s_impl_self_name = saved_self_name;
    s_impl_self_len = saved_self_len;
}

static void push_fn(RsModule *mod, RsFn fn) {
    if (mod->fn_count == mod->fn_cap) {
        size_t ncap = mod->fn_cap ? mod->fn_cap * 2 : 8;
        mod->fns = (RsFn *)realloc(mod->fns, ncap * sizeof(RsFn));
        mod->fn_cap = ncap;
    }
    mod->fns[mod->fn_count++] = fn;
}

static int find_type_param(const RsTypeParam *tps, size_t count, const char *s, size_t len) {
    for (size_t i = 0; i < count; i++) {
        if (tps[i].len == len && memcmp(tps[i].name, s, len) == 0) return (int)i;
    }
    return -1;
}

static void parse_fn_with_prefix(RsParser *p, RsAttr *attrs, bool is_public,
                                 const char *prefix, size_t prefix_len) {
    RsTok fn_tok = expect(p, RS_TOK_FN);
    RsTok name = expect(p, RS_TOK_ID);
    RsTypeParam tps[4];
    size_t tp_count = 0;
    if (match(p, RS_TOK_LT)) {
        for (;;) {
            if (tp_count >= 4) {
                cf_micro_diag_error_at(cur(p)->span.line, cur(p)->span.col,
                                       "too many type parameters (max 4)");
            }
            RsTok tp = expect(p, RS_TOK_ID);
            const char *tb = NULL;
            size_t tb_len = 0;
            if (match(p, RS_TOK_COLON)) {
                RsTok btok = expect(p, RS_TOK_ID);
                tb = btok.text;
                tb_len = btok.text_len;
            }
            tps[tp_count++] = (RsTypeParam){ tp.text, tp.text_len, tb, tb_len, false };
            if (!match(p, RS_TOK_COMMA)) break;
        }
        expect(p, RS_TOK_GT);
    }
    expect(p, RS_TOK_LPAREN);

    RsParam tmp[64];
    size_t param_count = 0;
    if (cur(p)->kind != RS_TOK_RPAREN) {
        for (;;) {
            if (param_count >= 64) {
                cf_micro_diag_error_at(cur(p)->span.line, cur(p)->span.col,
                                       "too many parameters (max 64)");
            }
            bool is_ref = match(p, RS_TOK_AMP);
            bool is_mut = match(p, RS_TOK_MUT);
            RsTok pname = expect(p, RS_TOK_ID);
            int psid = -1;
            RsTypeKind pty = RS_TY_INFER;
            const char *ptp = NULL;
            size_t ptp_len = 0;
            if (prefix && param_count == 0 &&
                pname.text_len == 4 && memcmp(pname.text, "self", 4) == 0) {
                int sid = rs_find_struct(p->mod, prefix, prefix_len);
                int eid = rs_find_enum(p->mod, prefix, prefix_len);
                if (sid >= 0) { pty = RS_TY_STRUCT; psid = sid; }
                else if (eid >= 0) { pty = RS_TY_ENUM; psid = eid; }
                else {
                    cf_micro_diag_error_at(pname.span.line, pname.span.col,
                                           "unknown impl type '%.*s'",
                                           (int)prefix_len, prefix);
                }
            } else {
                expect(p, RS_TOK_COLON);
                if (tp_count > 0 && cur(p)->kind == RS_TOK_ID &&
                    find_type_param(tps, tp_count, cur(p)->text, cur(p)->text_len) >= 0) {
                    ptp = cur(p)->text;
                    ptp_len = cur(p)->text_len;
                    pty = RS_TY_INFER;
                    advance(p);
                } else {
                    pty = parse_type(p, &psid);
                }
            }
            tmp[param_count++] = (RsParam){
                .name = pname.text,
                .name_len = pname.text_len,
                .is_mut = is_mut,
                .is_ref = is_ref,
                .type = pty,
                .struct_id = psid,
                .type_param = ptp,
                .type_param_len = ptp_len,
                .span = pname.span
            };
            if (!match(p, RS_TOK_COMMA)) break;
            if (cur(p)->kind == RS_TOK_RPAREN) break;
        }
    }
    expect(p, RS_TOK_RPAREN);

    RsTypeKind ret_type = RS_TY_VOID;
    int ret_struct_id = -1;
    const char *ret_tp = NULL;
    size_t ret_tp_len = 0;
    if (match(p, RS_TOK_ARROW)) {
        if (tp_count > 0 && cur(p)->kind == RS_TOK_ID &&
            find_type_param(tps, tp_count, cur(p)->text, cur(p)->text_len) >= 0) {
            ret_tp = cur(p)->text;
            ret_tp_len = cur(p)->text_len;
            ret_type = RS_TY_INFER;
            advance(p);
        } else {
            ret_type = parse_type(p, &ret_struct_id);
        }
    }

    if (cur(p)->kind == RS_TOK_ID &&
        cur(p)->text_len == 5 && memcmp(cur(p)->text, "where", 5) == 0) {
        advance(p);
        while (cur(p)->kind == RS_TOK_ID) {
            RsTok wtp = *cur(p);
            advance(p);
            expect(p, RS_TOK_COLON);
            RsTok wtrait = expect(p, RS_TOK_ID);
            int idx = find_type_param(tps, tp_count, wtp.text, wtp.text_len);
            if (idx >= 0) {
                tps[idx].trait_bound = wtrait.text;
                tps[idx].trait_bound_len = wtrait.text_len;
            }
            if (!match(p, RS_TOK_COMMA)) break;
        }
    }

    RsFn fn;
    memset(&fn, 0, sizeof(fn));
    if (prefix && prefix_len > 0) {
        size_t full_len = prefix_len + 2 + name.text_len;
        char *mangled = (char *)rs_alloc(&p->mod->arena, full_len + 1);
        memcpy(mangled, prefix, prefix_len);
        mangled[prefix_len] = '_';
        mangled[prefix_len + 1] = '_';
        memcpy(mangled + prefix_len + 2, name.text, name.text_len);
        mangled[full_len] = '\0';
        fn.name = mangled;
        fn.name_len = full_len;
    } else {
        fn.name = name.text;
        fn.name_len = name.text_len;
    }
    fn.param_count = param_count;
    fn.type_param_count = tp_count;
    for (size_t i = 0; i < tp_count; i++) fn.type_params[i] = tps[i];
    if (param_count > 0) {
        fn.params = (RsParam *)rs_alloc(&p->mod->arena, param_count * sizeof(RsParam));
        memcpy(fn.params, tmp, param_count * sizeof(RsParam));
    }
    fn.ret_type = ret_type;
    fn.ret_struct_id = ret_struct_id;
    fn.ret_type_param = ret_tp;
    fn.ret_type_param_len = ret_tp_len;
    fn.is_public = is_public;
    fn.attrs = attrs;
    fn.span = fn_tok.span;
    size_t saved_locals = s_parse_local_count;
    for (size_t i = 0; i < param_count && s_parse_local_count < 128; i++) {
        s_parse_locals[s_parse_local_count++] = (RsParseLocal){
            fn.params[i].name, fn.params[i].name_len,
            fn.params[i].type, fn.params[i].struct_id
        };
    }
    parse_block(p, &fn.body);
    s_parse_local_count = saved_locals;
    push_fn(p->mod, fn);
}

static const char *s_parse_path = NULL;

void rs_set_parse_path(const char *path) {
    s_parse_path = path;
}

static char *read_mod_file(RsArena *arena, const char *base_path,
                           const char *mod_name, size_t mod_len,
                           char out_path[512]) {
    size_t dlen = 0;
    if (base_path) {
        const char *slash = strrchr(base_path, '/');
        if (slash) dlen = (size_t)(slash - base_path + 1);
    }
    if (dlen + mod_len + 4 >= 512) return NULL;
    if (dlen > 0) memcpy(out_path, base_path, dlen);
    memcpy(out_path + dlen, mod_name, mod_len);
    memcpy(out_path + dlen + mod_len, ".rs", 4);
    FILE *f = fopen(out_path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz < 0) { fclose(f); return NULL; }
    char *buf = (char *)rs_alloc(arena, (size_t)sz + 1);
    size_t rd = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    buf[rd] = '\0';
    return buf;
}

static void parse_top_items_until(RsParser *p, RsTokKind stop) {
    while (cur(p)->kind != stop && cur(p)->kind != RS_TOK_EOF) {
        RsAttr *attrs = parse_attrs(p);
        bool is_public = match(p, RS_TOK_PUB);
        if (cur(p)->kind == RS_TOK_USE) {
            while (cur(p)->kind != RS_TOK_SEMI && cur(p)->kind != RS_TOK_EOF) advance(p);
            expect(p, RS_TOK_SEMI);
            continue;
        }
        if (cur(p)->kind == RS_TOK_MOD) {
            advance(p);
            RsTok mname = expect(p, RS_TOK_ID);
            if (match(p, RS_TOK_SEMI)) {
                char mpath[512];
                char *msrc = read_mod_file(&p->mod->arena, s_parse_path,
                                           mname.text, mname.text_len, mpath);
                if (!msrc) {
                    cf_micro_diag_error_at(mname.span.line, mname.span.col,
                                           "cannot open module file '%.*s.rs'",
                                           (int)mname.text_len, mname.text);
                }
                const char *saved_path = s_parse_path;
                s_parse_path = mpath;
                RsParser sub;
                memset(&sub, 0, sizeof(sub));
                sub.mod = p->mod;
                rs_lex_init(&sub.lex, msrc);
                parse_top_items_until(&sub, RS_TOK_EOF);
                s_parse_path = saved_path;
                continue;
            }
            expect(p, RS_TOK_LBRACE);
            parse_top_items_until(p, RS_TOK_RBRACE);
            expect(p, RS_TOK_RBRACE);
            continue;
        }
        if (cur(p)->kind == RS_TOK_CONST) {
            advance(p);
            if (cur(p)->kind == RS_TOK_FN) {
                parse_fn_with_prefix(p, attrs, is_public, NULL, 0);
                continue;
            }
            RsTok cname = expect(p, RS_TOK_ID);
            expect(p, RS_TOK_COLON);
            int csid = -1;
            RsTypeKind cty = parse_type(p, &csid);
            expect(p, RS_TOK_EQ);
            RsExpr *cval = parse_expr(p);
            expect(p, RS_TOK_SEMI);
            push_const(p->mod, (RsConstDef){
                .name = cname.text, .name_len = cname.text_len,
                .type = cty, .struct_id = csid, .value = cval, .span = cname.span
            });
            continue;
        }
        if (cur(p)->kind == RS_TOK_ID &&
            cur(p)->text_len == 6 && memcmp(cur(p)->text, "static", 6) == 0) {
            advance(p);
            (void)match(p, RS_TOK_MUT);
            RsTok sname = expect(p, RS_TOK_ID);
            expect(p, RS_TOK_COLON);
            int ssid = -1;
            RsTypeKind sty = parse_type(p, &ssid);
            expect(p, RS_TOK_EQ);
            RsExpr *sval = parse_expr(p);
            expect(p, RS_TOK_SEMI);
            push_const(p->mod, (RsConstDef){
                .name = sname.text, .name_len = sname.text_len,
                .type = sty, .struct_id = ssid, .value = sval, .span = sname.span
            });
            continue;
        }
        if (cur(p)->kind == RS_TOK_ID &&
            cur(p)->text_len == 4 && memcmp(cur(p)->text, "type", 4) == 0) {
            advance(p);
            RsTok aname = expect(p, RS_TOK_ID);
            expect(p, RS_TOK_EQ);
            int asid = -1, aesid = -1;
            RsTypeKind aety = RS_TY_INFER;
            size_t aalen = 0;
            RsTypeKind aty = parse_type_full(p, &asid, &aety, &aesid, &aalen);
            expect(p, RS_TOK_SEMI);
            if (s_type_alias_count < 64) {
                s_type_aliases[s_type_alias_count++] = (RsTypeAlias){
                    aname.text, aname.text_len, aty, asid, aety, aesid, aalen
                };
            }
            continue;
        }
        if (cur(p)->kind == RS_TOK_STRUCT) {
            parse_struct(p);
            continue;
        }
        if (cur(p)->kind == RS_TOK_ENUM) {
            parse_enum(p);
            continue;
        }
        if (cur(p)->kind == RS_TOK_TRAIT) {
            parse_trait(p);
            continue;
        }
        if (cur(p)->kind == RS_TOK_IMPL) {
            parse_impl(p);
            continue;
        }
        if (cur(p)->kind == RS_TOK_EOF || cur(p)->kind == stop) {
            if (attrs) {
                cf_micro_diag_error_at(cur(p)->span.line, cur(p)->span.col,
                                       "attribute must be followed by 'fn'");
            }
            break;
        }
        parse_fn_with_prefix(p, attrs, is_public, NULL, 0);
    }
}

static void register_prelude_enums(RsModule *mod, const char *src) {
    if (!strstr(src, "enum Option")) {
        RsEnumDef opt;
        memset(&opt, 0, sizeof(opt));
        opt.name = "Option";
        opt.name_len = 6;
        opt.type_params[0] = (RsTypeParam){ "T", 1, NULL, 0, false };
        opt.type_param_count = 1;
        opt.has_any_payload = true;
        opt.variant_count = 2;
        opt.variants = (RsEnumVariant *)rs_alloc(&mod->arena, 2 * sizeof(RsEnumVariant));
        opt.variants[0] = (RsEnumVariant){ .name = "None", .name_len = 4 };
        opt.variants[1] = (RsEnumVariant){
            .name = "Some", .name_len = 4, .has_payload = true,
            .payload_type_param = "T", .payload_type_param_len = 1
        };
        push_enum(mod, opt);
    }
    if (!strstr(src, "enum Result")) {
        RsEnumDef res;
        memset(&res, 0, sizeof(res));
        res.name = "Result";
        res.name_len = 6;
        res.type_params[0] = (RsTypeParam){ "T", 1, NULL, 0, false };
        res.type_params[1] = (RsTypeParam){ "E", 1, NULL, 0, false };
        res.type_param_count = 2;
        res.has_any_payload = true;
        res.variant_count = 2;
        res.variants = (RsEnumVariant *)rs_alloc(&mod->arena, 2 * sizeof(RsEnumVariant));
        res.variants[0] = (RsEnumVariant){
            .name = "Err", .name_len = 3, .has_payload = true,
            .payload_type_param = "E", .payload_type_param_len = 1
        };
        res.variants[1] = (RsEnumVariant){
            .name = "Ok", .name_len = 2, .has_payload = true,
            .payload_type_param = "T", .payload_type_param_len = 1
        };
        push_enum(mod, res);
    }
}

typedef struct {
    const char *name;
    size_t name_len;
    const char *params[8];
    size_t param_lens[8];
    size_t param_count;
    const char *body;
    size_t body_len;
} RsMacroRule;

static void mb_grow_copy(char **buf, size_t *len, size_t *cap, const char *s, size_t n) {
    if (*len + n + 1 > *cap) {
        size_t ncap = (*cap ? *cap * 2 : 1024);
        while (ncap < *len + n + 1) ncap *= 2;
        *buf = (char *)realloc(*buf, ncap);
        *cap = ncap;
    }
    memcpy(*buf + *len, s, n);
    *len += n;
    (*buf)[*len] = '\0';
}

static const char *expand_macro_rules(const char *src, RsArena *arena) {
    if (!strstr(src, "macro_rules!")) return src;
    RsMacroRule rules[32];
    size_t rule_count = 0;

    char *out = NULL;
    size_t olen = 0, ocap = 0;
    const char *cur_src = src;
    for (int pass = 0; pass < 4; pass++) {
        olen = 0;
        if (out) out[0] = '\0';
        bool did_expand = false;
        const char *p = cur_src;
    while (*p) {
        if (strncmp(p, "macro_rules!", 12) == 0 && rule_count < 32) {
            p += 12;
            while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;
            const char *ns = p;
            while (isalnum((unsigned char)*p) || *p == '_') p++;
            size_t nl = (size_t)(p - ns);
            while (*p && *p != '{') p++;
            if (*p == '{') p++;
            /* Parse one or more arms: ( $p1:expr, ... ) => { body } ; */
            while (*p) {
                while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r' || *p == ';') p++;
                if (*p == '}') { p++; break; }
                if (*p != '(') { p++; continue; }
                p++;
                RsMacroRule r;
                memset(&r, 0, sizeof(r));
                r.name = ns;
                r.name_len = nl;
                while (*p && *p != ')') {
                    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r' || *p == ',') p++;
                    if (*p == ')') break;
                    if (*p == '$') {
                        p++;
                        const char *ps = p;
                        while (isalnum((unsigned char)*p) || *p == '_') p++;
                        if (r.param_count < 8) {
                            r.params[r.param_count] = ps;
                            r.param_lens[r.param_count] = (size_t)(p - ps);
                            r.param_count++;
                        }
                        while (*p && *p != ',' && *p != ')') p++;
                    } else {
                        p++;
                    }
                }
                if (*p == ')') p++;
                while (*p && *p != '{') p++;
                if (*p == '{') p++;
                const char *bs = p;
                int depth = 1;
                while (*p && depth > 0) {
                    if (*p == '{') depth++;
                    else if (*p == '}') depth--;
                    if (depth > 0) p++;
                }
                r.body = bs;
                r.body_len = (size_t)(p - bs);
                if (*p == '}') p++;
                if (rule_count < 32) rules[rule_count++] = r;
            }
            continue;
        }
        /* Check if current identifier matches a macro call `name!(...)` */
        if (isalpha((unsigned char)*p) || *p == '_') {
            const char *is = p;
            while (isalnum((unsigned char)*p) || *p == '_') p++;
            size_t il = (size_t)(p - is);
            if (*p == '!' && p[1] == '(') {
                bool name_known = false;
                for (size_t ri = 0; ri < rule_count; ri++) {
                    if (rules[ri].name_len == il && memcmp(rules[ri].name, is, il) == 0) {
                        name_known = true;
                        break;
                    }
                }
                if (name_known) {
                    p += 2; /* skip '!(' */
                    const char *args[8];
                    size_t arg_lens[8];
                    size_t ac = 0;
                    while (*p && *p != ')') {
                        while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;
                        if (*p == ')') break;
                        const char *as = p;
                        int pd = 0;
                        while (*p) {
                            if (*p == '(') pd++;
                            else if (*p == ')') { if (pd == 0) break; pd--; }
                            else if (*p == ',' && pd == 0) break;
                            p++;
                        }
                        if (ac < 8) { args[ac] = as; arg_lens[ac] = (size_t)(p - as); ac++; }
                        if (*p == ',') p++;
                    }
                    if (*p == ')') p++;
                    int matched = -1;
                    for (size_t ri = 0; ri < rule_count; ri++) {
                        if (rules[ri].name_len == il && memcmp(rules[ri].name, is, il) == 0 &&
                            rules[ri].param_count == ac) {
                            matched = (int)ri;
                            break;
                        }
                    }
                    if (matched < 0) continue;
                    const RsMacroRule *r = &rules[matched];
                    /* Expand body substituting $param -> arg */
                    const char *bp = r->body;
                    const char *be = r->body + r->body_len;
                    while (bp < be) {
                        if (*bp == '$') {
                            bp++;
                            const char *ps = bp;
                            while (bp < be && (isalnum((unsigned char)*bp) || *bp == '_')) bp++;
                            size_t pl = (size_t)(bp - ps);
                            bool replaced = false;
                            for (size_t pi = 0; pi < r->param_count && pi < ac; pi++) {
                                if (r->param_lens[pi] == pl && memcmp(r->params[pi], ps, pl) == 0) {
                                    mb_grow_copy(&out, &olen, &ocap, args[pi], arg_lens[pi]);
                                    replaced = true;
                                    break;
                                }
                            }
                            if (!replaced) {
                                mb_grow_copy(&out, &olen, &ocap, "$", 1);
                                mb_grow_copy(&out, &olen, &ocap, ps, pl);
                            }
                        } else {
                            mb_grow_copy(&out, &olen, &ocap, bp, 1);
                            bp++;
                        }
                    }
                    did_expand = true;
                    continue;
                }
            }
            mb_grow_copy(&out, &olen, &ocap, is, il);
            continue;
        }
        mb_grow_copy(&out, &olen, &ocap, p, 1);
        p++;
    }
    if (!out) break;
    char *next_src = (char *)rs_alloc(arena, olen + 1);
    memcpy(next_src, out, olen + 1);
    cur_src = next_src;
    if (!did_expand) break;
    }
    free(out);
    return cur_src;
}

void rs_parse_module(const char *src, RsModule *mod) {
    s_closure_count = 0;
    s_closure_seq = 0;
    s_parse_local_count = 0;
    s_type_alias_count = 0;
    src = expand_macro_rules(src, &mod->arena);
    register_prelude_enums(mod, src);
    RsParser p;
    memset(&p, 0, sizeof(p));
    p.mod = mod;
    rs_lex_init(&p.lex, src);
    parse_top_items_until(&p, RS_TOK_EOF);
}
