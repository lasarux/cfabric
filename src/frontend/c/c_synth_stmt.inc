
static void synth_branch_false_or(uint32_t false_lbl);
static void synth_branch_true_or(uint32_t true_lbl);

static void synth_branch_atom(bool jump_if_true, uint32_t target_lbl) {
    CF_CHECK_STACK();
    if (peek_kind() == TOK_LPAREN && expr_has_short_circuit(cf_token_pos + 1, TOK_RPAREN)) {
        uint32_t p = cf_token_pos + 1;
        int depth = 0;
        while (g_cf.tokens[p].kind != TOK_EOF) {
            uint16_t tk = g_cf.tokens[p].kind;
            if (tk == TOK_LPAREN || tk == TOK_LBRACK) depth++;
            else if (tk == TOK_RPAREN || tk == TOK_RBRACK) {
                if (depth == 0) break;
                depth--;
            }
            p++;
        }
        uint16_t after = (g_cf.tokens[p].kind == TOK_RPAREN) ? g_cf.tokens[p + 1].kind : TOK_EOF;
        if (after == TOK_RPAREN || after == TOK_SEMI || after == TOK_LAND || after == TOK_LOR) {
            cf_token_pos++;
            if (jump_if_true) synth_branch_true_or(target_lbl);
            else              synth_branch_false_or(target_lbl);
            expect_tok(TOK_RPAREN, "')'");
            return;
        }
    }
    ExprVal v = synth_prec(3);
    uint16_t bw = to_bool_wire(v);
    flush_dirty_flops();
    emit_node(jump_if_true ? OP_BRNZ : OP_BRZ, 0, 0, bw, WIRE_NONE, WIRE_NONE, (int32_t)target_lbl);
    flush_and_invalidate_flops();
}

static void synth_branch_false_and(uint32_t false_lbl) {
    synth_branch_atom(false, false_lbl);
    while (peek_kind() == TOK_LAND) {
        cf_token_pos++;
        synth_branch_atom(false, false_lbl);
    }
}

static void synth_branch_true_and(uint32_t true_lbl) {
    if (!scan_next_top_op(cf_token_pos, TOK_LOR, TOK_LAND)) {
        synth_branch_atom(true, true_lbl);
        return;
    }
    uint32_t lbl_skip = alloc_label();
    while (scan_next_top_op(cf_token_pos, TOK_LOR, TOK_LAND)) {
        synth_branch_atom(false, lbl_skip);
        expect_tok(TOK_LAND, "'&&'");
    }
    synth_branch_atom(true, true_lbl);
    emit_label(lbl_skip);
}

static void synth_branch_false_or(uint32_t false_lbl) {
    if (!scan_next_top_op(cf_token_pos, TOK_RPAREN, TOK_LOR)) {
        synth_branch_false_and(false_lbl);
        return;
    }
    uint32_t lbl_true = alloc_label();
    while (scan_next_top_op(cf_token_pos, TOK_RPAREN, TOK_LOR)) {
        synth_branch_true_and(lbl_true);
        expect_tok(TOK_LOR, "'||'");
    }
    synth_branch_false_and(false_lbl);
    emit_label(lbl_true);
}

static void synth_branch_true_or(uint32_t true_lbl) {
    synth_branch_true_and(true_lbl);
    while (peek_kind() == TOK_LOR) {
        cf_token_pos++;
        synth_branch_true_and(true_lbl);
    }
}

static UserLabel *get_or_alloc_user_label(CfStr name) {
    for (uint32_t i = 0; i < s_user_lbl_count; i++) {
        if (cf_str_eq(s_user_lbls[i].name, name)) return &s_user_lbls[i];
    }
    uint32_t label = alloc_label();
    if (s_user_lbl_count == s_user_lbl_capacity) {
        uint32_t capacity = s_user_lbl_capacity ? s_user_lbl_capacity * 2 : 32;
        UserLabel *labels = realloc(s_user_lbls, (size_t)capacity * sizeof(*labels));
        if (!labels) cf_die((int)cur_line(), "cannot grow goto label table");
        s_user_lbls = labels;
        s_user_lbl_capacity = capacity;
    }
    UserLabel *ul = &s_user_lbls[s_user_lbl_count++];
    *ul = (UserLabel){.name = name, .lbl_id = label};
    s_user_lbl_highwater = g_cf.label_count;
    return ul;
}

static void check_computed_goto_target(void) {
    if ((g_cf.cli_flags & (CLI_VERILOG | CLI_BARE_METAL)) ||
        (g_cf.target_arch != ARCH_ARM64 && g_cf.target_arch != ARCH_X64 &&
         g_cf.target_arch != ARCH_RV64))
        cf_die((int)cur_line(), "computed goto requires a hosted ARM64, x86-64 or RV64 target");
}

static uint32_t parse_label_address(void) {
    check_computed_goto_target();
    if (!s_cur_core) cf_die((int)cur_line(), "label address used outside a function");
    cf_token_pos++;
    if (peek_kind() != TOK_IDENT) cf_die((int)cur_line(), "expected label name after &&");
    UserLabel *ul = get_or_alloc_user_label(tok_name(cur_tok()));
    cf_token_pos++;
    ul->address_taken = true;
    s_cur_core->label_addresses = 1;
    return ul->lbl_id;
}

static CfStr asm_string(void) {
    if (peek_kind() != TOK_STR) cf_die((int)cur_line(), "expected assembly string");
    const Token *t = cur_tok();
    cf_token_pos++;
    return cf_str(g_cf.str_pool + t->val, t->len);
}

#include "c_inline_asm.inc"

/* The key of a case constant is exactly the wire value the dispatch compares:
 * narrow types truncate (the coerced constant goes through the SXT/UXT
 * extension ops), 64-bit types keep all bits. The key is stored *biased*:
 * signed values have their sign bit flipped so the whole uint64 space sorts
 * in value order and every comparison (sort, dedupe, overlap) can be plain
 * unsigned. switch_case_plain() undoes the bias for emission. */
#define CF_SWITCH_KEY_BIAS UINT64_C(0x8000000000000000)

static uint64_t switch_case_key(int64_t value, CType type, bool is_unsigned) {
    uint64_t key;
    switch (type.base) {
    case TY_BOOL: key = value != 0; break;
    case TY_U8:   key = (uint8_t)value; break;
    case TY_I8:   key = (uint64_t)(int64_t)(int8_t)value; break;
    case TY_U16:  key = (uint16_t)value; break;
    case TY_I16:  key = (uint64_t)(int64_t)(int16_t)value; break;
    case TY_U32:  key = (uint32_t)value; break;
    case TY_I32:  key = (uint64_t)(int64_t)(int32_t)value; break;
    default:      key = (uint64_t)value; break;
    }
    return is_unsigned ? key : key ^ CF_SWITCH_KEY_BIAS;
}

static int64_t switch_case_plain(uint64_t key, bool is_unsigned) {
    return is_unsigned ? (int64_t)key : (int64_t)(key ^ CF_SWITCH_KEY_BIAS);
}

static int switch_case_cmp(const void *a, const void *b) {
    const SwitchCase *x = (const SwitchCase *)a, *y = (const SwitchCase *)b;
    if (x->lo != y->lo) return x->lo < y->lo ? -1 : 1;
    return x->seq < y->seq ? -1 : 1;
}

/* One sorted interval as a leaf: EQ for singletons, the two-compare range
 * check otherwise. Both fall through to the default label on a miss. */
static void emit_switch_tree_leaf(const SwitchCase *c, uint16_t value, CType type,
                                  bool is_unsigned, uint32_t default_label) {
    uint16_t lo = coerce_wire(emit_const_int(switch_case_plain(c->lo, is_unsigned)),
                              word_int_type(false), type);
    uint16_t cmp;
    if (c->lo == c->hi) {
        cmp = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, value, lo, WIRE_NONE, 0);
    } else {
        uint16_t hi = coerce_wire(emit_const_int(switch_case_plain(c->hi, is_unsigned)),
                                  word_int_type(false), type);
        cmp = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, is_unsigned ? CC_HS : CC_GE, value, lo, WIRE_NONE, 0);
        uint16_t upper = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, is_unsigned ? CC_LS : CC_LE,
                                   value, hi, WIRE_NONE, 0);
        cmp = emit_node(OP_AND, FLAG_PURE | FLAG_BOOL, 0, cmp, upper, WIRE_NONE, 0);
    }
    emit_node(OP_BRNZ, 0, 0, cmp, WIRE_NONE, WIRE_NONE, (int32_t)c->label);
    emit_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)default_label);
}

/* Emit [lo..hi] of the sorted, pairwise-disjoint interval array. The right
 * half falls through; the left half is behind a label. Splits compare against
 * the first key of the right half, so `value < split` proves the left half is
 * the only place the value can match. */
static void emit_switch_tree(uint32_t lo, uint32_t hi, uint16_t value, CType type,
                             bool is_unsigned, uint32_t default_label) {
    if (lo == hi) {
        emit_switch_tree_leaf(&s_switch_sorted[lo], value, type, is_unsigned, default_label);
        return;
    }
    uint32_t m = lo + (hi - lo + 1) / 2;
    uint16_t split = coerce_wire(emit_const_int(switch_case_plain(s_switch_sorted[m].lo, is_unsigned)),
                                 word_int_type(false), type);
    uint16_t ge = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, is_unsigned ? CC_HS : CC_GE,
                            value, split, WIRE_NONE, 0);
    uint32_t left_lbl = alloc_label();
    emit_node(OP_BRZ, 0, 0, ge, WIRE_NONE, WIRE_NONE, (int32_t)left_lbl);
    emit_switch_tree(m, hi, value, type, is_unsigned, default_label);
    emit_label(left_lbl);
    emit_switch_tree(lo, m - 1, value, type, is_unsigned, default_label);
}

static void synth_stmt(void) {
    synth_stmt_value(NULL);
}

/* return f(args); in f itself, as a jump back to the body when the arguments
 * fit in registers.  Emits nothing and returns false otherwise. */
static CF_NOINLINE bool synth_self_tail_call(void) {
    uint32_t tail_pos = cf_token_pos;  /* the function name: bail-out point */
    /* The whole tail-call attempt is speculative: the arguments are
     * parsed (and may emit calls with real side effects) before we
     * discover whether the call can actually be a tail call.  If it
     * cannot, everything it emitted has to come back out, or the
     * ordinary `return expr;` path would emit the argument
     * evaluation a second time.  Same snapshot shape as sizeof(). */
    uint32_t saved_nodes   = g_cf.node_count;
    uint32_t saved_consts  = g_cf.const_count;
    uint32_t saved_labels  = g_cf.label_count;
    uint16_t saved_locals  = s_cur_core ? s_cur_core->num_locals : 0;
    uint16_t save_vw[MAX_LOCALS];
    uint8_t  save_vd[MAX_LOCALS];
    memcpy(save_vw, s_var_wire, sizeof(save_vw));
    memcpy(save_vd, s_var_dirty, sizeof(save_vd));
    cf_token_pos += 2; /* skip name and '(' */
    ExprVal args[MAX_CALL_ARGS];
    uint16_t nargs = 0;
    if (peek_kind() != TOK_RPAREN) {
        for (;;) {
            if (nargs >= MAX_CALL_ARGS) cf_die((int)cur_line(), "too many call arguments (max %d)", MAX_CALL_ARGS);
            args[nargs++] = synth_assign();
            if (peek_kind() == TOK_COMMA) { cf_token_pos++; continue; }
            break;
        }
    }
    expect_tok(TOK_RPAREN, "')'");
    expect_tok(TOK_SEMI, "';'");
    check_call_arity((int)cur_line(), symbol_name(SYM_CORE, s_cur_core_id), (unsigned)nargs,
                     s_cur_core->num_params, s_cur_core->is_variadic != 0);
    uint16_t coerced[MAX_CALL_ARGS];
    CType ptypes[MAX_CALL_ARGS];
    for (uint16_t i = 0; i < nargs; i++) {
        CType pty = (i < s_cur_core->num_params)
                    ? g_cf.param_types[s_cur_core->param_offset + i] : variadic_arg_type(args[i].type);
        ptypes[i] = pty;
        coerced[i] = convert_value(args[i].wire, args[i].type, pty);
    }
    /* Does any argument miss the register file?  A self-tail-call
     * lowers to a bare `b` to the callee's body, but OP_ARG has
     * already subtracted an outgoing stack area from sp for the
     * arguments past x0-x7/d0-d7 -- and OP_CORE_TAIL, unlike
     * OP_CORE_CALL and OP_EXTERN_CALL, neither releases it nor
     * places the arguments where the callee will look for them.
     * `return f(12 int args)` therefore crashed with SIGBUS on
     * every backend, while the identical call written as
     * `int r = f(...); return r;` was correct.  Rather than try to
     * build a real stack-argument tail call, fall back to the
     * normal call+return path.  x86-64 has only 6 integer regs. */
    int int_regs = (g_cf.target_arch == ARCH_X64) ? 6 : 8;
    int n_int = 0, n_fp = 0;
    bool stack_args = s_cur_core->local_mem_bytes || s_cur_core->dynamic_stack;
    for (uint16_t i = 0; i < nargs; i++) {
        if (ty_is_float(ptypes[i])) {
            if (n_fp++ >= 8) stack_args = true;
        } else {
            if (n_int++ >= int_regs) stack_args = true;
        }
    }
    if (!stack_args) {
        uint8_t int_idx = 0, fp_idx = 0;
        for (uint16_t i = 0; i < nargs; i++) {
            uint8_t fl = type_wire_flags(ptypes[i]);
            uint8_t ridx = (fl & FLAG_FLOAT) ? fp_idx++ : int_idx++;
            uint16_t an = emit_node(OP_ARG, fl, ridx, coerced[i], WIRE_NONE, WIRE_NONE, 0);
            g_cf.nodes[an].next = 0xFFFFu;
        }
        emit_node(OP_CORE_TAIL, 0, (uint8_t)nargs,
                  WIRE_NONE, WIRE_NONE, WIRE_NONE, s_cur_core_id);
        s_cur_core->has_tail_call = 1;
        g_cf.stat_tail_calls++;
        flush_and_invalidate_flops();
        return true;
    }
    /* Rewind so the ordinary `return expr;` path re-parses the
     * statement, and discard everything the speculative attempt
     * emitted. */
    g_cf.node_count  = saved_nodes;
    g_cf.const_count = saved_consts;
    g_cf.label_count = saved_labels > s_user_lbl_highwater ? saved_labels : s_user_lbl_highwater;
    s_cur_core->local_mem_bytes = 0;
    if (s_cur_core) s_cur_core->num_locals = saved_locals;
    memcpy(s_var_wire, save_vw, sizeof(save_vw));
    memcpy(s_var_dirty, save_vd, sizeof(save_vd));
    cf_token_pos = tail_pos;
    return false;
}

static void synth_stmt_value(ExprVal *value) {
    CF_CHECK_STACK();
    uint16_t k = peek_kind();
    if (k == TOK_KW_CASE || k == TOK_KW_DEFAULT) {
        do {
            if (!s_switch_body || s_switch_body->next == s_switch_body->end ||
                s_switch_labels[s_switch_body->next].token != cf_token_pos)
                cf_die((int)cur_line(), "case or default label outside switch body");
            const SwitchLabel *label = &s_switch_labels[s_switch_body->next++];
            flush_and_invalidate_flops();
            emit_label(label->label);
            cf_token_pos = label->statement;
            k = peek_kind();
        } while (k == TOK_KW_CASE || k == TOK_KW_DEFAULT);
        if (k == TOK_RBRACE) return;
        if (cf_is_type_start(cf_token_pos)) { synth_local_decl(); return; }
    }

    /* The break/continue stacks are fixed at 32 entries and none of the eight
     * push sites checked the depth, so a 33rd nested loop or switch wrote past
     * s_break_lbl[]/s_cont_lbl[]/s_loop_is_switch[] into adjacent .bss.  Every
     * push is reached from one of these four statement keywords, and
     * synth_parallel_sites() re-seeds s_loop_sp to 0 before its own push, so
     * checking here covers all eight. */
    if (s_loop_sp >= 32 &&
        (k == TOK_KW_FOR || k == TOK_KW_WHILE || k == TOK_KW_DO || k == TOK_KW_SWITCH))
        cf_die((int)cur_line(), "nested loops/switches exceed %d", 32);

    if (k == TOK_SEMI) { cf_token_pos++; return; }
    if (k == TOK_LBRACE) { synth_block(NULL); return; }
    const Token *next = cur_tok() + 1;
    if (tok_is_ident_eq(cur_tok(), CF_STR_LIT("__asm__")) ||
        tok_is_ident_eq(cur_tok(), CF_STR_LIT("__asm")) ||
        (tok_is_ident_eq(cur_tok(), CF_STR_LIT("asm")) &&
         (next->kind == TOK_LPAREN || next->kind == TOK_KW_VOLATILE ||
          tok_is_ident_eq(next, CF_STR_LIT("__volatile__")) ||
          tok_is_ident_eq(next, CF_STR_LIT("__volatile"))))) {
        synth_inline_asm();
        return;
    }

    /* User label: `ident: stmt` */
    if (k == TOK_IDENT && g_cf.tokens[cf_token_pos + 1].kind == TOK_COLON) {
        CfStr lname = tok_name(cur_tok());
        cf_token_pos += 2;
        flush_and_invalidate_flops();
        UserLabel *ul = get_or_alloc_user_label(lname);
        if (ul->def_node) cf_die((int)cur_line(), "duplicate label '%.*s'", CF_STR_FMT(lname));
        ul->def_node = g_cf.node_count + 1;
        emit_label(ul->lbl_id);
        if (peek_kind() != TOK_RBRACE && peek_kind() != TOK_EOF) {
            synth_stmt();
        }
        return;
    }

    if (k == TOK_KW_GOTO) {
        cf_token_pos++;
        if (peek_kind() == TOK_STAR) {
            check_computed_goto_target();
            cf_token_pos++;
            ExprVal address = synth_expr();
            if (!ty_is_ptr_or_arr(address.type)) cf_die((int)cur_line(), "computed goto requires a pointer");
            expect_tok(TOK_SEMI, "';' after computed goto");
            flush_and_invalidate_flops();
            emit_node(OP_JMP_IND, 0, 0, address.wire, WIRE_NONE, WIRE_NONE, 0);
            s_cur_core->label_addresses = 1;
            return;
        }
        if (peek_kind() != TOK_IDENT) cf_die((int)cur_line(), "expected label name after goto");
        CfStr lname = tok_name(cur_tok());
        cf_token_pos++;
        expect_tok(TOK_SEMI, "';' after goto");
        uint32_t lid = get_or_alloc_user_label(lname)->lbl_id;
        flush_and_invalidate_flops();
        emit_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)lid);
        return;
    }

    /* return [expr]; (with automatic O(1) self-tail-call optimization!) */
    if (k == TOK_KW_RETURN) {
        cf_token_pos++;
        if (peek_kind() == TOK_SEMI) {
            cf_token_pos++;
            flush_dirty_flops();
            emit_node(OP_RET, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, 0);
            flush_and_invalidate_flops();
            return;
        }
        /* Check for direct self-tail-call: return <cur_core_name>(args); */
        if (peek_kind() == TOK_IDENT &&
            tok_is_ident_eq(cur_tok(), symbol_name(SYM_CORE, s_cur_core_id)) &&
            g_cf.tokens[cf_token_pos + 1].kind == TOK_LPAREN &&
            s_cur_core->local_mem_bytes == 0 &&
            !((CF_ABI_DARWIN || cf_target_windows()) && g_cf.target_arch == ARCH_ARM64 &&
              s_cur_core->is_variadic) &&
            !cf_preemptible_function(s_cur_core) && !cf_core_has_quad_abi(s_cur_core) &&
            !ty_is_struct(s_cur_core->ret_type)) {
            uint32_t p = cf_token_pos + 2;
            int depth = 1;
            while (g_cf.tokens[p].kind != TOK_EOF && depth > 0) {
                if (g_cf.tokens[p].kind == TOK_LPAREN) depth++;
                else if (g_cf.tokens[p].kind == TOK_RPAREN) depth--;
                p++;
            }
            if (g_cf.tokens[p].kind == TOK_SEMI && synth_self_tail_call()) return;
        }
        ExprVal rv = synth_expr();
        expect_tok(TOK_SEMI, "';' after return");
        uint16_t rw = convert_value(rv.wire, rv.type, s_cur_core->ret_type);
        flush_dirty_flops();
        emit_node(OP_RET, type_wire_flags(s_cur_core->ret_type), ty_is_quad(s_cur_core->ret_type) ? ARG_QUAD : 0,
                  rw, WIRE_NONE, WIRE_NONE, ty_is_wide_int(s_cur_core->ret_type) ? 8 : 0);
        flush_and_invalidate_flops();
        return;
    }

    /* if (cond) stmt [else stmt] — with automatic Branchless OP_MUX & direct short-circuit! */
    if (k == TOK_KW_IF) {
        cf_token_pos++;
        expect_tok(TOK_LPAREN, "'(' after if");
        if (expr_has_short_circuit(cf_token_pos, TOK_RPAREN)) {
            uint32_t lbl_else = alloc_label();
            uint32_t lbl_end  = alloc_label();
            synth_branch_false_or(lbl_else);
            expect_tok(TOK_RPAREN, "')' after if condition");
            synth_stmt();
            flush_and_invalidate_flops();
            if (peek_kind() == TOK_KW_ELSE) {
                cf_token_pos++;
                emit_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)lbl_end);
                emit_label(lbl_else);
                synth_stmt();
                flush_and_invalidate_flops();
                emit_label(lbl_end);
            } else {
                emit_label(lbl_else);
            }
            return;
        }
        ExprVal cond = synth_expr();
        expect_tok(TOK_RPAREN, "')' after if condition");
        uint16_t cw = to_bool_wire(cond);

        /* Lookahead: can both branches synthesize as pure branchless MUX?
         * RV64IMAFD has no conditional select, so if-conversion is a pessimisation
         * there: it forces both arms to be computed eagerly, while a real branch
         * executes only one. Keep the branching form on RV64 (same reason the SIMD
         * path is disabled for it). */
        uint32_t probe = cf_token_pos;
        if (0 && g_cf.target_arch != ARCH_RV64 && g_cf.target_arch != ARCH_XTENSA &&
            can_mux_branch(&probe) && g_cf.tokens[probe].kind == TOK_KW_ELSE) {
            uint32_t probe_else = probe + 1;
            if (can_mux_branch(&probe_else)) {
                /* Snapshot SSA wire table before then-branch */
                uint16_t base_w[MAX_LOCALS], then_w[MAX_LOCALS];
                uint8_t  base_d[MAX_LOCALS], then_d[MAX_LOCALS];
                memcpy(base_w, s_var_wire, sizeof(base_w));
                memcpy(base_d, s_var_dirty, sizeof(base_d));

                /* Synthesize then-arm combinationally */
                if (peek_kind() == TOK_LBRACE) {
                    cf_token_pos++;
                    while (peek_kind() != TOK_RBRACE) synth_stmt();
                    cf_token_pos++;
                } else {
                    synth_stmt();
                }
                memcpy(then_w, s_var_wire, sizeof(then_w));
                memcpy(then_d, s_var_dirty, sizeof(then_d));

                /* Restore pre-if wires and synthesize else-arm combinationally */
                memcpy(s_var_wire, base_w, sizeof(base_w));
                memcpy(s_var_dirty, base_d, sizeof(base_d));
                expect_tok(TOK_KW_ELSE, "'else'");
                if (peek_kind() == TOK_LBRACE) {
                    cf_token_pos++;
                    while (peek_kind() != TOK_RBRACE) synth_stmt();
                    cf_token_pos++;
                } else {
                    synth_stmt();
                }

                /* Emit OP_MUX for every variable modified in either arm */
                for (uint32_t i = 0; i < s_local_count; i++) {
                    if (s_locals[i].on_stack) continue;
                    uint16_t sl = s_locals[i].slot;
                    if (then_w[sl] != base_w[sl] || s_var_wire[sl] != base_w[sl]) {
                        uint16_t wt = (then_w[sl] != WIRE_NONE) ? then_w[sl] : read_flop(sl);
                        uint16_t wf = (s_var_wire[sl] != WIRE_NONE) ? s_var_wire[sl] : read_flop(sl);
                        uint8_t fl = FLAG_PURE;
                        if (s_cur_core->slots[sl].is_fp) {
                            fl |= FLAG_FLOAT | (s_cur_core->slots[sl].is_f32 ? FLAG_F32 : 0);
                        }
                        uint16_t mw = emit_node(OP_MUX, fl, 0, wt, wf, cw, 0);
                        write_flop(sl, mw);
                        g_cf.stat_mux_gates++;
                    }
                }
                return;
            }
        }

        /* Standard branching if/else */
        uint32_t lbl_else = alloc_label();
        uint32_t lbl_end  = alloc_label();
        flush_dirty_flops();
        emit_node(OP_BRZ, 0, 0, cw, WIRE_NONE, WIRE_NONE, (int32_t)lbl_else);
        flush_and_invalidate_flops();

        synth_stmt();
        flush_and_invalidate_flops();

        if (peek_kind() == TOK_KW_ELSE) {
            cf_token_pos++;
            emit_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)lbl_end);
            emit_label(lbl_else);
            synth_stmt();
            flush_and_invalidate_flops();
            emit_label(lbl_end);
        } else {
            emit_label(lbl_else);
        }
        return;
    }

    /* while (cond) body — loop-rotated (1 conditional branch per iteration!) */
    if (k == TOK_KW_WHILE) {
        cf_token_pos++;
        uint32_t lbl_top  = alloc_label();
        uint32_t lbl_cont = alloc_label();
        uint32_t lbl_end  = alloc_label();

        expect_tok(TOK_LPAREN, "'(' after while");
        uint32_t cond_pos = cf_token_pos;
        bool sc_cond = expr_has_short_circuit(cond_pos, TOK_RPAREN);
        /* Entry guard: skip loop completely if cond is initially false */
        if (sc_cond) {
            synth_branch_false_or(lbl_end);
            expect_tok(TOK_RPAREN, "')'");
        } else {
            ExprVal cond = synth_expr();
            expect_tok(TOK_RPAREN, "')'");
            uint16_t cw = to_bool_wire(cond);
            flush_dirty_flops();
            emit_node(OP_BRZ, 0, 0, cw, WIRE_NONE, WIRE_NONE, (int32_t)lbl_end);
            flush_and_invalidate_flops();
        }

        emit_label(lbl_top);
        s_break_lbl[s_loop_sp]      = lbl_end;
        s_cont_lbl[s_loop_sp]       = lbl_cont;
        s_loop_is_switch[s_loop_sp] = 0;
        s_loop_sp++;
        synth_stmt();
        s_loop_sp--;

        /* Bottom loop test: single conditional back-edge branch! */
        flush_dirty_flops();
        emit_label(lbl_cont);
        flush_and_invalidate_flops();
        uint32_t after_body = cf_token_pos;
        cf_token_pos = cond_pos;
        if (sc_cond) {
            synth_branch_true_or(lbl_top);
            cf_token_pos = after_body;
        } else {
            ExprVal cond2 = synth_expr();
            cf_token_pos = after_body;
            uint16_t cw2 = to_bool_wire(cond2);
            flush_dirty_flops();
            emit_node(OP_BRNZ, 0, 0, cw2, WIRE_NONE, WIRE_NONE, (int32_t)lbl_top);
            flush_and_invalidate_flops();
        }
        emit_label(lbl_end);
        return;
    }

    /* do stmt while (cond); */
    if (k == TOK_KW_DO) {
        cf_token_pos++;
        uint32_t lbl_top  = alloc_label();
        uint32_t lbl_cond = alloc_label();
        uint32_t lbl_end  = alloc_label();
        flush_and_invalidate_flops();
        emit_label(lbl_top);

        s_break_lbl[s_loop_sp]      = lbl_end;
        s_cont_lbl[s_loop_sp]       = lbl_cond;
        s_loop_is_switch[s_loop_sp] = 0;
        s_loop_sp++;
        synth_stmt();
        s_loop_sp--;

        flush_and_invalidate_flops();
        emit_label(lbl_cond);
        expect_tok(TOK_KW_WHILE, "'while' after do body");
        expect_tok(TOK_LPAREN, "'('");
        if (expr_has_short_circuit(cf_token_pos, TOK_RPAREN)) {
            synth_branch_true_or(lbl_top);
            expect_tok(TOK_RPAREN, "')'");
            expect_tok(TOK_SEMI, "';'");
        } else {
            ExprVal cond = synth_expr();
            expect_tok(TOK_RPAREN, "')'");
            expect_tok(TOK_SEMI, "';'");
            uint16_t cw = to_bool_wire(cond);
            flush_dirty_flops();
            emit_node(OP_BRNZ, 0, 0, cw, WIRE_NONE, WIRE_NONE, (int32_t)lbl_top);
            flush_and_invalidate_flops();
        }
        emit_label(lbl_end);
        return;
    }

    /* for (init; cond; step) body — loop-rotated + general counted-loop unrolling! */
    if (k == TOK_KW_FOR) {
        /* Parallelization facts stashed for the generic lowering path below. */
        int par_unroll_lanes = g_cf.par_threads;
        LocalVar *par_iv_loc = NULL, *par_bound_loc = NULL;
        CfStr     par_iv_name = {0};
        int64_t   par_init_c = 0, par_step_c = 0, par_bound_c = 0;
        bool      par_bound_const = false, par_eligible = false;

        cf_token_pos++;
        uint32_t prev_locals = s_local_count;
        expect_tok(TOK_LPAREN, "'(' after for");
        /* Record init token range and synthesize init */
        uint32_t init_start = cf_token_pos;
        if (peek_kind() == TOK_SEMI) {
            cf_token_pos++;
        } else if (cf_is_type_start(cf_token_pos)) {
            /* The iteration statement is its own scope: `int i;` followed by
             * `for (int i = ...)` is legal shadowing.  The body block gets a
             * nested scope of its own from synth_block(). */
            uint32_t outer_scope = s_scope_current;
            s_scope_current = ++s_scope_next;
            synth_local_decl();
            s_scope_current = outer_scope;
        } else {
            synth_expr();
            expect_tok(TOK_SEMI, "';' in for init");
        }
        uint32_t init_end = cf_token_pos; /* token just after ';' */

        /* Check if init was a simple constant assignment to iv: [type] iv = [-]INT ; */
        bool has_const_init = false;
        int64_t init_c0 = 0;
        CfStr init_iv_name = {0};
        if (init_end >= init_start + 4 && g_cf.tokens[init_end - 1].kind == TOK_SEMI) {
            uint32_t eq_p = init_end - 1;
            if (init_end >= init_start + 4 &&
                g_cf.tokens[init_end - 2].kind == TOK_INT &&
                g_cf.tokens[init_end - 3].kind == TOK_ASSIGN &&
                g_cf.tokens[init_end - 4].kind == TOK_IDENT) {
                init_iv_name = tok_name(&g_cf.tokens[init_end - 4]);
                init_c0 = g_cf.tokens[init_end - 2].val;
                has_const_init = true;
            } else if (init_end >= init_start + 5 &&
                       g_cf.tokens[init_end - 2].kind == TOK_INT &&
                       g_cf.tokens[init_end - 3].kind == TOK_MINUS &&
                       g_cf.tokens[init_end - 4].kind == TOK_ASSIGN &&
                       g_cf.tokens[init_end - 5].kind == TOK_IDENT) {
                init_iv_name = tok_name(&g_cf.tokens[init_end - 5]);
                init_c0 = -g_cf.tokens[init_end - 2].val;
                has_const_init = true;
            } else if (init_end >= init_start + 6 &&
                       g_cf.tokens[init_end - 2].kind == TOK_INT &&
                       (g_cf.tokens[init_end - 3].kind == TOK_PLUS ||
                        g_cf.tokens[init_end - 3].kind == TOK_MINUS) &&
                       g_cf.tokens[init_end - 4].kind == TOK_IDENT &&
                       g_cf.tokens[init_end - 5].kind == TOK_ASSIGN &&
                       g_cf.tokens[init_end - 6].kind == TOK_IDENT) {
                /* Affine init: `iv = <ident> +/- K`.  Folds to a constant when
                 * <ident> currently holds a literal, i.e. when this loop sits
                 * inside an outer loop that is being unrolled.  Triangular
                 * patterns like the 3-body `for (j = i + 1; j < 3; j++)` only
                 * unroll (and therefore only constant-fold their array indices)
                 * this way. */
                CfStr src_name = tok_name(&g_cf.tokens[init_end - 4]);
                int src_idx = cf_synth_find_local(src_name);
                int64_t base = 0;
                if (src_idx >= 0 && slot_const_value(s_locals[src_idx].slot, &base)) {
                    int64_t k = (int64_t)g_cf.tokens[init_end - 2].val;
                    init_iv_name = tok_name(&g_cf.tokens[init_end - 6]);
                    init_c0 = (g_cf.tokens[init_end - 3].kind == TOK_MINUS) ? base - k : base + k;
                    has_const_init = true;
                }
            }
            (void)eq_p;
        }

        /* Pre-scan cond, step, and body boundaries to detect general unrollable counted loops */
        uint32_t cond_pos = cf_token_pos;
        uint32_t cond_end = cond_pos;
        {
            int depth = 0;
            while (g_cf.tokens[cond_end].kind != TOK_EOF) {
                uint16_t tk = g_cf.tokens[cond_end].kind;
                if (tk == TOK_LPAREN || tk == TOK_LBRACK) depth++;
                else if (tk == TOK_RPAREN || tk == TOK_RBRACK) { if (depth > 0) depth--; }
                else if (tk == TOK_SEMI && depth == 0) break;
                cond_end++;
            }
        }
        uint32_t step_pos = (g_cf.tokens[cond_end].kind == TOK_SEMI) ? cond_end + 1 : cond_end;
        uint32_t step_end = step_pos;
        {
            int depth = 0;
            while (g_cf.tokens[step_end].kind != TOK_EOF) {
                uint16_t tk = g_cf.tokens[step_end].kind;
                if (tk == TOK_LPAREN) depth++;
                else if (tk == TOK_RPAREN) { if (depth == 0) break; depth--; }
                step_end++;
            }
        }
        uint32_t body_pos = (g_cf.tokens[step_end].kind == TOK_RPAREN) ? step_end + 1 : step_end;
        uint32_t body_end = (body_pos > step_end) ? skip_for_body_stmt(body_pos) : 0;

        /* Pattern-match counted loop: iv < bound ; (iv++ | ++iv | iv += step) */
        uint16_t cond_kind = (cond_end - cond_pos == 3) ? g_cf.tokens[cond_pos + 1].kind : 0;
        bool cond_ne = (cond_kind == TOK_NE);
        if (body_end > body_pos && cond_end - cond_pos == 3 &&
            g_cf.tokens[cond_pos].kind == TOK_IDENT &&
            (cond_kind == TOK_LT || cond_ne) &&
            s_cur_core->num_locals + 4 < MAX_LOCALS &&
            g_cf.node_count + 1024 < MAX_NODES) {
            CfStr iv_name = tok_name(&g_cf.tokens[cond_pos]);
            int iv_idx = cf_synth_find_local(iv_name);
            LocalVar *iv_loc = (iv_idx >= 0) ? &s_locals[iv_idx] : NULL;

            bool bound_is_const = false, bound_is_var = false;
            int64_t bound_c = 0;
            CfStr bound_name = {0};
            LocalVar *bound_loc = NULL;
            if (g_cf.tokens[cond_pos + 2].kind == TOK_INT) {
                bound_is_const = true;
                bound_c = g_cf.tokens[cond_pos + 2].val;
            } else if (g_cf.tokens[cond_pos + 2].kind == TOK_IDENT) {
                bound_name = tok_name(&g_cf.tokens[cond_pos + 2]);
                int b_idx = cf_synth_find_local(bound_name);
                bound_loc = (b_idx >= 0) ? &s_locals[b_idx] : NULL;
                if (is_unroll_int_var(bound_loc) && bound_loc != iv_loc) bound_is_var = true;
            }

            bool step_is_const = false, step_is_var = false;
            int64_t step_c = 0;
            CfStr step_name = {0};
            LocalVar *step_loc = NULL;
            uint32_t step_len = step_end - step_pos;
            if (step_len == 2 &&
                ((tok_is_ident_eq(&g_cf.tokens[step_pos], iv_name) && g_cf.tokens[step_pos + 1].kind == TOK_INC) ||
                 (g_cf.tokens[step_pos].kind == TOK_INC && tok_is_ident_eq(&g_cf.tokens[step_pos + 1], iv_name)))) {
                step_is_const = true;
                step_c = 1;
            } else if (step_len == 3 &&
                       tok_is_ident_eq(&g_cf.tokens[step_pos], iv_name) &&
                       g_cf.tokens[step_pos + 1].kind == TOK_PLUSEQ) {
                if (g_cf.tokens[step_pos + 2].kind == TOK_INT && g_cf.tokens[step_pos + 2].val > 0) {
                    step_is_const = true;
                    step_c = g_cf.tokens[step_pos + 2].val;
                } else if (g_cf.tokens[step_pos + 2].kind == TOK_IDENT) {
                    step_name = tok_name(&g_cf.tokens[step_pos + 2]);
                    int s_idx = cf_synth_find_local(step_name);
                    step_loc = (s_idx >= 0) ? &s_locals[s_idx] : NULL;
                    if (is_unroll_int_var(step_loc) && step_loc != iv_loc) step_is_var = true;
                }
            }

            bool has_nested, has_ctrl, has_cont, has_branch, has_call, has_decl, has_jump;
            scan_for_body_features(body_pos, body_end,
                                   &has_nested, &has_ctrl, &has_cont,
                                   &has_branch, &has_call, &has_decl, &has_jump);

            bool iv_ok = is_unroll_int_var(iv_loc) &&
                         !has_nested && !has_jump &&
                         !ident_modified_in_tokens(body_pos, body_end, iv_name) &&
                         (!bound_is_var || !ident_modified_in_tokens(body_pos, body_end, bound_name)) &&
                         (!step_is_var  || !ident_modified_in_tokens(body_pos, body_end, step_name));
            bool const_init_match = has_const_init && cf_str_eq(init_iv_name, iv_name);
            uint32_t body_len = body_end - body_pos;

            /* Record parallelizability for the generic path (after the fast paths). */
            par_eligible = !cond_ne && !has_jump && is_unroll_int_var(iv_loc) && const_init_match &&
                           step_is_const && step_c > 0 &&
                           (bound_is_const || bound_is_var) &&
                           !ident_modified_in_tokens(body_pos, body_end, iv_name);
            if (par_eligible) {
                par_iv_loc      = iv_loc;
                par_bound_loc   = bound_loc;
                par_init_c      = init_c0;
                par_step_c      = step_c;
                par_bound_c     = bound_c;
                par_bound_const = bound_is_const;
                par_iv_name = iv_name;
            }

            /* Masked blit (V8): a ternary byte select inside a pointer-walk
             * loop.  Its body is too branchy for the templates below, so it
             * gets its own matcher first.  The ternary's ':' trips the
             * has_jump label heuristic, and the exact body match below is a
             * stronger check than that heuristic anyway. */
            bool iv_ok_blit = is_unroll_int_var(iv_loc) && !has_nested &&
                              !ident_modified_in_tokens(body_pos, body_end, iv_name) &&
                              (!bound_is_var || !ident_modified_in_tokens(body_pos, body_end, bound_name)) &&
                              (!step_is_var  || !ident_modified_in_tokens(body_pos, body_end, step_name));
            if (has_branch && !has_ctrl && !has_call && !has_decl &&
                iv_ok_blit && step_is_const && step_c == 1 && const_init_match &&
                (!cond_ne || init_c0 == 0) &&
                (bound_is_const || bound_is_var)) {
                uint32_t in_s = body_pos, in_e = body_end;
                if (in_e >= in_s + 2 &&
                    g_cf.tokens[in_s].kind == TOK_LBRACE &&
                    g_cf.tokens[in_e - 1].kind == TOK_RBRACE) {
                    in_s++;
                    in_e--;
                }
                if (try_synth_simd_blit(in_s, in_e, body_pos, iv_loc,
                                        bound_is_const, bound_c, bound_loc)) {
                    cf_token_pos = body_end;
                    s_local_count = prev_locals;
                    return;
                }
            }

            /* SIMD before unroll.  Both paths are profitable, but unrolling
             * destroys the loop the vectorizer needs, and one 2-lane iteration
             * is cheaper than the equivalent unrolled scalar bodies.  Without
             * this ordering a 3-trip integrator loop - the shape that dominates
             * N-body kernels - is always unrolled and never vectorised. */
            /* 34 covers a braced two-statement FP pair body (2x16 + braces). */
            if (iv_ok && !cond_ne && !has_branch && !has_ctrl && !has_call && !has_decl &&
                body_len <= 34 && (bound_is_const || bound_is_var) &&
                step_is_const && step_c == 1) {
                uint32_t in_s = body_pos, in_e = body_end;
                if (in_e >= in_s + 2 &&
                    g_cf.tokens[in_s].kind == TOK_LBRACE &&
                    g_cf.tokens[in_e - 1].kind == TOK_RBRACE) {
                    in_s++;
                    in_e--;
                }
                if (try_synth_simd_for(in_s, in_e, body_pos, iv_name, iv_loc,
                                       bound_is_const, bound_c, bound_loc)) {
                    cf_token_pos = body_end;
                    s_local_count = prev_locals;
                    return;
                }
            }

            /* Case A: Full unroll small constant-trip inner loops (1..4 trips, 5..12 call-free trips
             * within size budget, or tiny 1..4-trip call-free nested loops like 3x3/3-body). */
            bool iv_ok_nested = is_unroll_int_var(iv_loc) && !has_jump &&
                                !ident_modified_in_tokens(body_pos, body_end, iv_name);
            if (!cond_ne && (iv_ok || (iv_ok_nested && has_nested)) &&
                const_init_match && bound_is_const && step_is_const && step_c > 0 &&
                bound_c > init_c0 && body_len <= 160) {
                int64_t trips = (bound_c - init_c0 + step_c - 1) / step_c;
                bool full_unroll_ok =
                    (iv_ok && trips >= 1 && trips <= 4) ||
                    (iv_ok && trips >= 5 && trips <= 12 && !has_call &&
                     (uint64_t)trips * (uint64_t)body_len <= 420) ||
                    (iv_ok_nested && has_nested && trips >= 1 && trips <= 4 &&
                     body_len <= 160);
                if (full_unroll_ok) {
                    uint32_t lbl_end = alloc_label();
                    uint16_t saved_nloc = s_cur_core->num_locals;
                    uint16_t saved_nif  = s_cur_core->num_int_flops;
                    uint16_t saved_nff  = s_cur_core->num_fp_flops;
                    uint32_t saved_lmem = s_cur_core->local_mem_bytes;

                    for (int64_t t = 0; t < trips; t++) {
                        if (t > 0 && s_cur_core->local_mem_bytes == saved_lmem) {
                            for (uint16_t s = saved_nloc; s < s_cur_core->num_locals; s++) {
                                s_var_wire[s]  = WIRE_NONE;
                                s_var_dirty[s] = 0;
                            }
                            s_cur_core->num_locals    = saved_nloc;
                            s_cur_core->num_int_flops = saved_nif;
                            s_cur_core->num_fp_flops  = saved_nff;
                        }
                        write_flop(iv_loc->slot, emit_const_int(init_c0 + t * step_c));
                        uint32_t lbl_iter = alloc_label();
                        s_break_lbl[s_loop_sp]      = lbl_end;
                        s_cont_lbl[s_loop_sp]       = lbl_iter;
                        s_loop_is_switch[s_loop_sp] = 0;
                        s_loop_sp++;
                        cf_token_pos = body_pos;
                        synth_stmt();
                        s_loop_sp--;
                        if (has_cont) {
                            flush_dirty_flops();
                            emit_label(lbl_iter);
                            flush_and_invalidate_flops();
                        }
                    }
                    write_flop(iv_loc->slot, emit_const_int(init_c0 + trips * step_c));
                    flush_dirty_flops();
                    emit_label(lbl_end);
                    flush_and_invalidate_flops();

                    cf_token_pos = body_end;
                    s_local_count = prev_locals;
                    return;
                }
            }

            /* Zero-trip counted loop: the init and the bound are both folded
             * constants and the init already reaches/passes the bound, so the
             * body never runs.  Emit nothing.  This matters beyond the usual
             * dead-code argument: the residual loop's body still *synthesizes*
             * its indexed array accesses (here `px[j]` with a runtime `j`),
             * and those accesses taint the array's stack base, which stops
             * pass_sroa from promoting the array into Flip-Flops even though
             * the loop can never execute. */
            if ((iv_ok || (iv_ok_nested && has_nested)) &&
                const_init_match && bound_is_const && step_is_const && step_c > 0 &&
                init_c0 >= bound_c) {
                flush_dirty_flops();
                cf_token_pos = body_end;
                s_local_count = prev_locals;
                return;
            }

            /* Case B: 4x/2x unroll constant-trip inner loops (e.g. Mandelbrot i < 64, peer scans) */
            if (getenv("CF_UNROLL_DEBUG") && bound_is_const && bound_c >= 1000)
                fprintf(stderr, "[unroll] L%u iv_ok=%d init_match=%d step_const=%d body_len=%u has_call=%d has_cont=%d\n",
                        cur_line(), (int)iv_ok, (int)const_init_match, (int)step_is_const,
                        body_len, (int)has_call, (int)has_cont);
            /* CF_UNROLL2=1 experiments with 2x unrolling of loops Case B refuses:
             * bodies containing nested loops or calls (the 3-Body step loop has
             * both, and the call is inlined later, so the front end cannot know
             * it will disappear).  Capped at 2 so code growth stays bounded. */
            bool unroll_b2 = false;
            if (!(iv_ok && body_len <= 90) && !getenv("CF_NO_UNROLL2") &&
                iv_ok_nested && const_init_match && bound_is_const && step_is_const &&
                step_c > 0 && bound_c > init_c0 && body_len <= 260 &&
                /* Two gates learned by measurement, both needed:
                 *  - a call in the body (it is inlined later and brings the
                 *    div/sqrt with it);
                 *  - a LONG trip count, because unrolling is paid for by many
                 *    iterations.  Without the trip gate this fired on
                 *    Navier-Stokes' 8-trip `it` loop and duplicated the whole
                 *    triple-nested sweep: -43%.  Without the call gate it fired
                 *    on tight arithmetic stencils and bloated them: -41%. */
                has_call) {
                int64_t rtrips = (bound_c - init_c0 + step_c - 1) / step_c;
                if (rtrips >= 1000) unroll_b2 = true;
            }
            if (unroll_b2) {
                unroll_b2 = true;
            }
            if (unroll_b2 ||
                (iv_ok && const_init_match && bound_is_const && step_is_const && step_c > 0 &&
                 bound_c > init_c0 && !has_call && body_len <= 90)) {
                int64_t trips = (bound_c - init_c0 + step_c - 1) / step_c;
                int uf = 0;
                if (!unroll_b2 && trips >= 8 && (trips % 4) == 0 &&
                    init_c0 + trips * step_c == bound_c && body_len <= 80 && !has_cont) {
                    uf = 4;
                } else if (trips >= 8 && (trips % 2) == 0 && init_c0 + trips * step_c == bound_c) {
                    uf = 2;
                }
                if (uf > 0) {
                    uint32_t lbl_top = alloc_label();
                    uint32_t lbl_end = alloc_label();

                    flush_and_invalidate_flops();
                    emit_label(lbl_top);

                    uint16_t saved_nloc = s_cur_core->num_locals;
                    uint16_t saved_nif  = s_cur_core->num_int_flops;
                    uint16_t saved_nff  = s_cur_core->num_fp_flops;
                    uint32_t saved_lmem = s_cur_core->local_mem_bytes;

                    for (int u = 0; u < uf; u++) {
                        if (u > 0 && s_cur_core->local_mem_bytes == saved_lmem) {
                            /* Reuse block-local Flip-Flop slots across unrolled copies (0 extra regs!) */
                            for (uint16_t s = saved_nloc; s < s_cur_core->num_locals; s++) {
                                s_var_wire[s]  = WIRE_NONE;
                                s_var_dirty[s] = 0;
                            }
                            s_cur_core->num_locals    = saved_nloc;
                            s_cur_core->num_int_flops = saved_nif;
                            s_cur_core->num_fp_flops  = saved_nff;
                        }
                        uint32_t lbl_cont = alloc_label();
                        s_break_lbl[s_loop_sp]      = lbl_end;
                        s_cont_lbl[s_loop_sp]       = lbl_cont;
                        s_loop_is_switch[s_loop_sp] = 0;
                        s_loop_sp++;
                        cf_token_pos = body_pos;
                        synth_stmt();
                        s_loop_sp--;
                        if (has_cont) {
                            flush_dirty_flops();
                            emit_label(lbl_cont);
                            flush_and_invalidate_flops();
                        }
                        uint16_t cur = read_flop(iv_loc->slot);
                        uint16_t sw  = emit_const_int(step_c);
                        uint16_t nxt = emit_node(OP_ADD, FLAG_PURE, 0, cur, sw, WIRE_NONE, 0);
                        write_flop(iv_loc->slot, nxt);
                        if (u == uf - 1) {
                            uint16_t bw  = emit_const_int(bound_c);
                            uint16_t cmp = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, nxt, bw, WIRE_NONE, 0);
                            flush_dirty_flops();
                            emit_node(OP_BRNZ, 0, 0, cmp, WIRE_NONE, WIRE_NONE, (int32_t)lbl_top);
                            flush_and_invalidate_flops();
                        }
                    }
                    emit_label(lbl_end);

                    cf_token_pos = body_end;
                    s_local_count = prev_locals;
                    return;
                }
            }

            /* Case C0b: V6b shifted-index max/min relaxation (DP updates with a
             * max_int()/min_int() helper, which the other gates exclude). */
            if (!has_nested && !has_ctrl && !has_jump &&
                step_is_const && step_c == 1 && body_len <= 26 &&
                (bound_is_const || bound_is_var)) {
                uint32_t in_s = body_pos, in_e = body_end;
                if (in_e >= in_s + 2 &&
                    g_cf.tokens[in_s].kind == TOK_LBRACE &&
                    g_cf.tokens[in_e - 1].kind == TOK_RBRACE) {
                    in_s++;
                    in_e--;
                }
                if (try_synth_simd_shift_max_for(in_s, in_e, body_pos, iv_name, iv_loc,
                                                 bound_is_const, bound_c, bound_loc)) {
                    cf_token_pos = body_end;
                    s_local_count = prev_locals;
                    return;
                }
            }

            /* Case C0: 128-bit SIMD Conditional Min/Max Relaxation (Floyd-Warshall, DP, clamping) */
            if (iv_ok && has_branch && !has_ctrl && !has_call &&
                step_is_const && step_c == 1 && body_len <= 36 &&
                (bound_is_const || bound_is_var)) {
                uint32_t in_s = body_pos, in_e = body_end;
                if (in_e >= in_s + 2 &&
                    g_cf.tokens[in_s].kind == TOK_LBRACE &&
                    g_cf.tokens[in_e - 1].kind == TOK_RBRACE) {
                    in_s++;
                    in_e--;
                }
                if (try_synth_simd_minmax_for(in_s, in_e, body_pos, iv_name, iv_loc,
                                              bound_is_const, bound_c, bound_loc)) {
                    cf_token_pos = body_end;
                    s_local_count = prev_locals;
                    return;
                }
            }

            /* Case C: Tight branch-free strided inner loops —
             *   C1. 32-byte/iter 64-bit word-wide byte fill (for ptr[i] = val on uint8_t/char*)
             *   C2. 32-byte/iter SWAR 64-bit uint8_t sum reduction (for acc += ptr[i])
             *   C3s. 4x parallel-stride pointer store (for ptr[m] = val with variable step)
             *   C3. General 4x parallel-offset unroll + 1x remainder (SAXPY, dot, arrays, etc.) */
            if (iv_ok && !has_branch && !has_ctrl && !has_call && !has_decl &&
                body_len <= 32 && (bound_is_const || bound_is_var) &&
                (step_is_const || step_is_var) &&
                (!step_is_const || step_c <= 1024)) {

                /* Unwrap optional single-statement { ... } for idiom detection */
                uint32_t in_s = body_pos, in_e = body_end;
                if (in_e >= in_s + 2 &&
                    g_cf.tokens[in_s].kind == TOK_LBRACE &&
                    g_cf.tokens[in_e - 1].kind == TOK_RBRACE) {
                    in_s++;
                    in_e--;
                }
                uint32_t in_len = (in_e > in_s) ? (in_e - in_s) : 0;

                /* General 128-bit SIMD Auto-Vectorizer (V1..V5: fill, copy, bitwise/arith, SAXPY, sum/dot) */
                if (step_is_const && step_c == 1 &&
                    try_synth_simd_for(in_s, in_e, body_pos, iv_name, iv_loc,
                                       bound_is_const, bound_c, bound_loc)) {
                    cf_token_pos = body_end;
                    s_local_count = prev_locals;
                    return;
                }

                /* Detect C1 / C3s: ptr[iv] = val; on uint8_t* / char* (non-Verilog) */
                if (!(g_cf.cli_flags & CLI_VERILOG) &&
                    s_cur_core->num_locals + 8 < MAX_LOCALS &&
                    (in_len == 6 || in_len == 7) &&
                    g_cf.tokens[in_s].kind == TOK_IDENT &&
                    g_cf.tokens[in_s + 1].kind == TOK_LBRACK &&
                    tok_is_ident_eq(&g_cf.tokens[in_s + 2], iv_name) &&
                    g_cf.tokens[in_s + 3].kind == TOK_RBRACK &&
                    g_cf.tokens[in_s + 4].kind == TOK_ASSIGN &&
                    g_cf.tokens[in_e - 1].kind == TOK_SEMI) {
                    CfStr p_name = tok_name(&g_cf.tokens[in_s]);
                    int p_idx = cf_synth_find_local(p_name);
                    LocalVar *ptr_loc = (p_idx >= 0) ? &s_locals[p_idx] : NULL;
                    bool val_is_c = false, val_is_v = false;
                    int64_t val_c = 0;
                    LocalVar *val_loc = NULL;
                    if (in_len == 6 && g_cf.tokens[in_s + 5].kind == TOK_INT) {
                        val_is_c = true;
                        val_c = g_cf.tokens[in_s + 5].val;
                    } else if (in_len == 7 && g_cf.tokens[in_s + 5].kind == TOK_MINUS &&
                               g_cf.tokens[in_s + 6].kind == TOK_INT) {
                        val_is_c = true;
                        val_c = -g_cf.tokens[in_s + 6].val;
                    } else if (in_len == 6 && g_cf.tokens[in_s + 5].kind == TOK_IDENT) {
                        CfStr v_name = tok_name(&g_cf.tokens[in_s + 5]);
                        int v_idx = cf_synth_find_local(v_name);
                        val_loc = (v_idx >= 0) ? &s_locals[v_idx] : NULL;
                        if (is_unroll_int_var(val_loc) && val_loc != iv_loc) val_is_v = true;
                    }
                    bool ptr_byte = ptr_loc && !ptr_loc->on_stack &&
                                    ptr_loc->type.ptr_depth == 1 && !ptr_loc->type.is_array &&
                                    !ptr_loc->type.volatile_quals &&
                                    (ptr_loc->type.base == TY_U8 || ptr_loc->type.base == TY_I8) &&
                                    ptr_loc != iv_loc && ptr_loc != bound_loc && ptr_loc != step_loc;

                    /* C1: 32-byte/iter 64-bit word-wide byte fill (step == 1) */
                    if (ptr_byte && (val_is_c || val_is_v) && step_is_const && step_c == 1) {
                        int cur_slot = alloc_temp_int_slot();
                        int end_slot = alloc_temp_int_slot();
                        int w64_slot = alloc_temp_int_slot();
                        uint32_t lbl_w32       = alloc_label();
                        uint32_t lbl_rem_check = alloc_label();
                        uint32_t lbl_rem       = alloc_label();
                        uint32_t lbl_end       = alloc_label();

                        uint16_t bw0   = bound_is_const ? emit_const_int(bound_c) : read_flop(bound_loc->slot);
                        uint16_t k31   = emit_const_int(31);
                        uint16_t lim32 = emit_node(OP_SUB, FLAG_PURE, 0, bw0, k31, WIRE_NONE, 0);
                        uint16_t iv0   = read_flop(iv_loc->slot);
                        uint16_t c0    = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, iv0, lim32, WIRE_NONE, 0);
                        flush_dirty_flops();
                        emit_node(OP_BRZ, 0, 0, c0, WIRE_NONE, WIRE_NONE, (int32_t)lbl_rem_check);

                        /* Broadcast byte to 64-bit word, compute cur = ptr + iv, end = ptr + lim32 */
                        uint16_t w64_w;
                        if (val_is_c) {
                            uint64_t b = (uint64_t)((uint8_t)val_c);
                            w64_w = emit_const_int((int64_t)(b * 0x0101010101010101ULL));
                        } else {
                            uint16_t vw   = read_flop(val_loc->slot);
                            uint16_t b8   = emit_node(OP_UXTB, FLAG_PURE | FLAG_NONNEG, 0, vw, WIRE_NONE, WIRE_NONE, 0);
                            uint16_t m01  = emit_const_int((int64_t)0x0101010101010101ULL);
                            w64_w = emit_node(OP_MUL, FLAG_PURE, 0, b8, m01, WIRE_NONE, 0);
                        }
                        uint16_t pw0   = read_flop(ptr_loc->slot);
                        uint16_t cur0  = emit_node(OP_ADD, FLAG_PURE, 0, pw0, iv0, WIRE_NONE, 0);
                        uint16_t end0  = emit_node(OP_ADD, FLAG_PURE, 0, pw0, lim32, WIRE_NONE, 0);
                        emit_node(OP_FFLOP_WR, 0, 0, w64_w, WIRE_NONE, WIRE_NONE, w64_slot);
                        emit_node(OP_FFLOP_WR, 0, 0, cur0,  WIRE_NONE, WIRE_NONE, cur_slot);
                        emit_node(OP_FFLOP_WR, 0, 0, end0,  WIRE_NONE, WIRE_NONE, end_slot);
                        flush_and_invalidate_flops();

                        emit_label(lbl_w32);
                        {
                            uint16_t cp  = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, cur_slot);
                            uint16_t wv  = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, w64_slot);
                            emit_node(OP_MEM_ST, 0, MEM_AUX(MEM_I64, 0), cp, WIRE_NONE, wv, 0);
                            emit_node(OP_MEM_ST, 0, MEM_AUX(MEM_I64, 0), cp, WIRE_NONE, wv, 8);
                            emit_node(OP_MEM_ST, 0, MEM_AUX(MEM_I64, 0), cp, WIRE_NONE, wv, 16);
                            emit_node(OP_MEM_ST, 0, MEM_AUX(MEM_I64, 0), cp, WIRE_NONE, wv, 24);
                            uint16_t k32 = emit_const_int(32);
                            uint16_t np  = emit_node(OP_ADD, FLAG_PURE, 0, cp, k32, WIRE_NONE, 0);
                            uint16_t ep  = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, end_slot);
                            emit_node(OP_FFLOP_WR, 0, 0, np, WIRE_NONE, WIRE_NONE, cur_slot);
                            uint16_t cmp = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, np, ep, WIRE_NONE, 0);
                            emit_node(OP_BRNZ, 0, 0, cmp, WIRE_NONE, WIRE_NONE, (int32_t)lbl_w32);
                        }
                        flush_and_invalidate_flops();
                        /* Restore iv = cur - ptr */
                        {
                            uint16_t cp  = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, cur_slot);
                            uint16_t pw  = read_flop(ptr_loc->slot);
                            uint16_t niv = emit_node(OP_SUB, FLAG_PURE, 0, cp, pw, WIRE_NONE, 0);
                            write_flop(iv_loc->slot, niv);
                            flush_dirty_flops();
                        }
                        flush_and_invalidate_flops();

                        /* 1-byte remainder loop */
                        emit_label(lbl_rem_check);
                        {
                            uint16_t iv_r = read_flop(iv_loc->slot);
                            uint16_t bw_r = bound_is_const ? emit_const_int(bound_c) : read_flop(bound_loc->slot);
                            uint16_t cr   = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, iv_r, bw_r, WIRE_NONE, 0);
                            flush_dirty_flops();
                            emit_node(OP_BRZ, 0, 0, cr, WIRE_NONE, WIRE_NONE, (int32_t)lbl_end);
                        }
                        flush_and_invalidate_flops();
                        emit_label(lbl_rem);
                        cf_token_pos = body_pos;
                        synth_stmt();
                        {
                            uint16_t cur  = read_flop(iv_loc->slot);
                            uint16_t k1   = emit_const_int(1);
                            uint16_t nxt  = emit_node(OP_ADD, FLAG_PURE, 0, cur, k1, WIRE_NONE, 0);
                            write_flop(iv_loc->slot, nxt);
                            uint16_t bw_r = bound_is_const ? emit_const_int(bound_c) : read_flop(bound_loc->slot);
                            uint16_t cr2  = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, nxt, bw_r, WIRE_NONE, 0);
                            flush_dirty_flops();
                            emit_node(OP_BRNZ, 0, 0, cr2, WIRE_NONE, WIRE_NONE, (int32_t)lbl_rem);
                            flush_and_invalidate_flops();
                        }
                        emit_label(lbl_end);

                        cf_token_pos = body_end;
                        s_local_count = prev_locals;
                        return;
                    }

                    /* C3s: 4x parallel-stride pointer store (strb [cur], [cur+s], [cur+2s], [cur+3s]; cur += 4s) */
                    if (ptr_byte && (val_is_c || val_is_v) && step_is_var) {
                        int cur_slot = alloc_temp_int_slot();
                        int end_slot = alloc_temp_int_slot();
                        int s2_slot  = alloc_temp_int_slot();
                        int s3_slot  = alloc_temp_int_slot();
                        int s4_slot  = alloc_temp_int_slot();
                        uint32_t lbl_u4        = alloc_label();
                        uint32_t lbl_rem_check = alloc_label();
                        uint32_t lbl_rem       = alloc_label();
                        uint32_t lbl_end       = alloc_label();

                        uint16_t sw0 = read_flop(step_loc->slot);
                        uint16_t z0  = emit_const_int(0);
                        uint16_t pos_cmp = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_GT, sw0, z0, WIRE_NONE, 0);
                        flush_dirty_flops();
                        emit_node(OP_BRZ, 0, 0, pos_cmp, WIRE_NONE, WIRE_NONE, (int32_t)lbl_rem_check);

                        uint16_t sw1 = read_flop(step_loc->slot);
                        uint16_t s2w = emit_node(OP_ADD, FLAG_PURE, 0, sw1, sw1, WIRE_NONE, 0);
                        uint16_t s3w = emit_node(OP_ADD, FLAG_PURE, 0, s2w, sw1, WIRE_NONE, 0);
                        uint16_t s4w = emit_node(OP_ADD, FLAG_PURE, 0, s2w, s2w, WIRE_NONE, 0);
                        uint16_t bw0 = bound_is_const ? emit_const_int(bound_c) : read_flop(bound_loc->slot);
                        uint16_t lim4 = emit_node(OP_SUB, FLAG_PURE, 0, bw0, s3w, WIRE_NONE, 0);
                        uint16_t iv0 = read_flop(iv_loc->slot);
                        uint16_t c0  = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, iv0, lim4, WIRE_NONE, 0);
                        flush_dirty_flops();
                        emit_node(OP_BRZ, 0, 0, c0, WIRE_NONE, WIRE_NONE, (int32_t)lbl_rem_check);

                        uint16_t pw0  = read_flop(ptr_loc->slot);
                        uint16_t cur0 = emit_node(OP_ADD, FLAG_PURE, 0, pw0, iv0, WIRE_NONE, 0);
                        uint16_t end0 = emit_node(OP_ADD, FLAG_PURE, 0, pw0, lim4, WIRE_NONE, 0);
                        emit_node(OP_FFLOP_WR, 0, 0, cur0, WIRE_NONE, WIRE_NONE, cur_slot);
                        emit_node(OP_FFLOP_WR, 0, 0, end0, WIRE_NONE, WIRE_NONE, end_slot);
                        emit_node(OP_FFLOP_WR, 0, 0, s2w,  WIRE_NONE, WIRE_NONE, s2_slot);
                        emit_node(OP_FFLOP_WR, 0, 0, s3w,  WIRE_NONE, WIRE_NONE, s3_slot);
                        emit_node(OP_FFLOP_WR, 0, 0, s4w,  WIRE_NONE, WIRE_NONE, s4_slot);
                        flush_and_invalidate_flops();

                        emit_label(lbl_u4);
                        {
                            uint16_t cp = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, cur_slot);
                            uint16_t s1 = read_flop(step_loc->slot);
                            uint16_t s2 = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, s2_slot);
                            uint16_t s3 = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, s3_slot);
                            uint16_t s4 = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, s4_slot);
                            uint16_t v0 = val_is_c ? emit_const_int(val_c) : read_flop(val_loc->slot);
                            uint16_t v1 = val_is_c ? emit_const_int(val_c) : v0;
                            uint16_t v2 = val_is_c ? emit_const_int(val_c) : v0;
                            uint16_t v3 = val_is_c ? emit_const_int(val_c) : v0;
                            emit_node(OP_MEM_ST, 0, MEM_AUX(MEM_U8, 0), cp, WIRE_NONE, v0, 0);
                            emit_node(OP_MEM_ST, 0, MEM_AUX(MEM_U8, 0), cp, s1,        v1, 0);
                            emit_node(OP_MEM_ST, 0, MEM_AUX(MEM_U8, 0), cp, s2,        v2, 0);
                            emit_node(OP_MEM_ST, 0, MEM_AUX(MEM_U8, 0), cp, s3,        v3, 0);
                            uint16_t np  = emit_node(OP_ADD, FLAG_PURE, 0, cp, s4, WIRE_NONE, 0);
                            uint16_t ep  = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, end_slot);
                            emit_node(OP_FFLOP_WR, 0, 0, np, WIRE_NONE, WIRE_NONE, cur_slot);
                            uint16_t cmp = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, np, ep, WIRE_NONE, 0);
                            emit_node(OP_BRNZ, 0, 0, cmp, WIRE_NONE, WIRE_NONE, (int32_t)lbl_u4);
                        }
                        flush_and_invalidate_flops();
                        {
                            uint16_t cp  = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, cur_slot);
                            uint16_t pw  = read_flop(ptr_loc->slot);
                            uint16_t niv = emit_node(OP_SUB, FLAG_PURE, 0, cp, pw, WIRE_NONE, 0);
                            write_flop(iv_loc->slot, niv);
                            flush_dirty_flops();
                        }
                        flush_and_invalidate_flops();

                        /* 1x remainder loop */
                        emit_label(lbl_rem_check);
                        {
                            uint16_t iv_r = read_flop(iv_loc->slot);
                            uint16_t bw_r = bound_is_const ? emit_const_int(bound_c) : read_flop(bound_loc->slot);
                            uint16_t cr   = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, iv_r, bw_r, WIRE_NONE, 0);
                            flush_dirty_flops();
                            emit_node(OP_BRZ, 0, 0, cr, WIRE_NONE, WIRE_NONE, (int32_t)lbl_end);
                        }
                        flush_and_invalidate_flops();
                        emit_label(lbl_rem);
                        cf_token_pos = body_pos;
                        synth_stmt();
                        {
                            uint16_t cur  = read_flop(iv_loc->slot);
                            uint16_t sw   = read_flop(step_loc->slot);
                            uint16_t nxt  = emit_node(OP_ADD, FLAG_PURE, 0, cur, sw, WIRE_NONE, 0);
                            write_flop(iv_loc->slot, nxt);
                            uint16_t bw_r = bound_is_const ? emit_const_int(bound_c) : read_flop(bound_loc->slot);
                            uint16_t cr2  = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, nxt, bw_r, WIRE_NONE, 0);
                            flush_dirty_flops();
                            emit_node(OP_BRNZ, 0, 0, cr2, WIRE_NONE, WIRE_NONE, (int32_t)lbl_rem);
                            flush_and_invalidate_flops();
                        }
                        emit_label(lbl_end);

                        cf_token_pos = body_end;
                        s_local_count = prev_locals;
                        return;
                    }
                }

                /* Detect C2: 32-byte/iter SWAR 64-bit uint8_t sum reduction: acc += ptr[iv]; */
                if (!(g_cf.cli_flags & CLI_VERILOG) &&
                    step_is_const && step_c == 1 &&
                    s_cur_core->num_locals + 6 < MAX_LOCALS &&
                    in_len == 7 &&
                    g_cf.tokens[in_s].kind == TOK_IDENT &&
                    g_cf.tokens[in_s + 1].kind == TOK_PLUSEQ &&
                    g_cf.tokens[in_s + 2].kind == TOK_IDENT &&
                    g_cf.tokens[in_s + 3].kind == TOK_LBRACK &&
                    tok_is_ident_eq(&g_cf.tokens[in_s + 4], iv_name) &&
                    g_cf.tokens[in_s + 5].kind == TOK_RBRACK &&
                    g_cf.tokens[in_s + 6].kind == TOK_SEMI) {
                    CfStr a_name = tok_name(&g_cf.tokens[in_s]);
                    CfStr p_name = tok_name(&g_cf.tokens[in_s + 2]);
                    int a_idx = cf_synth_find_local(a_name);
                    int p_idx = cf_synth_find_local(p_name);
                    LocalVar *acc_loc = (a_idx >= 0) ? &s_locals[a_idx] : NULL;
                    LocalVar *ptr_loc = (p_idx >= 0) ? &s_locals[p_idx] : NULL;
                    bool acc_ok = acc_loc && !acc_loc->on_stack &&
                                  acc_loc->type.ptr_depth == 0 && !acc_loc->type.is_array &&
                                  (acc_loc->type.base == TY_I64 || acc_loc->type.base == TY_U64 ||
                                   acc_loc->type.base == TY_I32) &&
                                  acc_loc != iv_loc && acc_loc != bound_loc;
                    bool ptr_u8 = ptr_loc && !ptr_loc->on_stack &&
                                  ptr_loc->type.ptr_depth == 1 && !ptr_loc->type.is_array &&
                                  !ptr_loc->type.volatile_quals &&
                                  ptr_loc->type.base == TY_U8 &&
                                  ptr_loc != iv_loc && ptr_loc != bound_loc;
                    if (acc_ok && ptr_u8) {
                        int cur_slot  = alloc_temp_int_slot();
                        int end_slot  = alloc_temp_int_slot();
                        int mask_slot = alloc_temp_int_slot();
                        int mul1_slot = alloc_temp_int_slot();
                        uint32_t lbl_s32       = alloc_label();
                        uint32_t lbl_rem_check = alloc_label();
                        uint32_t lbl_rem       = alloc_label();
                        uint32_t lbl_end       = alloc_label();

                        uint16_t bw0   = bound_is_const ? emit_const_int(bound_c) : read_flop(bound_loc->slot);
                        uint16_t k31   = emit_const_int(31);
                        uint16_t lim32 = emit_node(OP_SUB, FLAG_PURE, 0, bw0, k31, WIRE_NONE, 0);
                        uint16_t iv0   = read_flop(iv_loc->slot);
                        uint16_t c0    = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, iv0, lim32, WIRE_NONE, 0);
                        flush_dirty_flops();
                        emit_node(OP_BRZ, 0, 0, c0, WIRE_NONE, WIRE_NONE, (int32_t)lbl_rem_check);

                        uint16_t pw0   = read_flop(ptr_loc->slot);
                        uint16_t cur0  = emit_node(OP_ADD, FLAG_PURE, 0, pw0, iv0, WIRE_NONE, 0);
                        uint16_t end0  = emit_node(OP_ADD, FLAG_PURE, 0, pw0, lim32, WIRE_NONE, 0);
                        uint16_t m00ff = emit_const_int((int64_t)0x00FF00FF00FF00FFULL);
                        uint16_t m0001 = emit_const_int((int64_t)0x0001000100010001ULL);
                        emit_node(OP_FFLOP_WR, 0, 0, cur0,  WIRE_NONE, WIRE_NONE, cur_slot);
                        emit_node(OP_FFLOP_WR, 0, 0, end0,  WIRE_NONE, WIRE_NONE, end_slot);
                        emit_node(OP_FFLOP_WR, 0, 0, m00ff, WIRE_NONE, WIRE_NONE, mask_slot);
                        emit_node(OP_FFLOP_WR, 0, 0, m0001, WIRE_NONE, WIRE_NONE, mul1_slot);
                        flush_and_invalidate_flops();

                        emit_label(lbl_s32);
                        {
                            uint16_t cp   = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, cur_slot);
                            uint16_t msk  = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, mask_slot);
                            uint16_t sum  = WIRE_NONE;
                            for (int b = 0; b < 4; b++) {
                                uint16_t w  = emit_node(OP_MEM_LD, FLAG_PURE, MEM_AUX(MEM_I64, 0),
                                                        cp, WIRE_NONE, WIRE_NONE, b * 8);
                                uint16_t lo = emit_node(OP_AND, FLAG_PURE, 0, w, msk, WIRE_NONE, 0);
                                uint16_t hi = emit_node(OP_LSR_IMM, FLAG_PURE, 8, w, WIRE_NONE, WIRE_NONE, 0);
                                hi          = emit_node(OP_AND, FLAG_PURE, 0, hi, msk, WIRE_NONE, 0);
                                uint16_t pr = emit_node(OP_ADD, FLAG_PURE, 0, lo, hi, WIRE_NONE, 0);
                                sum = (sum == WIRE_NONE) ? pr : emit_node(OP_ADD, FLAG_PURE, 0, sum, pr, WIRE_NONE, 0);
                            }
                            /* Exact horizontal sum of 4x16-bit lanes (max 32*255 = 8160 < 65535) */
                            uint16_t mul1 = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, mul1_slot);
                            uint16_t prod = emit_node(OP_MUL, FLAG_PURE, 0, sum, mul1, WIRE_NONE, 0);
                            uint16_t hsum = emit_node(OP_LSR_IMM, FLAG_PURE | FLAG_NONNEG, 48, prod, WIRE_NONE, WIRE_NONE, 0);
                            uint16_t acc0 = read_flop(acc_loc->slot);
                            uint16_t acc1 = emit_node(OP_ADD, FLAG_PURE, 0, acc0, hsum, WIRE_NONE, 0);
                            write_flop(acc_loc->slot, acc1);
                            uint16_t k32  = emit_const_int(32);
                            uint16_t np   = emit_node(OP_ADD, FLAG_PURE, 0, cp, k32, WIRE_NONE, 0);
                            uint16_t ep   = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, end_slot);
                            emit_node(OP_FFLOP_WR, 0, 0, np, WIRE_NONE, WIRE_NONE, cur_slot);
                            uint16_t cmp  = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, np, ep, WIRE_NONE, 0);
                            flush_dirty_flops();
                            emit_node(OP_BRNZ, 0, 0, cmp, WIRE_NONE, WIRE_NONE, (int32_t)lbl_s32);
                        }
                        flush_and_invalidate_flops();
                        {
                            uint16_t cp  = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, cur_slot);
                            uint16_t pw  = read_flop(ptr_loc->slot);
                            uint16_t niv = emit_node(OP_SUB, FLAG_PURE, 0, cp, pw, WIRE_NONE, 0);
                            write_flop(iv_loc->slot, niv);
                            flush_dirty_flops();
                        }
                        flush_and_invalidate_flops();

                        /* 1-byte remainder loop */
                        emit_label(lbl_rem_check);
                        {
                            uint16_t iv_r = read_flop(iv_loc->slot);
                            uint16_t bw_r = bound_is_const ? emit_const_int(bound_c) : read_flop(bound_loc->slot);
                            uint16_t cr   = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, iv_r, bw_r, WIRE_NONE, 0);
                            flush_dirty_flops();
                            emit_node(OP_BRZ, 0, 0, cr, WIRE_NONE, WIRE_NONE, (int32_t)lbl_end);
                        }
                        flush_and_invalidate_flops();
                        emit_label(lbl_rem);
                        cf_token_pos = body_pos;
                        synth_stmt();
                        {
                            uint16_t cur  = read_flop(iv_loc->slot);
                            uint16_t k1   = emit_const_int(1);
                            uint16_t nxt  = emit_node(OP_ADD, FLAG_PURE, 0, cur, k1, WIRE_NONE, 0);
                            write_flop(iv_loc->slot, nxt);
                            uint16_t bw_r = bound_is_const ? emit_const_int(bound_c) : read_flop(bound_loc->slot);
                            uint16_t cr2  = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, nxt, bw_r, WIRE_NONE, 0);
                            flush_dirty_flops();
                            emit_node(OP_BRNZ, 0, 0, cr2, WIRE_NONE, WIRE_NONE, (int32_t)lbl_rem);
                            flush_and_invalidate_flops();
                        }
                        emit_label(lbl_end);

                        cf_token_pos = body_end;
                        s_local_count = prev_locals;
                        return;
                    }
                }

                /* General C3: 4x parallel-offset unroll + 1x remainder (SAXPY, dot, general loops) */
                int lim4_slot = alloc_temp_int_slot();

                uint32_t lbl_u4        = alloc_label();
                uint32_t lbl_rem_check = alloc_label();
                uint32_t lbl_rem       = alloc_label();
                uint32_t lbl_end       = alloc_label();

                /* Compute lim4 = bound - 3 * step (in 64-bit reg, overflow-free for 32-bit int) */
                uint16_t bw0 = bound_is_const ? emit_const_int(bound_c) : read_flop(bound_loc->slot);
                uint16_t lim4_w;
                if (step_is_const) {
                    uint16_t s3 = emit_const_int(3 * step_c);
                    lim4_w = emit_node(OP_SUB, FLAG_PURE, 0, bw0, s3, WIRE_NONE, 0);
                } else {
                    uint16_t sw0 = read_flop(step_loc->slot);
                    uint16_t z0  = emit_const_int(0);
                    uint16_t pos_cmp = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_GT, sw0, z0, WIRE_NONE, 0);
                    flush_dirty_flops();
                    emit_node(OP_BRZ, 0, 0, pos_cmp, WIRE_NONE, WIRE_NONE, (int32_t)lbl_rem_check);
                    uint16_t sw1 = read_flop(step_loc->slot);
                    uint16_t k3  = emit_const_int(3);
                    uint16_t s3  = emit_node(OP_MUL, FLAG_PURE, 0, sw1, k3, WIRE_NONE, 0);
                    uint16_t bw1 = bound_is_const ? emit_const_int(bound_c) : read_flop(bound_loc->slot);
                    lim4_w = emit_node(OP_SUB, FLAG_PURE, 0, bw1, s3, WIRE_NONE, 0);
                }
                emit_node(OP_FFLOP_WR, 0, 0, lim4_w, WIRE_NONE, WIRE_NONE, lim4_slot);

                /* Entry check for 4x unrolled loop: if (iv < lim4) */
                {
                    uint16_t iv0 = read_flop(iv_loc->slot);
                    uint16_t c0  = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, iv0, lim4_w, WIRE_NONE, 0);
                    flush_dirty_flops();
                    emit_node(OP_BRZ, 0, 0, c0, WIRE_NONE, WIRE_NONE, (int32_t)lbl_rem_check);
                }
                flush_and_invalidate_flops();
                emit_label(lbl_u4);

                if (step_is_const) {
                    /* Parallel constant offsets iv0 + k*step_c -> 1-cycle loop-carried latency on iv! */
                    uint16_t iv_base = read_flop(iv_loc->slot);
                    for (int u = 0; u < 4; u++) {
                        if (u > 0) {
                            uint16_t ku = emit_const_int((int64_t)u * step_c);
                            uint16_t wu = emit_node(OP_ADD, FLAG_PURE, 0, iv_base, ku, WIRE_NONE, 0);
                            write_flop(iv_loc->slot, wu);
                        }
                        cf_token_pos = body_pos;
                        synth_stmt();
                    }
                    uint16_t k4  = emit_const_int(4 * step_c);
                    uint16_t nxt = emit_node(OP_ADD, FLAG_PURE, 0, iv_base, k4, WIRE_NONE, 0);
                    write_flop(iv_loc->slot, nxt);
                } else {
                    for (int u = 0; u < 4; u++) {
                        cf_token_pos = body_pos;
                        synth_stmt();
                        uint16_t cur = read_flop(iv_loc->slot);
                        uint16_t sw  = read_flop(step_loc->slot);
                        uint16_t nxt = emit_node(OP_ADD, FLAG_PURE, 0, cur, sw, WIRE_NONE, 0);
                        write_flop(iv_loc->slot, nxt);
                    }
                }
                {
                    uint16_t iv_u = read_flop(iv_loc->slot);
                    uint16_t l4   = emit_node(OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, lim4_slot);
                    uint16_t cu   = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, iv_u, l4, WIRE_NONE, 0);
                    flush_dirty_flops();
                    emit_node(OP_BRNZ, 0, 0, cu, WIRE_NONE, WIRE_NONE, (int32_t)lbl_u4);
                    flush_and_invalidate_flops();
                }

                /* 1x Remainder loop: while (iv < bound) */
                emit_label(lbl_rem_check);
                {
                    uint16_t iv_r = read_flop(iv_loc->slot);
                    uint16_t bw_r = bound_is_const ? emit_const_int(bound_c) : read_flop(bound_loc->slot);
                    uint16_t cr   = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, iv_r, bw_r, WIRE_NONE, 0);
                    flush_dirty_flops();
                    emit_node(OP_BRZ, 0, 0, cr, WIRE_NONE, WIRE_NONE, (int32_t)lbl_end);
                }
                flush_and_invalidate_flops();
                emit_label(lbl_rem);
                cf_token_pos = body_pos;
                synth_stmt();
                {
                    uint16_t cur = read_flop(iv_loc->slot);
                    uint16_t sw  = step_is_const ? emit_const_int(step_c) : read_flop(step_loc->slot);
                    uint16_t nxt = emit_node(OP_ADD, FLAG_PURE, 0, cur, sw, WIRE_NONE, 0);
                    write_flop(iv_loc->slot, nxt);
                    uint16_t bw_r = bound_is_const ? emit_const_int(bound_c) : read_flop(bound_loc->slot);
                    uint16_t cr2  = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, nxt, bw_r, WIRE_NONE, 0);
                    flush_dirty_flops();
                    emit_node(OP_BRNZ, 0, 0, cr2, WIRE_NONE, WIRE_NONE, (int32_t)lbl_rem);
                    flush_and_invalidate_flops();
                }
                emit_label(lbl_end);

                cf_token_pos = body_end;
                s_local_count = prev_locals;
                return;
            }
        }

        uint32_t lbl_top  = alloc_label();
        uint32_t lbl_step = alloc_label();
        uint32_t lbl_end  = alloc_label();

        uint16_t hls_unroll_uf = 0;
        if ((g_cf.cli_flags & CLI_VERILOG) &&
            cf_hls_pragma_take(cur_line(), CF_HLS_PRAGMA_UNROLL, &hls_unroll_uf) &&
            hls_unroll_uf > 1) {
            par_unroll_lanes = (int)hls_unroll_uf;
        }

        /* RTL / explicit spatial unroll: N datapath lanes in one FSM state. */
        if (par_eligible && (g_cf.par_threads > 1 || hls_unroll_uf > 1) && par_unroll_lanes > 0 &&
            !(g_cf.cli_flags & CLI_BARE_METAL) &&
            ((g_cf.cli_flags & CLI_VERILOG) || g_cf.par_unroll) &&
            try_synth_unroll_for(body_pos, body_end, par_iv_loc,
                                 par_bound_const, par_bound_c, par_bound_loc,
                                 par_step_c, par_unroll_lanes)) {
            s_local_count = prev_locals;
            return;
        }

        /* Automatic thread parallelization (--parallel): split this loop across
         * cores when the body provably writes nothing shared. Must stay after the
         * SIMD/unroll specialisations so those keep priority, and must consume the
         * loop's tokens when it succeeds. Any core is eligible: the context block
         * lives in the caller's frame, so regions are re-entrant, and a region
         * entered from inside another one degrades to serial (runtime depth guard). */
        if (g_cf.par_threads > 0 && par_eligible &&
            !(g_cf.cli_flags & CLI_VERILOG) &&
            /* Threads need a host runtime. RV64 bare metal has an SMP dispatcher
             * (src/bm_rv64.c) but the region path is not enabled yet: it
             * livelocks, with no trap logged. Gate it off rather than ship it. */
            !(g_cf.cli_flags & CLI_BARE_METAL) && g_cf.target_arch == HOST_ARCH &&
            try_synth_parallel_for(body_pos, body_end, par_iv_name, par_iv_loc,
                                   par_bound_const, par_bound_c, par_bound_loc,
                                   par_init_c, par_step_c)) {
            cf_token_pos = body_end;
            s_local_count = prev_locals;
            return;
        }

        /* Entry guard */
        bool has_cond = (peek_kind() != TOK_SEMI);
        bool sc_cond  = has_cond && expr_has_short_circuit(cond_pos, TOK_SEMI);
        if (has_cond) {
            if (sc_cond) {
                synth_branch_false_or(lbl_end);
            } else {
                ExprVal cond = synth_expr();
                uint16_t cw = to_bool_wire(cond);
                flush_dirty_flops();
                emit_node(OP_BRZ, 0, 0, cw, WIRE_NONE, WIRE_NONE, (int32_t)lbl_end);
            }
        }
        expect_tok(TOK_SEMI, "';' in for cond");
        flush_and_invalidate_flops();
        emit_label(lbl_top);

        /* Record step tokens, skip to ')' so body synthesizes before step */
        step_pos = cf_token_pos;
        bool has_step = (peek_kind() != TOK_RPAREN);
        if (has_step) {
            int depth = 0;
            while (peek_kind() != TOK_EOF) {
                if (peek_kind() == TOK_LPAREN) depth++;
                else if (peek_kind() == TOK_RPAREN) {
                    if (depth == 0) break;
                    depth--;
                }
                cf_token_pos++;
            }
        }
        expect_tok(TOK_RPAREN, "')' in for");

        s_break_lbl[s_loop_sp]      = lbl_end;
        s_cont_lbl[s_loop_sp]       = lbl_step;
        s_loop_is_switch[s_loop_sp] = 0;
        s_loop_sp++;
        synth_stmt();
        s_loop_sp--;

        flush_dirty_flops();
        emit_label(lbl_step);
        flush_and_invalidate_flops();
        uint32_t after_body = cf_token_pos;
        if (has_step) {
            cf_token_pos = step_pos;
            synth_expr();
        }
        if (has_cond) {
            cf_token_pos = cond_pos;
            if (sc_cond) {
                synth_branch_true_or(lbl_top);
            } else {
                ExprVal cond2 = synth_expr();
                uint16_t cw2 = to_bool_wire(cond2);
                flush_dirty_flops();
                emit_node(OP_BRNZ, 0, 0, cw2, WIRE_NONE, WIRE_NONE, (int32_t)lbl_top);
                flush_and_invalidate_flops();
            }
        } else {
            flush_and_invalidate_flops();
            emit_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)lbl_top);
        }
        cf_token_pos = after_body;
        emit_label(lbl_end);

        s_local_count = prev_locals;
        return;
    }

    if (k == TOK_KW_SWITCH) {
        cf_token_pos++;
        expect_tok(TOK_LPAREN, "'(' after switch");
        ExprVal test = synth_expr();
        expect_tok(TOK_RPAREN, "')'");
        uint32_t body = cf_token_pos;
        expect_tok(TOK_LBRACE, "'{' after switch");

        CType type = promote_vararg(test.type);
        uint16_t value = coerce_wire(test.wire, test.type, type);
        flush_and_invalidate_flops();
        uint32_t end_label = alloc_label(), default_label = end_label;
        uint32_t first = s_switch_label_count;
        bool is_unsigned = ty_is_unsigned(type);

        /* Case labels belong to this switch even inside blocks or if arms.
         * Skip the bodies of nested switches. The pre-scan collects the case
         * intervals; dispatch IR is emitted after it, so the collector can
         * sort before deciding between the decision tree and the linear
         * compare chain. */
        uint32_t n_cases = 0;
        bool case_overflow = false;
        int depth = 1;
        for (uint32_t p = cf_token_pos; depth && g_cf.tokens[p].kind != TOK_EOF;) {
            uint16_t tk = g_cf.tokens[p].kind;
            if (tk == TOK_KW_SWITCH) {
                uint32_t close = paren_group_close(p + 1);
                if (!close || g_cf.tokens[close + 1].kind != TOK_LBRACE)
                    cf_die((int)g_cf.tokens[p].line, "expected compound body for nested switch");
                p = skip_for_body_stmt(close + 1);
                if (!p) cf_die((int)cur_line(), "unterminated nested switch");
            } else if (tk == TOK_KW_CASE || tk == TOK_KW_DEFAULT) {
                uint32_t label = alloc_label();
                cf_token_pos = p + 1;
                if (tk == TOK_KW_CASE) {
                    uint64_t lo = switch_case_key(cf_parse_const_expr(), type, is_unsigned);
                    uint64_t hi = lo;
                    if (peek_kind() == TOK_ELLIPSIS) {
                        cf_token_pos++;
                        hi = switch_case_key(cf_parse_const_expr(), type, is_unsigned);
                    }
                    if (n_cases < CF_SWITCH_MAX_TREE_CASES) {
                        uint32_t seq = n_cases;
                        s_switch_cases[seq] = (SwitchCase){lo, hi, seq, label};
                        n_cases = seq + 1;
                    } else {
                        case_overflow = true;
                    }
                } else {
                    if (default_label != end_label) cf_die((int)cur_line(), "duplicate default label");
                    default_label = label;
                }
                expect_tok(TOK_COLON, "':' after switch label");
                s_switch_labels[s_switch_label_count++] = (SwitchLabel){p, cf_token_pos, label};
                p = cf_token_pos;
            } else {
                if (tk == TOK_LBRACE) depth++;
                if (tk == TOK_RBRACE) depth--;
                p++;
            }
        }

        /* The decision tree needs pairwise-disjoint intervals: sorted, a
         * split on the first key of the right half must prove which half can
         * hold the value. Overlapping ranges (or duplicate constants with
         * distinct labels) fall back to the linear chain, which keeps the
         * first-match-in-source-order behaviour. Identical duplicate
         * singletons are dropped instead: the earliest label wins there too,
         * and dropping keeps common `case X: case X:` noise on the fast path. */
        bool use_tree = n_cases > 0 && !case_overflow;
        if (use_tree) {
            memcpy(s_switch_sorted, s_switch_cases, n_cases * sizeof(*s_switch_sorted));
            qsort(s_switch_sorted, n_cases, sizeof(*s_switch_sorted), switch_case_cmp);
            uint32_t kept = 0;
            for (uint32_t i = 0; i < n_cases; i++) {
                if (kept && s_switch_sorted[kept - 1].lo == s_switch_sorted[i].lo &&
                    s_switch_sorted[kept - 1].hi == s_switch_sorted[i].hi)
                    continue;   /* identical duplicate: first label wins */
                if (kept && s_switch_sorted[kept - 1].hi >= s_switch_sorted[i].lo) {
                    use_tree = false;   /* overlapping intervals */
                    break;
                }
                s_switch_sorted[kept++] = s_switch_sorted[i];
            }
            /* Only adopt the compacted count when the whole array is usable;
             * on overlap the source-order fallback still needs every case. */
            if (use_tree) n_cases = kept;
        }

        if (use_tree) {
            bool emitted_tbl = false;
            if (g_cf.target_arch == ARCH_ARM64 && !(g_cf.cli_flags & CLI_VERILOG) &&
                !is_unsigned && n_cases >= 6 &&
                g_cf.switch_tbl_count < MAX_SWITCH_TABLES) {
                int64_t lo_v = switch_case_plain(s_switch_sorted[0].lo, is_unsigned);
                int64_t hi_v = switch_case_plain(s_switch_sorted[n_cases - 1].hi, is_unsigned);
                uint64_t span = (hi_v >= lo_v) ? ((uint64_t)(hi_v - lo_v) + 1ULL) : 0ULL;
                if (span >= 6ULL && span <= 256ULL &&
                    g_cf.switch_lbl_count + span <= MAX_SWITCH_ENTRIES) {
                    uint64_t covered = 0;
                    for (uint32_t ci = 0; ci < n_cases; ci++) {
                        int64_t clo = switch_case_plain(s_switch_sorted[ci].lo, is_unsigned);
                        int64_t chi = switch_case_plain(s_switch_sorted[ci].hi, is_unsigned);
                        covered += (uint64_t)(chi - clo) + 1ULL;
                    }
                    if (covered * 2ULL >= span) {
                        uint32_t tid = g_cf.switch_tbl_count++;
                        uint32_t off = g_cf.switch_lbl_count;
                        g_cf.switch_lbl_count += (uint32_t)span;
                        g_cf.switch_tables[tid].entry_offset = off;
                        g_cf.switch_tables[tid].count        = (uint32_t)span;
                        g_cf.switch_tables[tid].default_lbl  = default_label;
                        g_cf.switch_tables[tid].min_val      = lo_v;
                        for (uint32_t k2 = 0; k2 < (uint32_t)span; k2++) {
                            g_cf.switch_labels[off + k2] = default_label;
                        }
                        for (uint32_t ci = 0; ci < n_cases; ci++) {
                            int64_t clo = switch_case_plain(s_switch_sorted[ci].lo, is_unsigned);
                            int64_t chi = switch_case_plain(s_switch_sorted[ci].hi, is_unsigned);
                            for (int64_t v2 = clo; v2 <= chi; v2++) {
                                g_cf.switch_labels[off + (uint32_t)(v2 - lo_v)] = s_switch_sorted[ci].label;
                            }
                        }
                        flush_dirty_flops();
                        emit_node(OP_SWITCH_TBL, 0, 0, value, WIRE_NONE, WIRE_NONE, (int32_t)tid);
                        flush_and_invalidate_flops();
                        s_cur_core->no_inline = 1;
                        emitted_tbl = true;
                    }
                }
            }
            if (!emitted_tbl) {
                emit_switch_tree(0, n_cases - 1, value, type, is_unsigned, default_label);
            }
        } else if (case_overflow) {
            /* More cases than the tree table holds: rewind and emit the
             * linear chain from the tokens, exactly as before. Labels and
             * table entries from the first pass are discarded unused. */
            s_switch_label_count = first;
            default_label = end_label;
            cf_token_pos = body;
            for (uint32_t p = cf_token_pos, depth2 = 1;
                 depth2 && g_cf.tokens[p].kind != TOK_EOF;) {
                uint16_t tk = g_cf.tokens[p].kind;
                if (tk == TOK_KW_SWITCH) {
                    uint32_t close = paren_group_close(p + 1);
                    p = skip_for_body_stmt(close + 1);
                } else if (tk == TOK_KW_CASE || tk == TOK_KW_DEFAULT) {
                    uint32_t label = alloc_label();
                    cf_token_pos = p + 1;
                    if (tk == TOK_KW_CASE) {
                        uint16_t constant = emit_const_int(cf_parse_const_expr());
                        constant = coerce_wire(constant, word_int_type(false), type);
                        bool range = peek_kind() == TOK_ELLIPSIS;
                        uint8_t cc = range ? (is_unsigned ? CC_HS : CC_GE) : CC_EQ;
                        uint16_t cmp = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, cc,
                                                 value, constant, WIRE_NONE, 0);
                        if (range) {
                            cf_token_pos++;
                            uint16_t end = emit_const_int(cf_parse_const_expr());
                            end = coerce_wire(end, word_int_type(false), type);
                            uint8_t upper_cc = is_unsigned ? CC_LS : CC_LE;
                            uint16_t upper = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL,
                                                       upper_cc, value, end, WIRE_NONE, 0);
                            cmp = emit_node(OP_AND, FLAG_PURE | FLAG_BOOL, 0, cmp, upper, WIRE_NONE, 0);
                        }
                        emit_node(OP_BRNZ, 0, 0, cmp, WIRE_NONE, WIRE_NONE, (int32_t)label);
                    } else {
                        if (default_label != end_label) cf_die((int)cur_line(), "duplicate default label");
                        default_label = label;
                    }
                    expect_tok(TOK_COLON, "':' after switch label");
                    s_switch_labels[s_switch_label_count++] = (SwitchLabel){p, cf_token_pos, label};
                    p = cf_token_pos;
                } else {
                    if (tk == TOK_LBRACE) depth2++;
                    if (tk == TOK_RBRACE) depth2--;
                    p++;
                }
            }
            emit_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)default_label);
        } else {
            /* Overlapping intervals in source order: the linear chain is the
             * only form that keeps first-match semantics. */
            for (uint32_t i = 0; i < n_cases; i++) {
                const SwitchCase *c = &s_switch_cases[i];
                uint16_t lo = coerce_wire(emit_const_int(switch_case_plain(c->lo, is_unsigned)),
                                          make_type(TY_I64), type);
                bool range = c->lo != c->hi;
                uint8_t cc = range ? (is_unsigned ? CC_HS : CC_GE) : CC_EQ;
                uint16_t cmp = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL, cc, value, lo, WIRE_NONE, 0);
                if (range) {
                    uint16_t hi = coerce_wire(emit_const_int(switch_case_plain(c->hi, is_unsigned)),
                                              make_type(TY_I64), type);
                    uint16_t upper = emit_node(OP_CMP, FLAG_PURE | FLAG_BOOL,
                                               is_unsigned ? CC_LS : CC_LE, value, hi, WIRE_NONE, 0);
                    cmp = emit_node(OP_AND, FLAG_PURE | FLAG_BOOL, 0, cmp, upper, WIRE_NONE, 0);
                }
                emit_node(OP_BRNZ, 0, 0, cmp, WIRE_NONE, WIRE_NONE, (int32_t)c->label);
            }
            emit_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)default_label);
        }

        SwitchBody labels = {first, s_switch_label_count};
        SwitchBody *outer = s_switch_body;
        s_switch_body = &labels;
        s_break_lbl[s_loop_sp] = end_label;
        s_loop_is_switch[s_loop_sp++] = 1;
        cf_token_pos = body;
        synth_block(NULL);
        s_loop_sp--;
        s_switch_body = outer;
        s_switch_label_count = first;
        flush_and_invalidate_flops();
        emit_label(end_label);
        return;
    }

    if (k == TOK_KW_BREAK) {
        cf_token_pos++;
        expect_tok(TOK_SEMI, "';'");
        if (s_loop_sp <= 0) cf_die((int)cur_line(), "break outside loop/switch");
        flush_and_invalidate_flops();
        emit_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)s_break_lbl[s_loop_sp - 1]);
        return;
    }
    if (k == TOK_KW_CONTINUE) {
        cf_token_pos++;
        expect_tok(TOK_SEMI, "';'");
        int sp = s_loop_sp - 1;
        while (sp >= 0 && s_loop_is_switch[sp]) sp--;
        if (sp < 0) cf_die((int)cur_line(), "continue outside loop");
        flush_and_invalidate_flops();
        emit_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)s_cont_lbl[sp]);
        return;
    }

    /* Expression statement */
    ExprVal expression = synth_expr();
    expect_tok(TOK_SEMI, "';'");
    if (value) *value = expression;
}

