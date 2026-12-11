/* ============================================================================
 * Pass 4c: Global Data-Arena Addressing & Loop-Invariant OP_GLOB_ADDR Hoisting
 *   - x86-64: Hoists ONE data_arena base register per core and folds every
 *             global array/scalar offset directly into `[base + idx*sc + disp32]`,
 *             eliminating ALL 10-byte `movabs` & register spills in global loops!
 *   - ARM64:  Hoists the hottest loop-invariant OP_GLOB_ADDR(off) bases into
 *             spare callee-saved Flip-Flop registers, eliminating repeated
 *             3-instruction `movz+movk+movk` materializations inside loops!
 * ============================================================================ */
static CF_SCRATCH(uint8_t, s_glob_elig, MAX_NODES);
static CF_SCRATCH(uint8_t, s_glob_ldepth, MAX_NODES);
/* Range-add scratch for the loop-depth sweep (see pass_hoist_global_addrs). */
static CF_SCRATCH(int32_t, s_glob_diff, MAX_NODES + 1);

/* ============================================================================
 * Pass: General 4x Runtime Inner-Loop Unrolling (pass_loop_unroll)
 *
 * Targets small (<= 28 live nodes), single-BB, call-free bottom-tested counted
 * loops (`iv = iv + 1; if (iv != bound / iv < bound) goto L_body;`) after
 * if-conversion and LICM. Emits a 4x unrolled main loop guarded by
 * `(bound - iv) >= 4` followed by the original scalar cleanup loop.
 * ============================================================================ */
static bool pass_loop_unroll(IPCore *core) {
    if (g_cf.cli_flags & CLI_VERILOG) return false;
    if (g_cf_pgo_gen_path[0]) return false;
    uint32_t start = core->start_node;
    uint32_t end   = core->end_node;
    if (end <= start) return false;
    if (end - start + 256 >= INLINE_BUF_CAP) return false;

    for (uint32_t i = start; i < end; i++) {
        const Node *n = &g_cf.nodes[i];
        if (!(n->flags & FLAG_DEAD) && n->op == OP_LABEL) {
            s_opt_lbl_pos[n->imm]  = i;
            s_opt_lbl_uses[n->imm] = 0;
        }
    }
    for (uint32_t i = start; i < end; i++) {
        const Node *n = &g_cf.nodes[i];
        if (!(n->flags & FLAG_DEAD) && is_opt_branch(n->op)) {
            s_opt_lbl_uses[n->imm]++;
        }
    }

    uint32_t out_cnt = 0;
    bool did_any = false;

    for (uint32_t i = start; i < end; i++) {
        Node n = g_cf.nodes[i];
        if (n.flags & FLAG_DEAD) { s_caller_map[i] = WIRE_NONE; continue; }

        if (n.op == OP_LABEL && s_opt_lbl_uses[n.imm] == 1 && out_cnt + 180 < INLINE_BUF_CAP) {
            uint32_t hdr_lbl = (uint32_t)n.imm;
            uint32_t back = 0;
            uint32_t live_cnt = 0;
            bool ok = true;
            for (uint32_t k = i + 1; k < end; k++) {
                const Node *kn = &g_cf.nodes[k];
                if (kn->flags & FLAG_DEAD) continue;
                uint8_t kop = kn->op;
                if (kop == OP_BR_CMP && (uint32_t)kn->imm == hdr_lbl &&
                    (kn->aux == CC_NE || kn->aux == CC_LT)) {
                    back = k;
                    break;
                }
                if (kop == OP_LABEL) {
                    /* Allow 0-use dead labels (left over from if-convert / for-continue) */
                    if (s_opt_lbl_uses[kn->imm] != 0) { ok = false; break; }
                    continue;
                }
                if (is_opt_branch(kop) ||
                    kop == OP_CORE_CALL || kop == OP_CORE_TAIL ||
                    kop == OP_EXTERN_CALL || kop == OP_CALL_IND ||
                    kop == OP_RET || kop == OP_ARG ||
                    kop == OP_MEM_BLOCK || kop == OP_TLS_ADDR ||
                    cf_op_is_atomic(kop) || cf_op_is_inline_asm(kop)) {
                    ok = false;
                    break;
                }
                if (++live_cnt > 28) { ok = false; break; }
            }
            if (ok && back > i + 1 && live_cnt >= 4) {
                const Node *bn = &g_cf.nodes[back];
                uint16_t lhs = bn->in0, rhs = bn->in1;
                int iv_slot = -1, bnd_slot = -1;
                uint16_t iv_inc_w = lhs;
                if (lhs > i && lhs < back && rhs != WIRE_NONE && rhs < back) {
                    const Node *ln = &g_cf.nodes[lhs];
                    const Node *rn = &g_cf.nodes[rhs];
                    if (ln->op == OP_SXTW && ln->in0 > i && ln->in0 < back) {
                        iv_inc_w = ln->in0;
                        ln = &g_cf.nodes[iv_inc_w];
                    }
                    if (rn->op == OP_SXTW && rn->in0 != WIRE_NONE && rn->in0 < back) {
                        rn = &g_cf.nodes[rn->in0];
                    }
                    if (ln->op == OP_ADD_IMM && ln->imm == 1 &&
                        ln->in0 > i && ln->in0 < back &&
                        g_cf.nodes[ln->in0].op == OP_FFLOP_RD &&
                        rn->op == OP_FFLOP_RD) {
                        iv_slot = g_cf.nodes[ln->in0].imm;
                        bnd_slot = rn->imm;
                    }
                }
                if (iv_slot >= 0 && bnd_slot >= 0 && iv_slot != bnd_slot &&
                    !core->slots[iv_slot].is_fp && !core->slots[bnd_slot].is_fp) {
                    int iv_wr = 0;
                    for (uint32_t k = i + 1; k < back && ok; k++) {
                        const Node *kn = &g_cf.nodes[k];
                        if (kn->flags & FLAG_DEAD) continue;
                        if (kn->op == OP_FFLOP_WR) {
                            if (kn->imm == bnd_slot) { ok = false; break; }
                            if (kn->imm == iv_slot) {
                                if (kn->in0 != lhs && kn->in0 != iv_inc_w) { ok = false; break; }
                                iv_wr++;
                            }
                        }
                    }
                    if (ok && iv_wr == 1) {
                        for (uint32_t k = back + 1; k < end && ok; k++) {
                            const Node *kn = &g_cf.nodes[k];
                            if (kn->flags & FLAG_DEAD) continue;
                            if ((kn->in0 > i && kn->in0 < back) ||
                                (kn->op != OP_BR_CMP_IMM && kn->in1 > i && kn->in1 < back) ||
                                (kn->in2 > i && kn->in2 < back)) {
                                ok = false;
                            }
                        }
                    } else {
                        ok = false;
                    }
                    if (ok) {
                        uint32_t l_unroll  = cf_new_label(0);
                        uint32_t l_epi_chk = cf_new_label(0);
                        uint32_t l_done    = cf_new_label(0);

                        uint16_t iv0  = inl_emit(&out_cnt, OP_FFLOP_RD, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, iv_slot);
                        uint16_t bnd0 = inl_emit(&out_cnt, OP_FFLOP_RD, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, bnd_slot);
                        uint16_t rem0 = inl_emit(&out_cnt, OP_SUB, FLAG_PURE, 0, bnd0, iv0, WIRE_NONE, 0);
                        uint16_t c4_0 = inl_emit(&out_cnt, OP_CONST, FLAG_PURE | FLAG_NONNEG, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)cf_add_const(4));
                        inl_emit(&out_cnt, OP_BR_CMP, 0, CC_LT, rem0, c4_0, WIRE_NONE, (int32_t)l_epi_chk);

                        inl_emit(&out_cnt, OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)l_unroll);
                        for (int rep = 0; rep < 4; rep++) {
                            for (uint32_t k = i + 1; k < back; k++) {
                                Node kn = g_cf.nodes[k];
                                if ((kn.flags & FLAG_DEAD) || kn.op == OP_LABEL) {
                                    s_ifc_arm_map[k] = WIRE_NONE;
                                    continue;
                                }
                                if (kn.in0 != WIRE_NONE) kn.in0 = (kn.in0 > i) ? s_ifc_arm_map[kn.in0] : s_caller_map[kn.in0];
                                if (kn.op != OP_BR_CMP_IMM && kn.in1 != WIRE_NONE) kn.in1 = (kn.in1 > i) ? s_ifc_arm_map[kn.in1] : s_caller_map[kn.in1];
                                if (kn.in2 != WIRE_NONE) kn.in2 = (kn.in2 > i) ? s_ifc_arm_map[kn.in2] : s_caller_map[kn.in2];
                                kn.reg = REG_NONE;
                                s_ifc_arm_map[k] = (uint16_t)out_cnt;
                                s_inl_buf[out_cnt++] = kn;
                            }
                        }
                        uint16_t iv1  = inl_emit(&out_cnt, OP_FFLOP_RD, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, iv_slot);
                        uint16_t bnd1 = inl_emit(&out_cnt, OP_FFLOP_RD, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, bnd_slot);
                        uint16_t rem1 = inl_emit(&out_cnt, OP_SUB, FLAG_PURE, 0, bnd1, iv1, WIRE_NONE, 0);
                        uint16_t c4_1 = inl_emit(&out_cnt, OP_CONST, FLAG_PURE | FLAG_NONNEG, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)cf_add_const(4));
                        inl_emit(&out_cnt, OP_BR_CMP, 0, CC_GE, rem1, c4_1, WIRE_NONE, (int32_t)l_unroll);

                        inl_emit(&out_cnt, OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)l_epi_chk);
                        uint16_t iv2  = inl_emit(&out_cnt, OP_FFLOP_RD, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, iv_slot);
                        uint16_t bnd2 = inl_emit(&out_cnt, OP_FFLOP_RD, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, bnd_slot);
                        inl_emit(&out_cnt, OP_BR_CMP, 0, invert_cc(bn->aux), iv2, bnd2, WIRE_NONE, (int32_t)l_done);

                        inl_emit(&out_cnt, OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)hdr_lbl);
                        for (uint32_t k = i + 1; k <= back; k++) {
                            Node kn = g_cf.nodes[k];
                            if ((kn.flags & FLAG_DEAD) || kn.op == OP_LABEL) {
                                s_ifc_arm_map[k] = WIRE_NONE;
                                continue;
                            }
                            if (kn.in0 != WIRE_NONE) kn.in0 = (kn.in0 > i) ? s_ifc_arm_map[kn.in0] : s_caller_map[kn.in0];
                            if (kn.op != OP_BR_CMP_IMM && kn.in1 != WIRE_NONE) kn.in1 = (kn.in1 > i) ? s_ifc_arm_map[kn.in1] : s_caller_map[kn.in1];
                            if (kn.in2 != WIRE_NONE) kn.in2 = (kn.in2 > i) ? s_ifc_arm_map[kn.in2] : s_caller_map[kn.in2];
                            kn.reg = REG_NONE;
                            s_ifc_arm_map[k] = (uint16_t)out_cnt;
                            s_inl_buf[out_cnt++] = kn;
                        }
                        inl_emit(&out_cnt, OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)l_done);

                        did_any = true;
                        i = back;
                        continue;
                    }
                }
            }
        }

        if (n.in0 != WIRE_NONE) n.in0 = s_caller_map[n.in0];
        if (n.op != OP_BR_CMP_IMM && n.in1 != WIRE_NONE) n.in1 = s_caller_map[n.in1];
        if (n.in2 != WIRE_NONE) n.in2 = s_caller_map[n.in2];
        n.reg = REG_NONE;
        s_caller_map[i] = (uint16_t)out_cnt;
        s_inl_buf[out_cnt++] = n;
    }

    if (!did_any) return false;
    if (g_cf.node_count + out_cnt >= MAX_NODES) return false;
    uint32_t new_start = g_cf.node_count;
    for (uint32_t k = 0; k < out_cnt; k++) {
        Node n = s_inl_buf[k];
        if (n.in0 != WIRE_NONE) n.in0 = (uint16_t)(new_start + n.in0);
        if (n.op != OP_BR_CMP_IMM && n.in1 != WIRE_NONE) n.in1 = (uint16_t)(new_start + n.in1);
        if (n.in2 != WIRE_NONE) n.in2 = (uint16_t)(new_start + n.in2);
        g_cf.nodes[g_cf.node_count++] = n;
    }
    core->start_node = new_start;
    core->end_node   = g_cf.node_count;
    return true;
}

/* ============================================================================
 * Pass: hot-loop entry peel + latch fallthrough
 *
 * A counted loop whose body opens with `if (iv == 0)` -- the first-iteration
 * test that table-filling code writes as `if (i == 0 || j == 0) tab[i][j] = 0`
 * -- evaluates it on every iteration, and because the synthesizer emits the
 * test as `brnz iv, main_arm` the hot direction is a *taken* branch.  The same
 * body usually ends every arm but the last with `jmp merge` so that only one
 * arm falls through into the shared latch: a second taken branch per
 * iteration.  On examples/c/allalgorithms/knapsack_01.c that is 19 instructions
 * and 3 taken branches per iteration against clang's 15 and 1, which is the
 * whole 1.5x gap: both compilers emit the same arithmetic.
 *
 * For every hot innermost counted loop (IV read once, stepped by ADD_IMM 1,
 * written once, back edge `iv+1 <= bnd`) this pass:
 *   1. peels the first iteration: the preheader gets `if (iv == 0) { <the arm
 *      the body takes when iv == 0>; <latch copy> }`.  After it iv >= 1 for the
 *      rest of that entry, so the copy of the test inside the body is deleted
 *      and the arm it guarded no longer sits between the header tests and the
 *      main arm.
 *   2. gives every arm that ends in `jmp <empty labels> latch` its own copy of
 *      the latch, so it falls through instead of jumping.
 * Nothing is recomputed differently: nodes are copied, reordered or dropped,
 * and every emitted node may only reference a node emitted before it, so the
 * rewrite is a pure CFG change that needs no alias or range reasoning.  Code
 * grows by one latch (about five nodes) per rewritten arm plus the peeled arm.
 * ============================================================================ */
#define PEEL_MIN_HEAT   10u
#define PEEL_MAX_ARM    48u
#define PEEL_MAX_LOOPS  32

typedef struct {
    uint32_t hdr, back;              /* header LABEL and back-edge branch */
    uint32_t hdr_lbl;
    uint32_t core_end;
    int32_t  iv_slot;
    uint32_t latch_start;            /* first non-label node of the latch block */
    uint32_t test_pos;               /* the `iv == 0` test (BRZ/BRNZ on the IV) */
    uint32_t zero_start, zero_jmp;   /* iv == 0 arm: [start .. jmp) -- the JMP is dropped */
    uint32_t main_start, main_end;   /* BRNZ polarity: the main arm [LABEL .. JMP] */
    bool     move_main;
} PeelLoop;

static bool s_peel_dangling;

/* CF_PEEL_TRACE=1: say why each hot counted loop was (or was not) rewritten. */
static bool peel_trace_on(void) {
    static int on = -1;
    if (on < 0) on = getenv("CF_PEEL_TRACE") != NULL;
    return on;
}
#define PEEL_BAIL(why) do { if (peel_trace_on()) fprintf(stderr, "[peel] %s:%u no: %s\n", \
                                      core->name, hdr, (why)); return false; } while (0)

static int64_t peel_prev_live(uint32_t start, uint32_t i) {
    for (int64_t q = (int64_t)i - 1; q >= (int64_t)start; q--) {
        if (!(g_cf.nodes[q].flags & FLAG_DEAD)) return q;
    }
    return (int64_t)start - 1;
}

static uint32_t peel_next_live(uint32_t end, uint32_t i) {
    for (uint32_t q = i + 1; q < end; q++) {
        if (!(g_cf.nodes[q].flags & FLAG_DEAD)) return q;
    }
    return end;
}

/* Does a jump to `lbl` reach nothing but the latch?  Only OP_LABEL nodes may sit
 * between the label and the latch block. */
static bool peel_leads_to_latch(uint32_t lbl, uint32_t latch_start) {
    if (lbl >= MAX_LABELS) return false;
    uint32_t p = s_opt_lbl_pos[lbl];
    while (p < latch_start) {
        const Node *n = &g_cf.nodes[p];
        if (!(n->flags & FLAG_DEAD) && n->op != OP_LABEL) return false;
        p++;
    }
    return p == latch_start;
}

/* Fill *L for the loop [hdr..back] when it has the peelable shape. */
static bool peel_analyze(IPCore *core, PeelLoop *L, uint32_t hdr, uint32_t back) {
    const Node *hn = &g_cf.nodes[hdr];
    const Node *bn = &g_cf.nodes[back];
    if (hn->op != OP_LABEL || bn->op != OP_BR_CMP || (uint32_t)bn->imm != (uint32_t)hn->imm) PEEL_BAIL("not a BR_CMP back edge");
    if (bn->aux != CC_LE && bn->aux != CC_LT && bn->aux != CC_NE) PEEL_BAIL("back-edge condition");
    if (g_cf_node_heat[back] < PEEL_MIN_HEAT) PEEL_BAIL("cold");

    /* The increment: back.in0 (maybe through SXTW) is ADD_IMM 1 of a slot read. */
    int32_t iv_slot = -1, bnd_slot = -1;
    uint32_t iv_rd_pos = 0, iv_inc_pos = 0, bnd_rd_pos = 0;
    {
        uint16_t lhs = bn->in0, rhs = bn->in1;
        if (!(lhs > hdr && lhs < back)) PEEL_BAIL("back-edge operands");
        const Node *ln = &g_cf.nodes[lhs];
        iv_inc_pos = lhs;
        if (ln->op == OP_SXTW && ln->in0 > hdr && ln->in0 < back) {
            iv_inc_pos = ln->in0;
            ln = &g_cf.nodes[iv_inc_pos];
        }
        if (!(ln->op == OP_ADD_IMM && ln->imm == 1 && ln->in0 > hdr && ln->in0 < back &&
              g_cf.nodes[ln->in0].op == OP_FFLOP_RD)) PEEL_BAIL("not a counted +1 loop");
        iv_rd_pos = ln->in0;
        iv_slot = g_cf.nodes[iv_rd_pos].imm;
        const Node *rn = &g_cf.nodes[rhs];
        bnd_rd_pos = rhs;
        if (rn->op == OP_SXTW && rn->in0 > hdr && rn->in0 < back) {
            bnd_rd_pos = rn->in0;
            rn = &g_cf.nodes[bnd_rd_pos];
        }
        if (rn->op != OP_FFLOP_RD) PEEL_BAIL("bound is not a slot");
        bnd_slot = rn->imm;
    }
    if (iv_slot < 0 || iv_slot >= MAX_LOCALS || bnd_slot < 0 || bnd_slot >= MAX_LOCALS ||
        iv_slot == bnd_slot || core->slots[iv_slot].is_fp || core->slots[bnd_slot].is_fp) PEEL_BAIL("iv/bound slots");

    int iv_wr = 0;
    uint32_t wr_pos = 0;
    for (uint32_t k = hdr + 1; k < back; k++) {
        const Node *kn = &g_cf.nodes[k];
        if (kn->flags & FLAG_DEAD) continue;
        uint8_t kop = kn->op;
        if (kop == OP_CORE_CALL || kop == OP_CORE_TAIL || kop == OP_EXTERN_CALL || kop == OP_CALL_IND ||
            kop == OP_RET || kop == OP_ARG || kop == OP_MEM_BLOCK || kop == OP_TLS_ADDR ||
            cf_op_is_atomic(kop) || cf_op_is_inline_asm(kop)) PEEL_BAIL("call/ret/atomic in loop");
        if (kop == OP_FFLOP_WR) {
            if (kn->imm == bnd_slot) PEEL_BAIL("bound written in loop");
            if (kn->imm == iv_slot) {
                if (kn->in0 != bn->in0 && kn->in0 != iv_inc_pos) PEEL_BAIL("iv written from another value");
                iv_wr++;
                wr_pos = k;
            }
        }
    }
    if (iv_wr != 1) PEEL_BAIL("iv not written exactly once");
    /* Nothing after the loop may read a wire the loop defines: with several
     * latches the original one is no longer necessarily the last to run. */
    for (uint32_t k = back + 1; k < core->end_node; k++) {
        const Node *kn = &g_cf.nodes[k];
        if (kn->flags & FLAG_DEAD) continue;
        if ((kn->in0 > hdr && kn->in0 < back) ||
            (kn->op != OP_BR_CMP_IMM && kn->in1 > hdr && kn->in1 < back) ||
            (kn->in2 > hdr && kn->in2 < back)) PEEL_BAIL("a loop value is used after the loop");
    }

    /* The latch is exactly the increment chain: the iv read, +1, the iv write,
     * the bound read when the back edge compares against a slot, and the back
     * edge itself.  Identifying it by its nodes rather than by the preceding
     * label also recognises a latch glued to the fallthrough arm. */
    uint32_t chain[8];
    int n_chain = 0;
    chain[n_chain++] = back;
    chain[n_chain++] = iv_inc_pos;
    if (iv_inc_pos != bn->in0) chain[n_chain++] = bn->in0;
    chain[n_chain++] = iv_rd_pos;
    chain[n_chain++] = wr_pos;
    chain[n_chain++] = bnd_rd_pos;
    if (bnd_rd_pos != bn->in1) chain[n_chain++] = bn->in1;
    uint32_t latch_start = back;
    for (int c = 0; c < n_chain; c++) {
        if (chain[c] < latch_start) latch_start = chain[c];
    }
    for (uint32_t k = latch_start; k <= back; k++) {
        if (g_cf.nodes[k].flags & FLAG_DEAD) continue;
        bool in_chain = false;
        for (int c = 0; c < n_chain && !in_chain; c++) in_chain = (chain[c] == k);
        if (!in_chain) PEEL_BAIL("latch holds more than the increment");
    }

    /* The `iv == 0` test must sit in the header chain: the fallthrough run of
     * pure nodes and tests that opens the body.  Without it the loop can still
     * get the latch copies, so everything here only ends the search. */
    uint32_t test_pos = 0;
    uint8_t test_op = 0;
    for (uint32_t k = hdr + 1; k < latch_start && test_pos == 0; k++) {
        const Node *kn = &g_cf.nodes[k];
        if (kn->flags & FLAG_DEAD) continue;
        uint8_t op = kn->op;
        if (op == OP_LABEL) {
            if (s_opt_lbl_uses[kn->imm] != 0) break;
            continue;
        }
        if (op == OP_JMP || op == OP_RET || op == OP_CORE_TAIL || op == OP_ARG) break;
        if (op == OP_FFLOP_WR || op == OP_MEM_ST || op == OP_VSTORE || op == OP_POKE8 ||
            op == OP_X87 ||
            op == OP_POKE32 || op == OP_POKE64 || cf_op_is_atomic(op)) break;
        if (op == OP_BRZ || op == OP_BRNZ) {
            uint16_t v = kn->in0;
            if (v != WIRE_NONE && v > hdr && v < back && g_cf.nodes[v].op == OP_SXTW &&
                g_cf.nodes[v].in0 != WIRE_NONE) v = g_cf.nodes[v].in0;
            if (v != WIRE_NONE && g_cf.nodes[v].op == OP_FFLOP_RD && g_cf.nodes[v].imm == iv_slot) {
                test_pos = k;
                test_op = op;
            }
            continue;
        }
        if (is_opt_branch(op)) break;   /* a compare-branch is not a header test */
    }

    memset(L, 0, sizeof(*L));
    L->hdr = hdr;
    L->back = back;
    L->hdr_lbl = (uint32_t)hn->imm;
    L->core_end = core->end_node;
    L->iv_slot = iv_slot;
    L->latch_start = latch_start;

    if (test_pos == 0) PEEL_BAIL("no iv == 0 test in the header chain");
    /* Which arm runs when iv == 0 depends on the test's polarity. */
    uint32_t zero_start = 0, zero_jmp = 0, main_start = 0, main_end = 0;
    uint32_t zero_block_start, zero_first_insn;
    bool move_main;
    const Node *tn = &g_cf.nodes[test_pos];
    if (test_op == OP_BRNZ) {
        /* taken when iv != 0: the target is the main arm, the fallthrough is the iv == 0 arm */
        move_main = true;
        if ((uint32_t)tn->imm >= MAX_LABELS) PEEL_BAIL("bad label");
        main_start = s_opt_lbl_pos[tn->imm];
        if (main_start <= test_pos || main_start >= latch_start || g_cf.nodes[main_start].op != OP_LABEL) {
            PEEL_BAIL("main arm is not a labelled block of the loop");
        }
        int64_t before = peel_prev_live(core->start_node, main_start);
        if (before < (int64_t)hdr) PEEL_BAIL("main arm precedes the header");
        uint8_t bop = g_cf.nodes[before].op;
        if (!is_opt_branch(bop) && bop != OP_RET && bop != OP_CORE_TAIL) PEEL_BAIL("main arm is fallen into");
        zero_block_start = peel_next_live(core->end_node, test_pos);
    } else {
        /* taken when iv == 0: the target is the iv == 0 arm, the fallthrough is the main arm */
        move_main = false;
        if ((uint32_t)tn->imm >= MAX_LABELS) PEEL_BAIL("bad label");
        zero_block_start = s_opt_lbl_pos[tn->imm];
        if (zero_block_start <= test_pos || zero_block_start >= latch_start ||
            g_cf.nodes[zero_block_start].op != OP_LABEL) PEEL_BAIL("iv == 0 arm is not a labelled block");
        main_start = peel_next_live(core->end_node, test_pos);
        if (main_start >= latch_start) PEEL_BAIL("empty main arm");
    }
    zero_first_insn = zero_block_start;
    while (zero_first_insn < latch_start && g_cf.nodes[zero_first_insn].op == OP_LABEL) {
        zero_first_insn = peel_next_live(core->end_node, zero_first_insn);
    }
    zero_start = (g_cf.nodes[zero_block_start].op == OP_LABEL) ? peel_next_live(core->end_node, zero_block_start)
                                                               : zero_block_start;

    /* Every earlier test in the chain must also lead to the iv == 0 arm, so
     * that arm really is what runs on the first iteration. */
    for (uint32_t k = hdr + 1; k < test_pos; k++) {
        const Node *kn = &g_cf.nodes[k];
        if (kn->flags & FLAG_DEAD || !(kn->op == OP_BRZ || kn->op == OP_BRNZ)) continue;
        if ((uint32_t)kn->imm >= MAX_LABELS) PEEL_BAIL("bad label");
        uint32_t p = s_opt_lbl_pos[kn->imm];
        if (!(p >= zero_block_start && p < zero_first_insn && g_cf.nodes[p].op == OP_LABEL)) {
            PEEL_BAIL("an earlier header test leaves the iv == 0 arm");
        }
    }

    /* The iv == 0 arm must be short and must end by jumping to the latch. */
    uint32_t live_in_arm = 0;
    zero_jmp = 0;
    for (uint32_t k = zero_start; k < latch_start; k = peel_next_live(core->end_node, k)) {
        const Node *kn = &g_cf.nodes[k];
        if (++live_in_arm > PEEL_MAX_ARM) PEEL_BAIL("iv == 0 arm too long");
        if (is_opt_branch(kn->op) || kn->op == OP_RET || kn->op == OP_CORE_TAIL) {
            if (kn->op != OP_JMP || !peel_leads_to_latch((uint32_t)kn->imm, latch_start)) {
                PEEL_BAIL("iv == 0 arm does not end in jmp latch");
            }
            zero_jmp = k;
            break;
        }
    }
    if (zero_jmp == 0) PEEL_BAIL("iv == 0 arm unterminated");

    if (move_main) {
        /* The main arm is the fallthrough run from its label to the first
         * unconditional terminator; conditional branches inside it keep their
         * fallthrough within the run and jump to labels, which move with it. */
        main_end = 0;
        for (uint32_t k = peel_next_live(core->end_node, main_start); k < latch_start;
             k = peel_next_live(core->end_node, k)) {
            const Node *kn = &g_cf.nodes[k];
            if (kn->op == OP_JMP || kn->op == OP_RET || kn->op == OP_CORE_TAIL) {
                main_end = k;
                break;
            }
        }
        /* the main arm must lie wholly before or wholly after the iv == 0 arm */
        if (main_end == 0 || !(main_end < zero_block_start || main_start > zero_jmp)) {
            PEEL_BAIL("main arm overlaps the iv == 0 arm");
        }
    }

    memset(L, 0, sizeof(*L));
    L->hdr = hdr;
    L->back = back;
    L->hdr_lbl = (uint32_t)hn->imm;
    L->core_end = core->end_node;
    L->iv_slot = iv_slot;
    L->latch_start = latch_start;
    L->test_pos = test_pos;
    L->zero_start = zero_start;
    L->zero_jmp = zero_jmp;
    L->main_start = main_start;
    L->main_end = main_end;
    L->move_main = move_main;
    if (peel_trace_on()) {
        fprintf(stderr, "[peel] %s:%u ok: iv=slot%d %s\n", core->name, hdr, iv_slot,
                move_main ? "main arm moved" : "fallthrough main arm");
    }
    return true;
}

static void peel_emit_orig(uint32_t k, uint32_t *out_cnt) {
    Node n = g_cf.nodes[k];
    uint16_t *ins[3] = {&n.in0, &n.in1, &n.in2};
    for (int t = 0; t < 3; t++) {
        if (t == 1 && n.op == OP_BR_CMP_IMM) continue;
        uint16_t v = *ins[t];
        if (v == WIRE_NONE) continue;
        uint16_t m = s_caller_map[v];
        if (m == WIRE_NONE) s_peel_dangling = true;
        *ins[t] = m;
    }
    n.reg = REG_NONE;
    s_caller_map[k] = (uint16_t)*out_cnt;
    s_inl_buf[(*out_cnt)++] = n;
}

/* Copy node k of [rs, re) into the output.  Wires inside the range go through
 * local[], everything else through s_caller_map; a FFLOP_RD is a pure slot read
 * and gets a fresh node.  False = a reference to something not emitted yet. */
static bool peel_emit_copy(uint32_t k, uint32_t *out_cnt, uint16_t *local, uint32_t rs, uint32_t re) {
    Node n = g_cf.nodes[k];
    if (n.op == OP_LABEL) return true;
    if (n.op == OP_FFLOP_RD) {
        inl_emit(out_cnt, OP_FFLOP_RD, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, n.imm);
        local[k - rs] = (uint16_t)(*out_cnt - 1);
        return true;
    }
    uint16_t *ins[3] = {&n.in0, &n.in1, &n.in2};
    for (int t = 0; t < 3; t++) {
        if (t == 1 && n.op == OP_BR_CMP_IMM) continue;
        uint16_t v = *ins[t];
        if (v == WIRE_NONE) continue;
        uint16_t m = (v >= rs && v < re) ? local[v - rs] : s_caller_map[v];
        if (m == WIRE_NONE) return false;
        *ins[t] = m;
    }
    n.reg = REG_NONE;
    s_inl_buf[(*out_cnt)++] = n;
    local[k - rs] = (uint16_t)(*out_cnt - 1);
    return true;
}

static bool peel_emit_latch(const PeelLoop *L, uint32_t *out_cnt) {
    uint16_t local[16];
    memset(local, 0xFF, sizeof(local));
    for (uint32_t k = L->latch_start; k <= L->back; k++) {
        if (g_cf.nodes[k].flags & FLAG_DEAD) continue;
        if (k - L->latch_start >= 16) return false;
        if (!peel_emit_copy(k, out_cnt, local, L->latch_start, L->back + 1)) return false;
    }
    return true;
}

/* Every input of every emitted node must be an earlier node: the netlist is
 * emitted in program order and the register allocators rely on it. */
static bool peel_region_ok(uint32_t region_start, uint32_t out_cnt) {
    for (uint32_t k = region_start; k < out_cnt; k++) {
        const Node *n = &s_inl_buf[k];
        if (n->in0 != WIRE_NONE && n->in0 >= k) return false;
        if (n->op != OP_BR_CMP_IMM && n->in1 != WIRE_NONE && n->in1 >= k) return false;
        if (n->in2 != WIRE_NONE && n->in2 >= k) return false;
    }
    return true;
}

static bool peel_emit_loop(const PeelLoop *L, uint32_t *out_cnt) {
    uint32_t region_start = *out_cnt;
    uint32_t hdr = L->hdr, back = L->back;

    /* The exit label: reuse the loop exit's own label, or add one. */
    uint32_t after = peel_next_live(L->core_end, back);
    uint32_t exit_lbl;
    bool new_exit = false;
    if (after < L->core_end && g_cf.nodes[after].op == OP_LABEL) {
        exit_lbl = (uint32_t)g_cf.nodes[after].imm;
    } else {
        exit_lbl = cf_new_label(0);
        new_exit = true;
    }

    /* 1. Peeled first iteration: if (iv == 0) { zero arm; latch } */
    uint16_t rd = inl_emit(out_cnt, OP_FFLOP_RD, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, L->iv_slot);
    inl_emit(out_cnt, OP_BRNZ, 0, 0, rd, WIRE_NONE, WIRE_NONE, (int32_t)L->hdr_lbl);
    uint16_t local_zero[PEEL_MAX_ARM];
    memset(local_zero, 0xFF, sizeof(local_zero));
    for (uint32_t k = L->zero_start; k < L->zero_jmp; k++) {
        if (g_cf.nodes[k].flags & FLAG_DEAD) continue;
        if (k - L->zero_start >= PEEL_MAX_ARM) return false;
        if (!peel_emit_copy(k, out_cnt, local_zero, L->zero_start, L->zero_jmp)) return false;
    }
    if (!peel_emit_latch(L, out_cnt)) return false;
    inl_emit(out_cnt, OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)exit_lbl);

    /* 2. Header and the tests before the iv == 0 test, which is dropped */
    peel_emit_orig(hdr, out_cnt);
    for (uint32_t k = hdr + 1; k < L->test_pos; k++) {
        if (g_cf.nodes[k].flags & FLAG_DEAD) continue;
        peel_emit_orig(k, out_cnt);
    }

    /* 3. The main arm now follows the tests directly */
    if (L->move_main) {
        for (uint32_t k = L->main_start; k <= L->main_end; k++) {
            if (g_cf.nodes[k].flags & FLAG_DEAD) continue;
            if (k == L->main_end && peel_leads_to_latch((uint32_t)g_cf.nodes[k].imm, L->latch_start)) {
                if (!peel_emit_latch(L, out_cnt)) return false;
                inl_emit(out_cnt, OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)exit_lbl);
                continue;
            }
            peel_emit_orig(k, out_cnt);
        }
    }

    /* 4. Everything else, in order; an arm that jumps to the latch gets its own */
    for (uint32_t k = L->test_pos + 1; k <= back; k++) {
        const Node *kn = &g_cf.nodes[k];
        if (kn->flags & FLAG_DEAD) continue;
        if (L->move_main && k >= L->main_start && k <= L->main_end) continue;
        if (k == back) {
            peel_emit_orig(k, out_cnt);
            if (new_exit) inl_emit(out_cnt, OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)exit_lbl);
            continue;
        }
        if (kn->op == OP_JMP && !(k >= L->zero_start && k <= L->zero_jmp) &&
            peel_leads_to_latch((uint32_t)kn->imm, L->latch_start)) {
            if (!peel_emit_latch(L, out_cnt)) return false;
            inl_emit(out_cnt, OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)exit_lbl);
            continue;
        }
        peel_emit_orig(k, out_cnt);
    }
    return peel_region_ok(region_start, *out_cnt);
}

static bool pass_loop_entry_peel(IPCore *core) {
    if (g_cf.cli_flags & CLI_VERILOG) return false;
    if (g_cf_pgo_gen_path[0]) return false;
    uint32_t start = core->start_node;
    uint32_t end   = core->end_node;
    if (end <= start) return false;
    if (end - start + 256 >= INLINE_BUF_CAP) return false;

    for (uint32_t i = start; i < end; i++) {
        const Node *n = &g_cf.nodes[i];
        if (!(n->flags & FLAG_DEAD) && n->op == OP_LABEL && (uint32_t)n->imm < MAX_LABELS) {
            s_opt_lbl_pos[n->imm]  = i;
            s_opt_lbl_uses[n->imm] = 0;
        }
        s_caller_map[i] = WIRE_NONE;
    }
    for (uint32_t p = start; p < end; p++) s_min_branch_pos[p] = UINT32_MAX;
    for (uint32_t i = start; i < end; i++) {
        const Node *n = &g_cf.nodes[i];
        if (n->flags & FLAG_DEAD) continue;
        if (!is_opt_branch(n->op) || (uint32_t)n->imm >= MAX_LABELS) continue;
        s_opt_lbl_uses[n->imm]++;
        uint32_t target = s_opt_lbl_pos[n->imm];
        if (target >= start && target < end && i < s_min_branch_pos[target]) s_min_branch_pos[target] = i;
    }
    cf_compute_core_heat(core);

    /* Single-entry natural loops with a fallthrough preheader; keep the innermost */
    PeelLoop loops[PEEL_MAX_LOOPS];
    uint32_t cand_hdr[PEEL_MAX_LOOPS], cand_back[PEEL_MAX_LOOPS];
    int n_cand = 0, n_loops = 0;
    for (uint32_t i = start; i < end && n_cand < PEEL_MAX_LOOPS; i++) {
        const Node *n = &g_cf.nodes[i];
        if (n->flags & FLAG_DEAD || !is_opt_branch(n->op) || (uint32_t)n->imm >= MAX_LABELS) continue;
        uint32_t t = s_opt_lbl_pos[n->imm];
        if (t < start || t >= i || s_opt_lbl_uses[n->imm] != 1) continue;
        if (g_cf.nodes[t].op != OP_LABEL) continue;
        bool fallthrough = true;
        int64_t p = peel_prev_live(start, t);
        if (p >= (int64_t)start) {
            uint8_t pop = g_cf.nodes[p].op;
            if (pop == OP_JMP || pop == OP_RET || pop == OP_CORE_TAIL) fallthrough = false;
        }
        if (!fallthrough) continue;
        bool single_entry = true;
        for (uint32_t q = t; q <= i && single_entry; q++) {
            if (!(g_cf.nodes[q].flags & FLAG_DEAD) && s_min_branch_pos[q] < t) single_entry = false;
        }
        if (!single_entry) continue;
        cand_hdr[n_cand] = t;
        cand_back[n_cand] = i;
        n_cand++;
    }
    for (int c = 0; c < n_cand; c++) {
        bool innermost = true;
        for (int d = 0; d < n_cand && innermost; d++) {
            if (d != c && cand_hdr[d] > cand_hdr[c] && cand_back[d] < cand_back[c]) innermost = false;
        }
        if (!innermost) continue;
        if (peel_analyze(core, &loops[n_loops], cand_hdr[c], cand_back[c])) n_loops++;
    }
    if (n_loops == 0) return false;

    uint32_t out_cnt = 0;
    bool did_any = false;
    s_peel_dangling = false;
    for (uint32_t i = start; i < end; i++) {
        if (g_cf.nodes[i].flags & FLAG_DEAD) continue;
        int li = -1;
        for (int l = 0; l < n_loops; l++) {
            if (loops[l].hdr == i) { li = l; break; }
        }
        if (li >= 0) {
            const PeelLoop *L = &loops[li];
            uint32_t save = out_cnt;
            bool ok = (out_cnt + 256 < INLINE_BUF_CAP) && peel_emit_loop(L, &out_cnt);
            if (ok) {
                did_any = true;
            } else {
                if (peel_trace_on()) fprintf(stderr, "[peel] %s:%u emit rolled back\n", core->name, L->hdr);
                out_cnt = save;
                for (uint32_t k = L->hdr; k <= L->back; k++) {
                    if (g_cf.nodes[k].flags & FLAG_DEAD) continue;
                    peel_emit_orig(k, &out_cnt);
                }
            }
            i = L->back;
            continue;
        }
        peel_emit_orig(i, &out_cnt);
    }
    if (!did_any || s_peel_dangling) return false;
    if (g_cf.node_count + out_cnt >= MAX_NODES) return false;
    uint32_t new_start = g_cf.node_count;
    for (uint32_t k = 0; k < out_cnt; k++) {
        Node n = s_inl_buf[k];
        if (n.in0 != WIRE_NONE) n.in0 = (uint16_t)(new_start + n.in0);
        if (n.op != OP_BR_CMP_IMM && n.in1 != WIRE_NONE) n.in1 = (uint16_t)(new_start + n.in1);
        if (n.in2 != WIRE_NONE) n.in2 = (uint16_t)(new_start + n.in2);
        g_cf.nodes[g_cf.node_count++] = n;
    }
    core->start_node = new_start;
    core->end_node   = g_cf.node_count;
    return true;
}

static void pass_hoist_global_addrs(IPCore *core) {
    if (g_cf.cli_flags & CLI_VERILOG) return;
    uint32_t start = core->start_node;
    uint32_t end   = core->end_node;
    if (end <= start) return;

    /* Compute label positions & loop depth for each node */
    bool has_global_addr = false;
    memset(s_glob_ldepth + start, 0, end - start);
    for (uint32_t i = start; i < end; i++) {
        const Node *n = &g_cf.nodes[i];
        if (n->flags & FLAG_DEAD) continue;
        if (n->op == OP_LABEL) s_opt_lbl_pos[n->imm] = i;
        else if (n->op == OP_GLOB_ADDR) has_global_addr = true;
    }
    if (!has_global_addr) return;
    /* Loop depth = number of back-edge intervals covering each node.  A
     * difference array + prefix sum replaces the per-branch [target..i] walk,
     * which was O(branches * span) and dominated large single-function cores. */
    memset(s_glob_diff + start, 0, (end - start + 1) * sizeof(*s_glob_diff));
    for (uint32_t i = start; i < end; i++) {
        const Node *n = &g_cf.nodes[i];
        if ((n->flags & FLAG_DEAD) || !is_opt_branch(n->op)) continue;
        uint32_t target = s_opt_lbl_pos[n->imm];
        if (target >= start && target < i) {
            s_glob_diff[target]++;
            s_glob_diff[i + 1]--;
        }
    }
    int32_t run = 0;
    for (uint32_t k = start; k < end; k++) {
        run += s_glob_diff[k];
        s_glob_ldepth[k] = (uint8_t)(run > 6 ? 6 : (run < 0 ? 0 : run));
    }

    if (g_cf.target_arch == ARCH_X64 && !(g_cf.cli_flags & (CLI_PIC | CLI_HOSTED_OBJ))) {
        /* x86-64: Check which OP_GLOB_ADDR nodes are used EXCLUSIVELY as in0 of MEM_LD/MEM_ST.
         * Disabled for PIC and hosted objects: one hoisted base (imm = 0) plus constant
         * offsets is invalid once globals live in separate .data/.bss/.tdata symbols or
         * can be interposed. */
        for (uint32_t i = start; i < end; i++) {
            const Node *n = &g_cf.nodes[i];
            s_glob_elig[i] = (!(n->flags & FLAG_DEAD) && n->op == OP_GLOB_ADDR) ? 1 : 0;
            s_dsp_uses[i]  = 0;
        }
        uint32_t elig_mem = 0, loop_mem = 0;
        for (uint32_t i = start; i < end; i++) {
            const Node *n = &g_cf.nodes[i];
            if (n->flags & FLAG_DEAD) continue;
            if (n->in0 != WIRE_NONE && n->in0 >= start && n->in0 < end && s_glob_elig[n->in0]) {
                if ((n->op == OP_MEM_LD || n->op == OP_MEM_ST) && n->in1 != n->in0 && n->in2 != n->in0) {
                    int64_t disp = (int64_t)g_cf.nodes[n->in0].imm + (int64_t)n->imm;
                    if (disp >= -2147483648LL && disp <= 2147483647LL) {
                        s_dsp_uses[n->in0]++;
                        elig_mem++;
                        if (s_glob_ldepth[i] > 0) loop_mem++;
                    } else {
                        s_glob_elig[n->in0] = 0;
                    }
                } else {
                    s_glob_elig[n->in0] = 0;
                }
            }
            if (n->in1 != WIRE_NONE && n->in1 >= start && n->in1 < end) s_glob_elig[n->in1] = 0;
            if (n->in2 != WIRE_NONE && n->in2 >= start && n->in2 < end) s_glob_elig[n->in2] = 0;
        }
        if ((elig_mem < 2 && loop_mem < 1) || core->num_locals >= MAX_LOCALS) return;
        if ((end - start) + 8 >= INLINE_BUF_CAP || g_cf.node_count + (end - start) + 8 >= MAX_NODES) return;

        uint16_t arena_slot = cf_add_core_slot(core, (FlopSlot){0});
        cf_flop_count(core, 0);

        uint32_t out_cnt = 0;
        uint16_t w_base = inl_emit(&out_cnt, OP_GLOB_ADDR, FLAG_PURE, 0,
                                   WIRE_NONE, WIRE_NONE, WIRE_NONE, 0);
        inl_emit(&out_cnt, OP_FFLOP_WR, 0, 0, w_base, WIRE_NONE, WIRE_NONE, (int32_t)arena_slot);

        for (uint32_t i = start; i < end; i++) {
            Node n = g_cf.nodes[i];
            if (n.flags & FLAG_DEAD) { s_caller_map[i] = WIRE_NONE; continue; }
            if (s_glob_elig[i] && s_dsp_uses[i] > 0) {
                n.op    = OP_FFLOP_RD;
                n.flags = FLAG_PURE;
                n.in0   = n.in1 = n.in2 = WIRE_NONE;
                n.imm   = (int32_t)arena_slot;
            } else {
                if ((n.op == OP_MEM_LD || n.op == OP_MEM_ST) &&
                    n.in0 != WIRE_NONE && n.in0 >= start && n.in0 < end &&
                    s_glob_elig[n.in0] && s_dsp_uses[n.in0] > 0) {
                    n.imm += g_cf.nodes[n.in0].imm;
                }
                if (n.in0 != WIRE_NONE) n.in0 = s_caller_map[n.in0];
                if (n.in1 != WIRE_NONE) n.in1 = s_caller_map[n.in1];
                if (n.in2 != WIRE_NONE) n.in2 = s_caller_map[n.in2];
            }
            n.reg = REG_NONE;
            s_caller_map[i] = (uint16_t)out_cnt;
            s_inl_buf[out_cnt++] = n;
        }
        uint32_t base = g_cf.node_count;
        for (uint32_t k = 0; k < out_cnt; k++) {
            Node cn = s_inl_buf[k];
            if (cn.in0 != WIRE_NONE) cn.in0 = (uint16_t)(cn.in0 + base);
            if (cn.in1 != WIRE_NONE) cn.in1 = (uint16_t)(cn.in1 + base);
            if (cn.in2 != WIRE_NONE) cn.in2 = (uint16_t)(cn.in2 + base);
            g_cf.nodes[base + k] = cn;
        }
        g_cf.node_count  = base + out_cnt;
        core->start_node = base;
        core->end_node   = base + out_cnt;
        return;
    }

    /* ARM64 / RV64: Anchor a dense 4KB/2KB window of static-BSS globals (object mode)
     * or data_arena globals (JIT mode) to a single hoisted base pointer when used solely
     * as in0 of aligned MEM_LD/ST. */
    bool obj_bss_win = (g_cf.cli_flags & CLI_HOSTED_OBJ) &&
                       g_cf.target_arch == ARCH_ARM64 &&
                       g_cf.static_bss_size > 0 &&
                       !cf_arm64_object_pipeline_active();
    bool jit_win = !(g_cf.cli_flags & CLI_HOSTED_OBJ) &&
                   (g_cf.target_arch == ARCH_ARM64 || g_cf.target_arch == ARCH_RV64);
    if ((obj_bss_win || jit_win) && core->num_locals < MAX_LOCALS) {
        for (uint32_t i = start; i < end; i++) {
            const Node *n = &g_cf.nodes[i];
            uint8_t elig = 0;
            if (!(n->flags & FLAG_DEAD) && n->op == OP_GLOB_ADDR) {
                if (jit_win) {
                    elig = 1;
                } else {
                    int32_t gid = cf_opt_glob_id((uint32_t)n->imm);
                    if (gid >= 0 && g_cf.globals[gid].in_static_bss) elig = 1;
                }
            }
            s_glob_elig[i] = elig;
            s_dsp_uses[i]  = 0;
        }
        for (uint32_t i = start; i < end; i++) {
            const Node *n = &g_cf.nodes[i];
            if (n->flags & FLAG_DEAD) continue;
            if (n->in0 != WIRE_NONE && n->in0 >= start && n->in0 < end && s_glob_elig[n->in0]) {
                if ((n->op == OP_MEM_LD || n->op == OP_MEM_ST) &&
                    n->in1 == WIRE_NONE && n->in2 != n->in0) {
                    s_dsp_uses[n->in0]++;
                } else {
                    s_glob_elig[n->in0] = 0;
                }
            }
            if (n->in1 != WIRE_NONE && n->in1 >= start && n->in1 < end) s_glob_elig[n->in1] = 0;
            if (n->in2 != WIRE_NONE && n->in2 >= start && n->in2 < end) s_glob_elig[n->in2] = 0;
        }
        /* Collect distinct candidate anchor coordinates and slide the 4KB/2KB window. */
        int32_t max_disp = (g_cf.target_arch == ARCH_RV64) ? 2047 : 4095;
        int32_t cand_coord[64];
        int32_t cand_gid[64];
        int     n_cand = 0;
        for (uint32_t i = start; i < end && n_cand < 64; i++) {
            if (!s_glob_elig[i] || s_dsp_uses[i] == 0) continue;
            int32_t gid = obj_bss_win ? cf_opt_glob_id((uint32_t)g_cf.nodes[i].imm) : -1;
            int32_t coord = obj_bss_win ? (int32_t)g_cf.globals[gid].static_bss_off : g_cf.nodes[i].imm;
            bool dup = false;
            for (int k = 0; k < n_cand; k++) {
                if (cand_coord[k] == coord) { dup = true; break; }
            }
            if (!dup) {
                cand_coord[n_cand] = coord;
                cand_gid[n_cand]   = gid;
                n_cand++;
            }
        }
        /* coord -> bit index (open addressing over the <=64 candidate anchors)
         * so the per-use distinct-coordinate test below is O(1).  It used to
         * rescan seen_coord[] for every use, making this pass
         * O(n_cand * n_nodes * n_cand) on large single-function cores. */
        uint32_t coord_key[128];
        int32_t  coord_bit[128];
        for (int k = 0; k < 128; k++) coord_bit[k] = -1;
        for (int k = 0; k < n_cand; k++) {
            uint32_t h = ((uint32_t)cand_coord[k] * 2654435761u) & 127u;
            while (coord_bit[h] >= 0) h = (h + 1u) & 127u;
            coord_key[h] = (uint32_t)cand_coord[k];
            coord_bit[h] = k;
        }
        int32_t best_base = 0, best_gid = -1;
        uint32_t best_uses = 0, best_distinct = 0;
        for (int a = 0; a < n_cand; a++) {
            int32_t A = cand_coord[a];
            uint32_t w_uses = 0;
            uint64_t seen_mask = 0;
            for (uint32_t i = start; i < end; i++) {
                const Node *n = &g_cf.nodes[i];
                if ((n->flags & FLAG_DEAD) || (n->op != OP_MEM_LD && n->op != OP_MEM_ST)) continue;
                if (n->in0 == WIRE_NONE || n->in0 < start || n->in0 >= end) continue;
                uint16_t w = n->in0;
                if (!s_glob_elig[w] || s_dsp_uses[w] == 0) continue;
                int32_t w_coord = obj_bss_win
                    ? (int32_t)g_cf.globals[cf_opt_glob_id((uint32_t)g_cf.nodes[w].imm)].static_bss_off
                    : g_cf.nodes[w].imm;
                int64_t disp = (int64_t)n->imm + ((int64_t)w_coord - (int64_t)A);
                uint8_t mk = MEM_AUX_KIND(n->aux);
                uint32_t align_mask = cf_mem_width(mk) - 1u;
                bool ok = (disp >= 0 && disp <= max_disp);
                if (ok && g_cf.target_arch == ARCH_ARM64) {
                    uint32_t nat_shift = (mk == MEM_I8 || mk == MEM_U8) ? 0u :
                                         (mk == MEM_I16 || mk == MEM_U16) ? 1u :
                                         (mk == MEM_I32 || mk == MEM_U32 || mk == MEM_F32) ? 2u : 3u;
                    ok = (((uint32_t)disp & align_mask) == 0 && ((uint32_t)disp >> nat_shift) <= 4095u);
                }
                if (!ok) continue;
                w_uses++;
                uint32_t h = ((uint32_t)w_coord * 2654435761u) & 127u;
                for (uint32_t probe = 0; probe < 128u; probe++) {
                    int32_t b = coord_bit[h];
                    if (b < 0) break;
                    if (coord_key[h] == (uint32_t)w_coord) {
                        seen_mask |= 1ULL << b;
                        break;
                    }
                    h = (h + 1u) & 127u;
                }
            }
            uint32_t w_distinct = (uint32_t)__builtin_popcountll(seen_mask);
            if (w_uses > best_uses || (w_uses == best_uses && w_distinct > best_distinct)) {
                best_uses     = w_uses;
                best_distinct = w_distinct;
                best_base     = A;
                best_gid      = cand_gid[a];
            }
        }
        bool threshold = obj_bss_win ? (best_distinct >= 3 || best_uses >= 4)
                                     : (best_distinct >= 4 || best_uses >= 4);
        if (threshold && (end - start) + 8 < INLINE_BUF_CAP &&
            g_cf.node_count + (end - start) + 8 < MAX_NODES) {
            /* Exclude any wire whose uses fail displacement/alignment for best_base */
            for (uint32_t i = start; i < end; i++) {
                const Node *n = &g_cf.nodes[i];
                if (n->flags & FLAG_DEAD) continue;
                if ((n->op == OP_MEM_LD || n->op == OP_MEM_ST) &&
                    n->in0 != WIRE_NONE && n->in0 >= start && n->in0 < end &&
                    s_glob_elig[n->in0] && s_dsp_uses[n->in0] > 0) {
                    int32_t w_coord = obj_bss_win
                        ? (int32_t)g_cf.globals[cf_opt_glob_id((uint32_t)g_cf.nodes[n->in0].imm)].static_bss_off
                        : g_cf.nodes[n->in0].imm;
                    int64_t disp = (int64_t)n->imm + ((int64_t)w_coord - (int64_t)best_base);
                    uint8_t mk = MEM_AUX_KIND(n->aux);
                    uint32_t align_mask = cf_mem_width(mk) - 1u;
                    bool ok = (disp >= 0 && disp <= max_disp);
                    if (ok && g_cf.target_arch == ARCH_ARM64) {
                        uint32_t nat_shift = (mk == MEM_I8 || mk == MEM_U8) ? 0u :
                                             (mk == MEM_I16 || mk == MEM_U16) ? 1u :
                                             (mk == MEM_I32 || mk == MEM_U32 || mk == MEM_F32) ? 2u : 3u;
                        ok = (((uint32_t)disp & align_mask) == 0 && ((uint32_t)disp >> nat_shift) <= 4095u);
                    }
                    if (!ok) s_glob_elig[n->in0] = 0;
                }
            }
            int32_t base_glob_imm = obj_bss_win ? (int32_t)g_cf.globals[best_gid].data_off : best_base;
            s_globals_hoisted = true;
            uint16_t anchor_slot = cf_add_core_slot(core, (FlopSlot){0});
            cf_flop_count(core, 0);
            uint32_t out_cnt = 0;
            uint16_t w_base = inl_emit(&out_cnt, OP_GLOB_ADDR, FLAG_PURE, 0,
                                       WIRE_NONE, WIRE_NONE, WIRE_NONE, base_glob_imm);
            inl_emit(&out_cnt, OP_FFLOP_WR, 0, 0, w_base, WIRE_NONE, WIRE_NONE, (int32_t)anchor_slot);
            for (uint32_t i = start; i < end; i++) {
                Node n = g_cf.nodes[i];
                if (n.flags & FLAG_DEAD) { s_caller_map[i] = WIRE_NONE; continue; }
                if (s_glob_elig[i] && s_dsp_uses[i] > 0) {
                    n.op = OP_FFLOP_RD;
                    n.flags = FLAG_PURE;
                    n.in0 = n.in1 = n.in2 = WIRE_NONE;
                    n.imm = (int32_t)anchor_slot;
                } else {
                    if ((n.op == OP_MEM_LD || n.op == OP_MEM_ST) &&
                        n.in0 != WIRE_NONE && n.in0 >= start && n.in0 < end &&
                        s_glob_elig[n.in0] && s_dsp_uses[n.in0] > 0) {
                        int32_t w_coord = obj_bss_win
                            ? (int32_t)g_cf.globals[cf_opt_glob_id((uint32_t)g_cf.nodes[n.in0].imm)].static_bss_off
                            : g_cf.nodes[n.in0].imm;
                        n.imm += w_coord - best_base;
                    }
                    if (n.in0 != WIRE_NONE) n.in0 = s_caller_map[n.in0];
                    if (n.in1 != WIRE_NONE) n.in1 = s_caller_map[n.in1];
                    if (n.in2 != WIRE_NONE) n.in2 = s_caller_map[n.in2];
                }
                n.reg = REG_NONE;
                s_caller_map[i] = (uint16_t)out_cnt;
                s_inl_buf[out_cnt++] = n;
            }
            uint32_t base = g_cf.node_count;
            for (uint32_t k = 0; k < out_cnt; k++) {
                Node cn = s_inl_buf[k];
                if (cn.in0 != WIRE_NONE) cn.in0 = (uint16_t)(cn.in0 + base);
                if (cn.in1 != WIRE_NONE) cn.in1 = (uint16_t)(cn.in1 + base);
                if (cn.in2 != WIRE_NONE) cn.in2 = (uint16_t)(cn.in2 + base);
                g_cf.nodes[base + k] = cn;
            }
            g_cf.node_count  = base + out_cnt;
            core->start_node = base;
            core->end_node   = base + out_cnt;
            start = core->start_node;
            end   = core->end_node;
            memset(s_glob_ldepth + start, 0, end - start);
            for (uint32_t i = start; i < end; i++) {
                const Node *n = &g_cf.nodes[i];
                if (!(n->flags & FLAG_DEAD) && n->op == OP_LABEL) s_opt_lbl_pos[n->imm] = i;
            }
            memset(s_glob_diff + start, 0, (end - start + 1) * sizeof(*s_glob_diff));
            for (uint32_t i = start; i < end; i++) {
                const Node *n = &g_cf.nodes[i];
                if ((n->flags & FLAG_DEAD) || !is_opt_branch(n->op)) continue;
                uint32_t target = s_opt_lbl_pos[n->imm];
                if (target >= start && target < i) {
                    s_glob_diff[target]++;
                    s_glob_diff[i + 1]--;
                }
            }
            run = 0;
            for (uint32_t k = start; k < end; k++) {
                run += s_glob_diff[k];
                s_glob_ldepth[k] = (uint8_t)(run > 6 ? 6 : (run < 0 ? 0 : run));
            }
        }
    }

    /* ARM64 / RV64: Collect distinct OP_GLOB_ADDR(off) in loops OR repeated >=3x */
    int32_t  g_off[32];
    uint32_t g_wt[32];
    uint32_t g_cnt[32];
    uint8_t  g_maxd[32];
    uint32_t g_first[32], g_last[32];
    int      n_globs = 0;
    bool     core_has_calls = false;
    /* offset -> g_off index: keeps the scan below O(n) instead of O(n*32). */
    int32_t  g_hkey[64];
    int      g_hval[64];
    for (int h = 0; h < 64; h++) g_hval[h] = -1;
    for (uint32_t i = start; i < end; i++) {
        const Node *n = &g_cf.nodes[i];
        if (n->flags & FLAG_DEAD) continue;
        if (n->op == OP_CORE_CALL || n->op == OP_EXTERN_CALL || n->op == OP_CALL_IND || n->op == OP_TLS_ADDR)
            core_has_calls = true;
        if (n->op != OP_GLOB_ADDR) continue;
        int32_t off = n->imm;
        uint32_t d = s_glob_ldepth[i] > 5 ? 5 : s_glob_ldepth[i];
        uint32_t w = d ? (1u << (d * 3)) : 1u;
        int found = -1;
        uint32_t hh = ((uint32_t)off * 2654435761u) & 63u;
        while (g_hval[hh] >= 0) {
            if (g_hkey[hh] == off) { found = g_hval[hh]; break; }
            hh = (hh + 1u) & 63u;
        }
        if (found >= 0) {
            g_wt[found] += w;
            g_cnt[found]++;
            if (s_glob_ldepth[i] > g_maxd[found]) g_maxd[found] = s_glob_ldepth[i];
            if (i < g_first[found]) g_first[found] = i;
            if (i > g_last[found])  g_last[found]  = i;
        } else if (n_globs < 32) {
            g_off[n_globs]   = off;
            g_wt[n_globs]    = w;
            g_cnt[n_globs]   = 1;
            g_maxd[n_globs]  = s_glob_ldepth[i];
            g_first[n_globs] = i;
            g_last[n_globs]  = i;
            g_hkey[hh]       = off;
            g_hval[hh]       = n_globs;
            n_globs++;
        }
    }
    int kept = 0;
    for (int g = 0; g < n_globs; g++) {
        if (g_maxd[g] > 0 || g_cnt[g] >= 3) {
            if (kept != g) {
                g_off[kept] = g_off[g]; g_wt[kept] = g_wt[g]; g_cnt[kept] = g_cnt[g];
                g_maxd[kept] = g_maxd[g]; g_first[kept] = g_first[g]; g_last[kept] = g_last[g];
            }
            kept++;
        }
    }
    n_globs = kept;
    if (n_globs == 0) return;

    /* g_first/g_last already span every OP_GLOB_ADDR use: the collection loop
     * above visits all of them, not just loop-nested ones. */

    /* Estimate peak simultaneous int Flip-Flops in any loop to avoid evicting hot loop locals */
    uint32_t s_first[MAX_LOCALS], s_last[MAX_LOCALS];
    uint8_t  s_seen[MAX_LOCALS];
    memset(s_seen, 0, sizeof(s_seen));
    for (uint8_t p = 0; p < core->num_params; p++) {
        if (!core->slots[p].is_fp) { s_seen[p] = 1; s_first[p] = start; s_last[p] = start; }
    }
    for (uint32_t i = start; i < end; i++) {
        const Node *n = &g_cf.nodes[i];
        if ((n->flags & FLAG_DEAD) || (n->op != OP_FFLOP_RD && n->op != OP_FFLOP_WR)) continue;
        int s = n->imm;
        if (core->slots[s].is_fp) continue;
        if (!s_seen[s]) { s_seen[s] = 1; s_first[s] = i; s_last[s] = i; }
        else { if (i < s_first[s]) s_first[s] = i; if (i > s_last[s]) s_last[s] = i; }
    }
    int peak = 0;
    for (uint32_t i = start; i < end; i++) {
        const Node *n = &g_cf.nodes[i];
        if ((n->flags & FLAG_DEAD) || !is_opt_branch(n->op)) continue;
        uint32_t target = s_opt_lbl_pos[n->imm];
        if (target < start || target >= i) continue;
        int cnt = 0;
        for (uint16_t s = 0; s < core->num_locals; s++) {
            if (!s_seen[s]) continue;
            if (s_first[s] <= i && s_last[s] >= target) cnt++;
        }
        if (cnt > peak) peak = cnt;
    }

    /* Sort distinct global offsets by descending loop weight */
    for (int a = 1; a < n_globs; a++) {
        int32_t  ko = g_off[a];
        uint32_t kw = g_wt[a], kf = g_first[a], kl = g_last[a];
        uint8_t  kd = g_maxd[a];
        int b = a - 1;
        while (b >= 0 && g_wt[b] < kw) {
            g_off[b + 1] = g_off[b]; g_wt[b + 1] = g_wt[b]; g_maxd[b + 1] = g_maxd[b];
            g_first[b + 1] = g_first[b]; g_last[b + 1] = g_last[b]; b--;
        }
        g_off[b + 1] = ko; g_wt[b + 1] = kw; g_maxd[b + 1] = kd;
        g_first[b + 1] = kf; g_last[b + 1] = kl;
    }

    int max_regs = (g_cf.target_arch == ARCH_ARM64 && !core_has_calls) ? 12 : 10;
    if (peak == 0) {
        int total_int = 0;
        for (uint16_t s = 0; s < core->num_locals; s++)
            if (s_seen[s]) total_int++;
        peak = total_int;
    }
    int budget = (peak < max_regs) ? (max_regs - peak) : 0;
    /* Allow up to 2 deeply-nested (depth >= 2) inner-loop global bases to compete in PnR */
    if (budget == 0) {
        for (int g = 0; g < n_globs && budget < 2; g++) {
            if (g_maxd[g] >= 2) budget++;
        }
    }
    if (budget > 6) budget = 6;
    if (budget > n_globs) budget = n_globs;
    if (budget > (int)(MAX_LOCALS - core->num_locals)) budget = (int)(MAX_LOCALS - core->num_locals);
    if (budget <= 0) return;

    uint32_t est = (end - start) + (uint32_t)budget * 2 + 8;
    if (est >= INLINE_BUF_CAP || g_cf.node_count + est >= MAX_NODES) return;

    /* Place each hoisted global's init before its outermost enclosing loop that doesn't
     * also span a disjoint hoisted global — so sequential phases share the same register! */
    uint32_t h_ins[6];
    uint16_t h_slots[6];
    for (int g = 0; g < budget; g++) {
        uint16_t sl = cf_add_core_slot(core, (FlopSlot){0});
        cf_flop_count(core, 0);
        h_slots[g] = sl;

        uint32_t ins = start;
        if (peak + budget > 10) {
            bool has_disjoint_peer = false;
            for (int o = 0; o < budget; o++) {
                if (o != g && (g_last[o] < g_first[g] || g_first[o] > g_last[g])) {
                    has_disjoint_peer = true; break;
                }
            }
            if (has_disjoint_peer) {
                uint32_t best_t = UINT32_MAX;
                for (uint32_t i = start; i < end; i++) {
                    const Node *n = &g_cf.nodes[i];
                    if ((n->flags & FLAG_DEAD) || !is_opt_branch(n->op)) continue;
                    uint32_t t = s_opt_lbl_pos[n->imm];
                    if (t < start || t >= i) continue;
                    if (t <= g_first[g] && i >= g_last[g] && t < best_t) {
                        bool spans_disjoint = false;
                        for (int o = 0; o < budget; o++) {
                            if (o != g && g_first[o] >= t && g_last[o] <= i &&
                                (g_last[o] < g_first[g] || g_first[o] > g_last[g])) {
                                spans_disjoint = true; break;
                            }
                        }
                        if (!spans_disjoint) best_t = t;
                    }
                }
                if (best_t < g_first[g]) ins = best_t;
            }
        }
        h_ins[g] = ins;
    }

    uint32_t out_cnt = 0;
    for (uint32_t i = start; i < end; i++) {
        for (int g = 0; g < budget; g++) {
            if (h_ins[g] == i) {
                uint16_t wg = inl_emit(&out_cnt, OP_GLOB_ADDR, FLAG_PURE, 0,
                                       WIRE_NONE, WIRE_NONE, WIRE_NONE, g_off[g]);
                inl_emit(&out_cnt, OP_FFLOP_WR, 0, 0, wg, WIRE_NONE, WIRE_NONE, (int32_t)h_slots[g]);
            }
        }
        Node n = g_cf.nodes[i];
        if (n.flags & FLAG_DEAD) { s_caller_map[i] = WIRE_NONE; continue; }
        if (n.op == OP_GLOB_ADDR) {
            for (int g = 0; g < budget; g++) {
                if (n.imm == g_off[g]) {
                    n.op    = OP_FFLOP_RD;
                    n.flags = FLAG_PURE;
                    n.in0   = n.in1 = n.in2 = WIRE_NONE;
                    n.imm   = (int32_t)h_slots[g];
                    break;
                }
            }
        } else {
            if (n.in0 != WIRE_NONE) n.in0 = s_caller_map[n.in0];
            if (n.in1 != WIRE_NONE) n.in1 = s_caller_map[n.in1];
            if (n.in2 != WIRE_NONE) n.in2 = s_caller_map[n.in2];
        }
        n.reg = REG_NONE;
        s_caller_map[i] = (uint16_t)out_cnt;
        s_inl_buf[out_cnt++] = n;
    }

    uint32_t base = g_cf.node_count;
    for (uint32_t k = 0; k < out_cnt; k++) {
        Node cn = s_inl_buf[k];
        if (cn.in0 != WIRE_NONE) cn.in0 = (uint16_t)(cn.in0 + base);
        if (cn.in1 != WIRE_NONE) cn.in1 = (uint16_t)(cn.in1 + base);
        if (cn.in2 != WIRE_NONE) cn.in2 = (uint16_t)(cn.in2 + base);
        g_cf.nodes[base + k] = cn;
    }
    g_cf.node_count  = base + out_cnt;
    core->start_node = base;
    core->end_node   = base + out_cnt;
}

