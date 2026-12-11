/* ============================================================================
 * Pass 4b2: General Loop-Invariant Code Motion (LICM) & Base+Inv Strength Red.
 * Detects natural single-entry loops (unique preheader right before L_hdr):
 *   1. Indexed Base+Invariant Strength Reduction:
 *        arr[base + k] -> (arr + base*scale)[k]   (hoisted to outermost inv loop!)
 *   2. Pure Loop-Invariant Computation Hoisting (ALU/FP ops on invariant inputs)
 *   3. Header-BB Read-Only Loop-Invariant MEM_LD Hoisting (store/call-free loops)
 * Strictly register-pressure-aware so hoisting never induces Flip-Flop spills!
 * ============================================================================ */
typedef struct {
    uint32_t hdr, back;
    uint32_t first_br;
    uint64_t wr_mask[PNR_WORDS];
    bool     has_call;
    bool     has_mem_st;
    uint16_t live_int;
    uint16_t live_fp;
} LicmLoop;

typedef struct {
    uint8_t  kind;     /* 1 = BASE+INV<<sc, 2 = PURE EXPR, 3 = RO LOAD,
                        * 4 = IV strength reduction */
    uint8_t  op;
    uint8_t  aux;
    uint8_t  flags;
    uint32_t pre_hdr;
    int      loop_idx;
    int32_t  imm;
    uint8_t  l0_op, l1_op;
    uint8_t  l0_fl, l1_fl;
    int32_t  l0_imm, l1_imm;
    uint16_t h_slot;
    int32_t  iv_slot;  /* kind 4: induction-variable FFLOP slot */
    uint32_t iv_wr;    /* kind 4: position of that IV's FFLOP_WR */
} LicmHoist;

static CF_SCRATCH(int8_t, s_licm_node_h, MAX_NODES);   /* hoist index for rewritten node, or -1 */
static CF_SCRATCH(uint16_t, s_licm_var_idx, MAX_NODES);  /* variant index wire for kind==1, or WIRE_NONE for imm offset */
static CF_SCRATCH(int32_t, s_licm_imm_off, MAX_NODES);  /* folded byte offset for kind==1 when var_idx == WIRE_NONE */

static inline bool licm_mask_has(const uint64_t *m, int slot) {
    if (slot < 0 || slot >= MAX_LOCALS) return true;
    return (m[slot >> 6] & (1ULL << (slot & 63))) != 0;
}

static bool licm_is_inv_leaf(uint16_t w, const LicmLoop *lp, const IPCore *core,
                             const uint32_t *first_wr, uint8_t *out_op,
                             uint8_t *out_fl, int32_t *out_imm) {
    if (w == WIRE_NONE) return false;
    const Node *n = &g_cf.nodes[w];
    if (n->op == OP_FFLOP_RD) {
        int s = n->imm;
        if (s < 0 || s >= (int)core->num_locals) return false;
        if (licm_mask_has(lp->wr_mask, s)) return false;
        if (s >= (int)core->num_params && first_wr[s] >= lp->hdr) return false;
        *out_op = OP_FFLOP_RD; *out_fl = n->flags; *out_imm = s;
        return true;
    }
    if (n->op == OP_GLOB_ADDR || n->op == OP_STACK_ADDR || n->op == OP_CONST) {
        *out_op = n->op; *out_fl = n->flags; *out_imm = n->imm;
        return true;
    }
    return false;
}

static bool licm_budget_ok(const LicmLoop *lp, bool is_fp) {
    if (g_cf.target_arch == ARCH_RV64) {
        return is_fp ? (lp->live_fp < 11) : (lp->live_int < 10);
    } else if (g_cf.target_arch == ARCH_ARM64) {
        return is_fp ? (lp->live_fp < 7) : (lp->live_int < 9);
    } else if (g_cf.target_arch == ARCH_XTENSA) {
        /* 4 pinned + 4 combinational integer registers, no FP register file. */
        return is_fp ? false : (lp->live_int < 6);
    } else {
        if (is_fp) return (!lp->has_call && lp->live_fp < 7);
        return lp->live_int < (lp->has_call ? 4 : 6);
    }
}

/* A replacement consumes no extra register when every in-loop read of the
 * slot feeds only ADDs that in turn feed memory indexes. Bound the work on
 * large loops and fall back to the normal register budget. */
static bool licm_zero_reg_cost(const LicmLoop *loop, int32_t slot) {
    uint32_t budget = 250000;
    for (uint32_t u = loop->hdr; u <= loop->back; u++) {
        const Node *read = &g_cf.nodes[u];
        if ((read->flags & FLAG_DEAD) || read->op != OP_FFLOP_RD || read->imm != slot) continue;
        for (uint32_t v = u + 1; v <= loop->back; v++) {
            if (!budget) return false;
            budget--;
            const Node *use = &g_cf.nodes[v];
            if ((use->flags & FLAG_DEAD) || (use->in0 != u && use->in1 != u && use->in2 != u)) continue;
            if ((use->op == OP_MEM_LD || use->op == OP_MEM_ST) &&
                use->in1 == u && use->in0 != u && use->in2 != u) {
                continue;
            }
            if (use->op != OP_ADD && use->op != OP_ADD_IMM) return false;
            bool only_mem = false;
            for (uint32_t m = v + 1; m <= loop->back; m++) {
                if (!budget) return false;
                budget--;
                const Node *mem = &g_cf.nodes[m];
                if (mem->flags & FLAG_DEAD) continue;
                if (mem->in0 == v || mem->in2 == v) return false;
                if (mem->in1 != v) continue;
                if (mem->op != OP_MEM_LD && mem->op != OP_MEM_ST) return false;
                only_mem = true;
            }
            if (!only_mem) return false;
        }
    }
    return budget != 0;
}

/* ============================================================================
 * Pass 4b1: Loop-Carried Store-to-Load Scalar Replacement
 * For innermost single-store counted loops stepping iv by +1 where a load reads
 * base[st_idx - 1] (e.g. Gauss-Seidel a[row+i] = f(a[row+i-1]), IIR filters,
 * prefix sums), keep the previous iteration's stored value in a Flip-Flop
 * register across iterations, eliminating store-to-load forwarding stalls.
 * ============================================================================ */
static bool pass_loop_store_forward(IPCore *core) {
    if ((g_cf.cli_flags & CLI_VERILOG) || core->label_addresses) return false;
    uint32_t start = core->start_node, end = core->end_node;
    if (end <= start || (end - start) + 32 >= INLINE_BUF_CAP) return false;
    if (g_cf.node_count + (end - start) + 32 >= MAX_NODES) return false;
    if (core->num_locals + 2 >= MAX_LOCALS) return false;

    /* Map labels to positions */
    for (uint32_t i = start; i < end; i++) {
        const Node *n = &g_cf.nodes[i];
        if (!(n->flags & FLAG_DEAD) && n->op == OP_LABEL) s_opt_lbl_pos[n->imm] = i;
    }

    /* Find first qualifying innermost loop */
    uint32_t cand_hdr = 0, cand_st = 0;
    uint8_t  base_op = 0;
    int32_t  base_imm = 0, iv_slot = -1, row_slot = -1;
    uint16_t st_idx_w = WIRE_NONE;
    bool     found = false;

    for (uint32_t back = start; back < end && !found; back++) {
        const Node *bn = &g_cf.nodes[back];
        if ((bn->flags & FLAG_DEAD) || !is_opt_branch(bn->op)) continue;
        uint32_t hdr = s_opt_lbl_pos[bn->imm];
        if (hdr < start || hdr >= back) continue;

        /* Verify a single-entry, single-store loop without calls, internal branches or clobbers. */
        bool ok = true;
        uint32_t st_pos = UINT32_MAX;
        uint64_t wr_mask[(MAX_LOCALS + 63) / 64];
        memset(wr_mask, 0, sizeof(wr_mask));
        for (uint32_t i = hdr + 1; i < back && ok; i++) {
            const Node *n = &g_cf.nodes[i];
            if ((n->flags & FLAG_DEAD) || n->op == OP_NOP) continue;
            uint8_t op = n->op;
            if (op == OP_CORE_CALL || op == OP_EXTERN_CALL || op == OP_CALL_IND ||
                op == OP_CORE_TAIL || op == OP_COMPILER_BARRIER || op == OP_JMP || op == OP_JMP_IND ||
                op == OP_SWITCH_TBL || op == OP_RET || is_opt_branch(op)) {
                ok = false; break;
            }
            if (op == OP_MEM_ST) {
                if (st_pos != UINT32_MAX) { ok = false; break; }
                st_pos = i;
            } else if (op == OP_FFLOP_WR && n->imm >= 0 && n->imm < MAX_LOCALS) {
                wr_mask[n->imm >> 6] |= (1ULL << (n->imm & 63));
            }
        }
        if (!ok || st_pos == UINT32_MAX) continue;

        /* No external branch into (hdr .. back] */
        for (uint32_t i = start; i < end && ok; i++) {
            if (i >= hdr && i <= back) continue;
            const Node *n = &g_cf.nodes[i];
            if (n->flags & FLAG_DEAD) continue;
            if (n->op == OP_JMP || is_opt_branch(n->op)) {
                uint32_t tgt = s_opt_lbl_pos[n->imm];
                if (tgt > hdr && tgt <= back) ok = false;
            }
        }
        if (!ok) continue;

        const Node *st = &g_cf.nodes[st_pos];
        if (st->in0 == WIRE_NONE || st->in1 == WIRE_NONE || st->in2 == WIRE_NONE || st->imm != 0) continue;
        if (st->in0 < start || st->in1 < hdr || st->in1 >= st_pos) continue;

        /* Base must be loop-invariant FFLOP_RD or GLOB_ADDR */
        const Node *bn0 = &g_cf.nodes[st->in0];
        if (bn0->op == OP_FFLOP_RD && bn0->imm >= 0 && bn0->imm < MAX_LOCALS &&
            !(wr_mask[bn0->imm >> 6] & (1ULL << (bn0->imm & 63)))) {
            base_op = OP_FFLOP_RD; base_imm = bn0->imm;
        } else if (bn0->op == OP_GLOB_ADDR) {
            base_op = OP_GLOB_ADDR; base_imm = bn0->imm;
        } else {
            continue;
        }

        /* st->in1 must be FFLOP_RD(iv) or ADD(FFLOP_RD(row), FFLOP_RD(iv)) */
        const Node *idxn = &g_cf.nodes[st->in1];
        iv_slot = -1; row_slot = -1;
        if (idxn->op == OP_FFLOP_RD && idxn->imm >= 0 && idxn->imm < MAX_LOCALS &&
            (wr_mask[idxn->imm >> 6] & (1ULL << (idxn->imm & 63)))) {
            iv_slot = idxn->imm;
        } else if (idxn->op == OP_ADD && idxn->in0 >= hdr && idxn->in1 >= hdr) {
            const Node *a0 = &g_cf.nodes[idxn->in0];
            const Node *a1 = &g_cf.nodes[idxn->in1];
            if (a0->op == OP_FFLOP_RD && a1->op == OP_FFLOP_RD &&
                a0->imm >= 0 && a0->imm < MAX_LOCALS && a1->imm >= 0 && a1->imm < MAX_LOCALS) {
                bool w0 = (wr_mask[a0->imm >> 6] & (1ULL << (a0->imm & 63))) != 0;
                bool w1 = (wr_mask[a1->imm >> 6] & (1ULL << (a1->imm & 63))) != 0;
                if (!w0 && w1) { row_slot = a0->imm; iv_slot = a1->imm; }
                else if (w0 && !w1) { row_slot = a1->imm; iv_slot = a0->imm; }
            }
        }
        if (iv_slot < 0) continue;

        /* Verify iv_slot is written exactly once in (hdr..back) with iv + 1 */
        int iv_wrs = 0;
        bool iv_step1 = false;
        for (uint32_t i = hdr + 1; i < back; i++) {
            const Node *n = &g_cf.nodes[i];
            if ((n->flags & FLAG_DEAD) || n->op != OP_FFLOP_WR || n->imm != iv_slot) continue;
            iv_wrs++;
            if (n->in0 != WIRE_NONE && n->in0 > hdr && n->in0 < i) {
                const Node *sn = &g_cf.nodes[n->in0];
                if (sn->op == OP_ADD_IMM && sn->imm == 1 && sn->in0 > hdr &&
                    g_cf.nodes[sn->in0].op == OP_FFLOP_RD && g_cf.nodes[sn->in0].imm == iv_slot) {
                    iv_step1 = true;
                }
            }
        }
        if (iv_wrs != 1 || !iv_step1) continue;

        /* Check for at least one matching MEM_LD(base, st_idx - 1) before st_pos */
        bool has_ld = false;
        for (uint32_t i = hdr + 1; i < st_pos; i++) {
            const Node *ld = &g_cf.nodes[i];
            if ((ld->flags & FLAG_DEAD) || ld->op != OP_MEM_LD || ld->imm != 0) continue;
            if (MEM_AUX_KIND(ld->aux) != MEM_AUX_KIND(st->aux)) continue;
            if (ld->in0 == WIRE_NONE || ld->in1 == WIRE_NONE || ld->in1 <= hdr) continue;
            const Node *lb = &g_cf.nodes[ld->in0];
            if (lb->op != base_op || lb->imm != base_imm) continue;
            const Node *li = &g_cf.nodes[ld->in1];
            if (((li->op == OP_SUB_IMM && li->imm == 1) || (li->op == OP_ADD_IMM && li->imm == -1)) &&
                li->in0 == st->in1) {
                has_ld = true; break;
            }
        }
        if (!has_ld) continue;

        cand_hdr = hdr; cand_st = st_pos;
        st_idx_w = st->in1;
        found = true;
    }
    if (!found) return false;

    const Node *st = &g_cf.nodes[cand_st];
    uint8_t mk = MEM_AUX_KIND(st->aux);
    bool is_fp  = (mk == MEM_F32 || mk == MEM_F64);
    bool is_f32 = (mk == MEM_F32);
    uint8_t fp_fl = is_fp ? (FLAG_FLOAT | (is_f32 ? FLAG_F32 : 0)) : 0;
    uint16_t prev_slot = cf_add_core_slot(core, (FlopSlot){ .is_fp = is_fp ? 1 : 0, .is_f32 = is_f32 ? 1 : 0 });
    cf_flop_count(core, is_fp ? 1 : 0);

    uint32_t out_cnt = 0;
    for (uint32_t i = start; i < end; i++) {
        if (i == cand_hdr) {
            /* Preheader: prev_slot = base[(row +) iv - 1] */
            uint16_t bp = inl_emit(&out_cnt, base_op, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, base_imm);
            uint16_t ivp = inl_emit(&out_cnt, OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, iv_slot);
            uint16_t idxp = ivp;
            if (row_slot >= 0) {
                uint16_t rp = inl_emit(&out_cnt, OP_FFLOP_RD, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, row_slot);
                idxp = inl_emit(&out_cnt, OP_ADD, FLAG_PURE, 0, rp, ivp, WIRE_NONE, 0);
            }
            uint16_t pm1 = inl_emit(&out_cnt, OP_SUB_IMM, FLAG_PURE, 0, idxp, WIRE_NONE, WIRE_NONE, 1);
            uint16_t ldp = inl_emit(&out_cnt, OP_MEM_LD, fp_fl, st->aux, bp, pm1, WIRE_NONE, 0);
            inl_emit(&out_cnt, OP_FFLOP_WR, fp_fl, 0, ldp, WIRE_NONE, WIRE_NONE, (int32_t)prev_slot);
        }

        Node n = g_cf.nodes[i];
        if (n.flags & FLAG_DEAD) { s_caller_map[i] = WIRE_NONE; continue; }

        /* Replace matching MEM_LD(base, st_idx - 1) with FFLOP_RD(prev_slot) */
        if (i > cand_hdr && i < cand_st && n.op == OP_MEM_LD && n.imm == 0 &&
            MEM_AUX_KIND(n.aux) == mk && n.in0 != WIRE_NONE && n.in1 != WIRE_NONE && n.in1 > cand_hdr) {
            const Node *lb = &g_cf.nodes[n.in0];
            const Node *li = &g_cf.nodes[n.in1];
            if (lb->op == base_op && lb->imm == base_imm &&
                ((li->op == OP_SUB_IMM && li->imm == 1) || (li->op == OP_ADD_IMM && li->imm == -1)) &&
                li->in0 == st_idx_w) {
                s_caller_map[i] = inl_emit(&out_cnt, OP_FFLOP_RD, FLAG_PURE | fp_fl, 0,
                                           WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)prev_slot);
                g_cf.stat_const_fold++;
                continue;
            }
        }

        if (n.in0 != WIRE_NONE) n.in0 = s_caller_map[n.in0];
        if (n.in1 != WIRE_NONE) n.in1 = s_caller_map[n.in1];
        if (n.in2 != WIRE_NONE) n.in2 = s_caller_map[n.in2];
        n.reg = REG_NONE;
        if (out_cnt + 2 >= INLINE_BUF_CAP) return false;
        s_caller_map[i] = (uint16_t)out_cnt;
        s_inl_buf[out_cnt++] = n;

        if (i == cand_st) {
            inl_emit(&out_cnt, OP_FFLOP_WR, fp_fl, 0, n.in2, WIRE_NONE, WIRE_NONE, (int32_t)prev_slot);
        }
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
    return true;
}

static bool pass_licm(IPCore *core) {
    if (g_cf.cli_flags & CLI_VERILOG) return false;
    uint32_t start = core->start_node;
    uint32_t end   = core->end_node;
    if (end <= start) return false;

    for (uint32_t i = start; i < end; i++) {
        const Node *n = &g_cf.nodes[i];
        if (!(n->flags & FLAG_DEAD) && n->op == OP_LABEL) {
            s_opt_lbl_pos[n->imm]  = i;
            s_opt_lbl_uses[n->imm] = 0;
        }
    }
    bool has_backedge = false;
    for (uint32_t p = start; p < end; p++) s_min_branch_pos[p] = UINT32_MAX;
    for (uint32_t i = start; i < end; i++) {
        const Node *n = &g_cf.nodes[i];
        if (!(n->flags & FLAG_DEAD) && is_opt_branch(n->op)) {
            s_opt_lbl_uses[n->imm]++;
            uint32_t target = s_opt_lbl_pos[n->imm];
            if (target >= start && target < end && i < s_min_branch_pos[target])
                s_min_branch_pos[target] = i;
            if (target >= start && target < i) has_backedge = true;
        }
    }
    if (!has_backedge) return false;

    /* Collect single-entry natural loops */
    LicmLoop loops[64];
    int n_loops = 0;
    for (uint32_t i = start; i < end && n_loops < 64; i++) {
        const Node *n = &g_cf.nodes[i];
        if ((n->flags & FLAG_DEAD) || !is_opt_branch(n->op)) continue;
        uint32_t t = s_opt_lbl_pos[n->imm];
        if (t < start || t >= i) continue;
        if (s_opt_lbl_uses[n->imm] != 1) continue; /* require unique preheader */

        /* Preheader must fall through cleanly into t */
        bool fallthrough = true;
        for (int64_t p = (int64_t)t - 1; p >= (int64_t)start; p--) {
            if (g_cf.nodes[p].flags & FLAG_DEAD) continue;
            uint8_t pop = g_cf.nodes[p].op;
            if (pop == OP_JMP || pop == OP_RET || pop == OP_CORE_TAIL) fallthrough = false;
            break;
        }
        if (!fallthrough) continue;

        /* Single-entry: no branch outside [t..i] may jump into [t..i]. With
         * s_min_branch_pos[p] = earliest branch targeting p, this is a scan
         * of the loop body only -- O(loop size) instead of O(core size). */
        bool single_entry = true;
        for (uint32_t p = t; p <= i && single_entry; p++) {
            const Node *pn = &g_cf.nodes[p];
            if (pn->flags & FLAG_DEAD) continue;
            if (s_min_branch_pos[p] < t) single_entry = false;
        }
        if (!single_entry) continue;

        LicmLoop *lp = &loops[n_loops++];
        memset(lp, 0, sizeof(*lp));
        lp->hdr      = t;
        lp->back     = i;
        lp->first_br = i;
        for (uint32_t k = t + 1; k <= i; k++) {
            const Node *kn = &g_cf.nodes[k];
            if (kn->flags & FLAG_DEAD) continue;
            if (k < lp->first_br && (is_opt_branch(kn->op) || kn->op == OP_RET || kn->op == OP_LABEL)) {
                lp->first_br = k;
            }
            if (kn->op == OP_FFLOP_WR && kn->imm >= 0 && kn->imm < MAX_LOCALS) {
                lp->wr_mask[kn->imm >> 6] |= (1ULL << (kn->imm & 63));
            }
            if (kn->op == OP_CORE_CALL || kn->op == OP_EXTERN_CALL ||
                kn->op == OP_CALL_IND || kn->op == OP_TLS_ADDR) {
                lp->has_call = true;
                lp->has_mem_st = true;
            }
            if (kn->op == OP_MEM_ST || kn->op == OP_MEM_BLOCK || kn->op == OP_VSTORE ||
                kn->op == OP_X87 ||
                cf_op_is_atomic(kn->op) ||
                cf_op_is_inline_asm(kn->op) ||
                kn->op == OP_POKE8 || kn->op == OP_POKE32 || kn->op == OP_POKE64) {
                lp->has_mem_st = true;
            }
        }
    }
    if (n_loops == 0) return false;

    /* Compute per-slot first/last access & first write once a loop qualifies. */
    uint32_t s_first[MAX_LOCALS], s_last[MAX_LOCALS], first_wr[MAX_LOCALS];
    uint8_t s_seen[MAX_LOCALS] = {0};
    for (uint16_t s = 0; s < core->num_locals; s++) first_wr[s] = UINT32_MAX;
    for (uint8_t p = 0; p < core->num_params; p++) {
        s_seen[p] = 1; s_first[p] = start; s_last[p] = start; first_wr[p] = start;
    }
    for (uint32_t i = start; i < end; i++) {
        const Node *n = &g_cf.nodes[i];
        if ((n->flags & FLAG_DEAD) || (n->op != OP_FFLOP_RD && n->op != OP_FFLOP_WR)) continue;
        int s = n->imm;
        if (!s_seen[s]) {
            s_seen[s] = 1;
            s_first[s] = i;
        }
        s_last[s] = i;
        if (n->op == OP_FFLOP_WR && first_wr[s] == UINT32_MAX) first_wr[s] = i;
    }
    for (int L = 0; L < n_loops; L++) {
        LicmLoop *lp = &loops[L];
        for (uint16_t s = 0; s < core->num_locals; s++) {
            if (!s_seen[s] || s_first[s] > lp->back || s_last[s] < lp->hdr) continue;
            if (core->slots[s].is_fp) lp->live_fp++;
            else                     lp->live_int++;
        }
    }

    /* Plan hoists */
    memset(s_licm_node_h + start, -1, end - start);
    LicmHoist hoists[16];
    int n_hoists = 0;

    for (uint32_t i = start; i < end; i++) {
        const Node *n = &g_cf.nodes[i];
        if (n->flags & FLAG_DEAD) continue;

        /* Find innermost loop containing i */
        int inner = -1;
        for (int L = 0; L < n_loops; L++) {
            if (i > loops[L].hdr && i < loops[L].back) {
                if (inner < 0 || (loops[L].back - loops[L].hdr) < (loops[inner].back - loops[inner].hdr)) {
                    inner = L;
                }
            }
        }
        if (inner < 0) continue;

        /* Kind 1: Indexed Base + Invariant Offset: MEM_LD/ST(inv_base, ADD(inv_slot, var_w), scale, off) */
        if ((n->op == OP_MEM_LD || n->op == OP_MEM_ST) && n->in0 != WIRE_NONE && n->in1 != WIRE_NONE &&
            n->in1 > loops[inner].hdr && g_cf.nodes[n->in1].op == OP_ADD) {
            const Node *an = &g_cf.nodes[n->in1];
            uint8_t bop = 0, bfl = 0, iop = 0, ifl = 0;
            int32_t bimm = 0, iimm = 0;
            if (licm_is_inv_leaf(n->in0, &loops[inner], core, first_wr, &bop, &bfl, &bimm) &&
                bop != OP_CONST && !(bfl & FLAG_FLOAT)) {
                uint16_t inv_w = WIRE_NONE, var_w = WIRE_NONE;
                bool a_inv = licm_is_inv_leaf(an->in0, &loops[inner], core, first_wr, &iop, &ifl, &iimm) &&
                             iop == OP_FFLOP_RD && !(ifl & FLAG_FLOAT);
                bool b_inv = !a_inv && licm_is_inv_leaf(an->in1, &loops[inner], core, first_wr, &iop, &ifl, &iimm) &&
                             iop == OP_FFLOP_RD && !(ifl & FLAG_FLOAT);
                if (a_inv)      { inv_w = an->in0; var_w = an->in1; }
                else if (b_inv) { inv_w = an->in1; var_w = an->in0; }

                if (inv_w != WIRE_NONE && var_w != WIRE_NONE) {
                    /* Ensure var_w actually varies inside inner loop (don't split inv+inv) */
                    uint8_t top = 0, tfl = 0; int32_t timm = 0;
                    if (!licm_is_inv_leaf(var_w, &loops[inner], core, first_wr, &top, &tfl, &timm)) {
                        /* Hoist to outermost enclosing loop where both base & inv_slot are invariant */
                        int target_L = inner;
                        for (int L = 0; L < n_loops; L++) {
                            if (i > loops[L].hdr && i < loops[L].back &&
                                (loops[L].back - loops[L].hdr) > (loops[target_L].back - loops[target_L].hdr)) {
                                uint8_t tb = 0, tbf = 0, ti = 0, tif = 0; int32_t tbi = 0, tii = 0;
                                if (licm_is_inv_leaf(n->in0, &loops[L], core, first_wr, &tb, &tbf, &tbi) &&
                                    licm_is_inv_leaf(inv_w, &loops[L], core, first_wr, &ti, &tif, &tii)) {
                                    target_L = L;
                                }
                            }
                        }
                        uint8_t sc = MEM_AUX_SCALE(n->aux);
                        int hit = -1;
                        for (int h = 0; h < n_hoists; h++) {
                            if (hoists[h].kind == 1 && hoists[h].pre_hdr == loops[target_L].hdr &&
                                hoists[h].aux == sc && hoists[h].l0_op == bop && hoists[h].l0_imm == bimm &&
                                hoists[h].l1_imm == iimm) {
                                hit = h; break;
                            }
                        }
                        if (hit < 0 && n_hoists < 16 && core->num_locals < MAX_LOCALS &&
                            (licm_budget_ok(&loops[target_L], false) ||
                             licm_zero_reg_cost(&loops[target_L], iimm))) {
                            hit = n_hoists++;
                            LicmHoist *hs = &hoists[hit];
                            memset(hs, 0, sizeof(*hs));
                            hs->kind     = 1;
                            hs->aux      = sc;
                            hs->pre_hdr  = loops[target_L].hdr;
                            hs->loop_idx = target_L;
                            hs->l0_op    = bop; hs->l0_fl = bfl; hs->l0_imm = bimm;
                            hs->l1_op    = iop; hs->l1_fl = ifl; hs->l1_imm = iimm;
                            uint16_t sl = cf_add_core_slot(core, (FlopSlot){0});
                            cf_flop_count(core, 0);
                            hs->h_slot = sl;
                            for (int L = 0; L < n_loops; L++) {
                                if (loops[L].hdr >= loops[target_L].hdr && loops[L].back <= loops[target_L].back) {
                                    loops[L].live_int++;
                                }
                            }
                        }
                        if (hit >= 0) {
                            s_licm_node_h[i]  = (int8_t)hit;
                            s_licm_var_idx[i] = var_w;
                            continue;
                        }
                    }
                }
            }
        }

        /* Kind 1b: Indexed Base + Invariant Slot (+ optional const imm):
         *   MEM_LD/ST(inv_base, ADD_IMM(inv_slot, k), scale, off) -> MEM_LD/ST(base_ptr, WIRE_NONE, off + (k << sc))
         *   MEM_LD/ST(inv_base, inv_slot,             scale, off) -> MEM_LD/ST(base_ptr, WIRE_NONE, off) */
        if ((n->op == OP_MEM_LD || n->op == OP_MEM_ST) && n->in0 != WIRE_NONE && n->in1 != WIRE_NONE) {
            uint8_t bop = 0, bfl = 0, iop = 0, ifl = 0;
            int32_t bimm = 0, iimm = 0;
            if (licm_is_inv_leaf(n->in0, &loops[inner], core, first_wr, &bop, &bfl, &bimm) &&
                bop != OP_CONST && !(bfl & FLAG_FLOAT)) {
                uint16_t inv_w = WIRE_NONE;
                int64_t add_k = 0;
                const Node *in1n = &g_cf.nodes[n->in1];
                if (n->in1 > loops[inner].hdr && in1n->op == OP_ADD_IMM &&
                    licm_is_inv_leaf(in1n->in0, &loops[inner], core, first_wr, &iop, &ifl, &iimm) &&
                    iop == OP_FFLOP_RD && !(ifl & FLAG_FLOAT)) {
                    inv_w = in1n->in0;
                    add_k = (int64_t)in1n->imm;
                } else if (licm_is_inv_leaf(n->in1, &loops[inner], core, first_wr, &iop, &ifl, &iimm) &&
                           iop == OP_FFLOP_RD && !(ifl & FLAG_FLOAT)) {
                    inv_w = n->in1;
                    add_k = 0;
                }
                if (inv_w != WIRE_NONE) {
                    uint8_t sc = MEM_AUX_SCALE(n->aux);
                    int64_t new_off = (int64_t)n->imm + (add_k << sc);
                    if (new_off >= INT32_MIN && new_off <= INT32_MAX) {
                        int target_L = inner;
                        for (int L = 0; L < n_loops; L++) {
                            if (i > loops[L].hdr && i < loops[L].back &&
                                (loops[L].back - loops[L].hdr) > (loops[target_L].back - loops[target_L].hdr)) {
                                uint8_t tb = 0, tbf = 0, ti = 0, tif = 0; int32_t tbi = 0, tii = 0;
                                if (licm_is_inv_leaf(n->in0, &loops[L], core, first_wr, &tb, &tbf, &tbi) &&
                                    licm_is_inv_leaf(inv_w, &loops[L], core, first_wr, &ti, &tif, &tii)) {
                                    target_L = L;
                                }
                            }
                        }
                        int hit = -1;
                        for (int h = 0; h < n_hoists; h++) {
                            if (hoists[h].kind == 1 && hoists[h].pre_hdr == loops[target_L].hdr &&
                                hoists[h].aux == sc && hoists[h].l0_op == bop && hoists[h].l0_imm == bimm &&
                                hoists[h].l1_imm == iimm) {
                                hit = h; break;
                            }
                        }
                        if (hit < 0 && n_hoists < 16 && core->num_locals < MAX_LOCALS &&
                            (licm_budget_ok(&loops[target_L], false) ||
                             licm_zero_reg_cost(&loops[target_L], iimm))) {
                            hit = n_hoists++;
                            LicmHoist *hs = &hoists[hit];
                            memset(hs, 0, sizeof(*hs));
                            hs->kind     = 1;
                            hs->aux      = sc;
                            hs->pre_hdr  = loops[target_L].hdr;
                            hs->loop_idx = target_L;
                            hs->l0_op    = bop; hs->l0_fl = bfl; hs->l0_imm = bimm;
                            hs->l1_op    = iop; hs->l1_fl = ifl; hs->l1_imm = iimm;
                            uint16_t sl = cf_add_core_slot(core, (FlopSlot){0});
                            cf_flop_count(core, 0);
                            hs->h_slot = sl;
                            for (int L = 0; L < n_loops; L++) {
                                if (loops[L].hdr >= loops[target_L].hdr && loops[L].back <= loops[target_L].back) {
                                    loops[L].live_int++;
                                }
                            }
                        }
                        if (hit >= 0) {
                            s_licm_node_h[i]  = (int8_t)hit;
                            s_licm_var_idx[i] = WIRE_NONE;
                            s_licm_imm_off[i] = (int32_t)new_off;
                            continue;
                        }
                    }
                }
            }
        }

        /* Kind 3: Header-BB Read-Only Loop-Invariant MEM_LD in store-free & call-free loops */
        if (n->op == OP_MEM_LD && !loops[inner].has_mem_st && i < loops[inner].first_br &&
            n->in0 != WIRE_NONE) {
            uint8_t bop = 0, bfl = 0, iop = 0, ifl = 0;
            int32_t bimm = 0, iimm = 0;
            bool b_ok = licm_is_inv_leaf(n->in0, &loops[inner], core, first_wr, &bop, &bfl, &bimm);
            bool i_ok = (n->in1 == WIRE_NONE) ||
                        licm_is_inv_leaf(n->in1, &loops[inner], core, first_wr, &iop, &ifl, &iimm);
            if (b_ok && i_ok) {
                bool is_fp = (n->flags & FLAG_FLOAT) != 0;
                int hit = -1;
                for (int h = 0; h < n_hoists; h++) {
                    if (hoists[h].kind == 3 && hoists[h].pre_hdr == loops[inner].hdr &&
                        hoists[h].aux == n->aux && hoists[h].imm == n->imm &&
                        hoists[h].l0_op == bop && hoists[h].l0_imm == bimm &&
                        hoists[h].l1_op == iop && hoists[h].l1_imm == iimm) {
                        hit = h; break;
                    }
                }
                if (hit < 0 && n_hoists < 16 && core->num_locals < MAX_LOCALS &&
                    licm_budget_ok(&loops[inner], is_fp)) {
                    hit = n_hoists++;
                    LicmHoist *hs = &hoists[hit];
                    memset(hs, 0, sizeof(*hs));
                    hs->kind     = 3;
                    hs->op       = OP_MEM_LD;
                    hs->aux      = n->aux;
                    hs->flags    = n->flags;
                    hs->imm      = n->imm;
                    hs->pre_hdr  = loops[inner].hdr;
                    hs->loop_idx = inner;
                    hs->l0_op    = bop; hs->l0_fl = bfl; hs->l0_imm = bimm;
                    hs->l1_op    = (n->in1 == WIRE_NONE) ? 0 : iop;
                    hs->l1_fl    = ifl; hs->l1_imm = iimm;
                    uint16_t sl = cf_add_core_slot(core, (FlopSlot){
                        .is_fp = is_fp, .is_f32 = (n->flags & FLAG_F32) != 0,
                    });
                    cf_flop_count(core, is_fp);
                    hs->h_slot = sl;
                    if (is_fp) loops[inner].live_fp++;
                    else       loops[inner].live_int++;
                }
                if (hit >= 0) {
                    s_licm_node_h[i] = (int8_t)hit;
                    continue;
                }
            }
        }

        /* Kind 4: Induction-variable strength reduction for MUL(IV, invariant).
         *   For a unit-step induction variable iv (iv = iv + 1 written once in
         *   the loop) and a loop-invariant k:
         *     t = k * iv
         *   becomes
         *     preheader:  t = k * iv_entry
         *     loop:       <mul replaced by t>;  after iv = iv + 1: t = t + k
         *   t == k * iv holds at every point of the loop, so every use of the
         *   multiply sees the right value even if the IV write is conditional. */
        if (n->op == OP_MUL && !(n->flags & FLAG_FLOAT) &&
            getenv("CF_IV_SR") &&
            n->in0 != WIRE_NONE && n->in1 != WIRE_NONE) {
            uint8_t a_op = 0, a_fl = 0, b_op = 0, b_fl = 0;
            int32_t a_imm = 0, b_imm = 0;
            bool a_inv = licm_is_inv_leaf(n->in0, &loops[inner], core, first_wr, &a_op, &a_fl, &a_imm);
            bool b_inv = licm_is_inv_leaf(n->in1, &loops[inner], core, first_wr, &b_op, &b_fl, &b_imm);
            uint16_t iv_w = WIRE_NONE;
            uint8_t  k_op = 0, k_fl = 0;
            int32_t  k_imm = 0;
            if (a_inv && !b_inv)      { iv_w = n->in1; k_op = a_op; k_fl = a_fl; k_imm = a_imm; }
            else if (b_inv && !a_inv) { iv_w = n->in0; k_op = b_op; k_fl = b_fl; k_imm = b_imm; }
            if (iv_w != WIRE_NONE) {
                const Node *ivn = &g_cf.nodes[iv_w];
                int32_t iv_slot = -1;
                uint32_t iv_wr = UINT32_MAX;
                int n_wr = 0;
                bool step1 = false;
                if (ivn->op == OP_FFLOP_RD) iv_slot = ivn->imm;
                if (iv_slot >= 0 && iv_slot < MAX_LOCALS &&
                    licm_mask_has(loops[inner].wr_mask, iv_slot)) {
                    for (uint32_t q = loops[inner].hdr + 1; q < loops[inner].back; q++) {
                        const Node *qn = &g_cf.nodes[q];
                        if ((qn->flags & FLAG_DEAD) || qn->op != OP_FFLOP_WR || qn->imm != iv_slot) continue;
                        n_wr++;
                        iv_wr = q;
                        if (qn->in0 != WIRE_NONE) {
                            const Node *sv = &g_cf.nodes[qn->in0];
                            if (sv->op == OP_ADD_IMM && sv->imm == 1 && sv->in0 != WIRE_NONE &&
                                g_cf.nodes[sv->in0].op == OP_FFLOP_RD &&
                                g_cf.nodes[sv->in0].imm == iv_slot) {
                                step1 = true;
                            }
                        }
                    }
                }
                if (n_wr == 1 && step1) {
                    /* Every use must stay inside the loop: t is advanced with
                     * the IV, so a use after the exit would see the post-step
                     * value instead of the value the multiply produced. */
                    bool uses_in_loop = true;
                    for (uint32_t u = i + 1; u < end && uses_in_loop; u++) {
                        const Node *un = &g_cf.nodes[u];
                        if ((un->flags & FLAG_DEAD) ||
                            (un->in0 != i && un->in1 != i && un->in2 != i)) continue;
                        if (u <= loops[inner].hdr || u > loops[inner].back) uses_in_loop = false;
                    }
                    if (!uses_in_loop) continue;
                    int hit = -1;
                    for (int h = 0; h < n_hoists; h++) {
                        if (hoists[h].kind == 4 && hoists[h].pre_hdr == loops[inner].hdr &&
                            hoists[h].iv_slot == iv_slot &&
                            hoists[h].l0_op == k_op && hoists[h].l0_imm == k_imm) {
                            hit = h; break;
                        }
                    }
                    if (hit < 0 && n_hoists < 16 && core->num_locals < MAX_LOCALS &&
                        licm_budget_ok(&loops[inner], false)) {
                        hit = n_hoists++;
                        LicmHoist *hs = &hoists[hit];
                        memset(hs, 0, sizeof(*hs));
                        hs->kind     = 4;
                        hs->pre_hdr  = loops[inner].hdr;
                        hs->loop_idx = inner;
                        hs->l0_op    = k_op; hs->l0_fl = k_fl; hs->l0_imm = k_imm;
                        hs->iv_slot  = iv_slot;
                        hs->iv_wr    = iv_wr;
                        uint16_t sl  = cf_add_core_slot(core, (FlopSlot){0});
                        cf_flop_count(core, 0);
                        hs->h_slot   = sl;
                        for (int L = 0; L < n_loops; L++) {
                            if (loops[L].hdr >= loops[inner].hdr && loops[L].back <= loops[inner].back) {
                                loops[L].live_int++;
                            }
                        }
                    }
                    if (hit >= 0) {
                        s_licm_node_h[i] = (int8_t)hit;
                        continue;
                    }
                }
            }
        }

        /* Kind 5: loop-invariant constant used only inside the loop, hoisted
         * into a Flip-Flop slot so it is materialised once per loop instead of
         * reloaded at every use.  Same register-pressure budget as the other
         * kinds: hoisting a constant is only free if a register is free. */
        if (n->op == OP_CONST && getenv("CF_CONST_HOIST")) {
            bool is_fp = (n->flags & FLAG_FLOAT) != 0;
            bool uses_in_loop = true, any_use = false;
            for (uint32_t u = i + 1; u < end && uses_in_loop; u++) {
                const Node *un = &g_cf.nodes[u];
                if ((un->flags & FLAG_DEAD) ||
                    (un->in0 != i && un->in1 != i && un->in2 != i)) continue;
                any_use = true;
                if (u <= loops[inner].hdr || u > loops[inner].back) uses_in_loop = false;
            }
            int hit = -1;
            for (int h = 0; h < n_hoists; h++) {
                if (hoists[h].kind == 5 && hoists[h].pre_hdr == loops[inner].hdr &&
                    hoists[h].imm == n->imm && hoists[h].flags == n->flags) { hit = h; break; }
            }
            if (any_use && uses_in_loop && hit < 0 && n_hoists < 16 &&
                core->num_locals < MAX_LOCALS && licm_budget_ok(&loops[inner], is_fp)) {
                hit = n_hoists++;
                LicmHoist *hs = &hoists[hit];
                memset(hs, 0, sizeof(*hs));
                hs->kind     = 5;
                hs->pre_hdr  = loops[inner].hdr;
                hs->loop_idx = inner;
                hs->imm      = n->imm;
                hs->flags    = n->flags;
                uint16_t sl  = cf_add_core_slot(core, (FlopSlot){ .is_fp = is_fp ? 1 : 0,
                                                                 .is_f32 = (n->flags & FLAG_F32) ? 1 : 0 });
                cf_flop_count(core, is_fp ? 1 : 0);
                hs->h_slot   = sl;
                for (int L = 0; L < n_loops; L++) {
                    if (loops[L].hdr >= loops[inner].hdr && loops[L].back <= loops[inner].back) {
                        if (is_fp) loops[L].live_fp++;
                        else       loops[L].live_int++;
                    }
                }
            }
            if (hit >= 0) {
                s_licm_node_h[i] = (int8_t)hit;
                continue;
            }
        }

        /* Kind 2b: Loop-Invariant Multi-Insn Integer Constants */
        if (n->op == OP_CONST && !(n->flags & FLAG_FLOAT) &&
            (g_cf.consts[n->imm] < -65536LL || g_cf.consts[n->imm] > 65535LL)) {
            int target_L = inner;
            for (int L = 0; L < n_loops; L++) {
                if (i > loops[L].hdr && i < loops[L].back &&
                    (loops[L].back - loops[L].hdr) > (loops[target_L].back - loops[target_L].hdr)) {
                    target_L = L;
                }
            }
            int hit = -1;
            for (int h = 0; h < n_hoists; h++) {
                if (hoists[h].kind == 2 && hoists[h].pre_hdr == loops[target_L].hdr &&
                    hoists[h].op == OP_CONST && hoists[h].imm == n->imm) {
                    hit = h; break;
                }
            }
            if (hit < 0 && n_hoists < 16 && core->num_locals < MAX_LOCALS &&
                licm_budget_ok(&loops[target_L], false)) {
                hit = n_hoists++;
                LicmHoist *hs = &hoists[hit];
                memset(hs, 0, sizeof(*hs));
                hs->kind     = 2;
                hs->op       = OP_CONST;
                hs->flags    = n->flags;
                hs->imm      = n->imm;
                hs->pre_hdr  = loops[target_L].hdr;
                hs->loop_idx = target_L;
                uint16_t sl  = cf_add_core_slot(core, (FlopSlot){0});
                cf_flop_count(core, false);
                hs->h_slot   = sl;
                for (int L = 0; L < n_loops; L++) {
                    if (loops[L].hdr >= loops[target_L].hdr && loops[L].back <= loops[target_L].back) {
                        loops[L].live_int++;
                    }
                }
            }
            if (hit >= 0) {
                s_licm_node_h[i] = (int8_t)hit;
                continue;
            }
        }

        /* Kind 2: Pure Loop-Invariant Computation (ALU/FP on invariant leaf inputs) */
        if (n->op == OP_MUL || n->op == OP_FMUL || n->op == OP_FDIV || n->op == OP_FSQRT ||
            n->op == OP_FADD || n->op == OP_FSUB || n->op == OP_SHL_IMM ||
            n->op == OP_ASR_IMM || n->op == OP_LSR_IMM || n->op == OP_DSP_ADD_SHL ||
            n->op == OP_ITOF || n->op == OP_UTOF) {
            uint8_t l0_op = 0, l0_fl = 0, l1_op = 0, l1_fl = 0;
            int32_t l0_imm = 0, l1_imm = 0;
            bool ok0 = licm_is_inv_leaf(n->in0, &loops[inner], core, first_wr, &l0_op, &l0_fl, &l0_imm);
            bool ok1 = (n->in1 == WIRE_NONE) ||
                       licm_is_inv_leaf(n->in1, &loops[inner], core, first_wr, &l1_op, &l1_fl, &l1_imm);
            if (ok0 && ok1 && (l0_op == OP_FFLOP_RD || l1_op == OP_FFLOP_RD)) {
                int target_L = inner;
                for (int L = 0; L < n_loops; L++) {
                    if (i > loops[L].hdr && i < loops[L].back &&
                        (loops[L].back - loops[L].hdr) > (loops[target_L].back - loops[target_L].hdr)) {
                        uint8_t t0 = 0, t0f = 0, t1 = 0, t1f = 0; int32_t t0i = 0, t1i = 0;
                        bool o0 = licm_is_inv_leaf(n->in0, &loops[L], core, first_wr, &t0, &t0f, &t0i);
                        bool o1 = (n->in1 == WIRE_NONE) ||
                                  licm_is_inv_leaf(n->in1, &loops[L], core, first_wr, &t1, &t1f, &t1i);
                        if (o0 && o1) target_L = L;
                    }
                }
                bool is_fp = (n->flags & FLAG_FLOAT) != 0;
                int hit = -1;
                for (int h = 0; h < n_hoists; h++) {
                    if (hoists[h].kind == 2 && hoists[h].pre_hdr == loops[target_L].hdr &&
                        hoists[h].op == n->op && hoists[h].aux == n->aux && hoists[h].imm == n->imm &&
                        hoists[h].l0_op == l0_op && hoists[h].l0_imm == l0_imm &&
                        hoists[h].l1_op == l1_op && hoists[h].l1_imm == l1_imm) {
                        hit = h; break;
                    }
                }
                if (hit < 0 && n_hoists < 16 && core->num_locals < MAX_LOCALS &&
                    licm_budget_ok(&loops[target_L], is_fp)) {
                    hit = n_hoists++;
                    LicmHoist *hs = &hoists[hit];
                    memset(hs, 0, sizeof(*hs));
                    hs->kind     = 2;
                    hs->op       = n->op;
                    hs->aux      = n->aux;
                    hs->flags    = n->flags;
                    hs->imm      = n->imm;
                    hs->pre_hdr  = loops[target_L].hdr;
                    hs->loop_idx = target_L;
                    hs->l0_op    = l0_op; hs->l0_fl = l0_fl; hs->l0_imm = l0_imm;
                    hs->l1_op    = (n->in1 == WIRE_NONE) ? 0 : l1_op;
                    hs->l1_fl    = l1_fl; hs->l1_imm = l1_imm;
                    uint16_t sl = cf_add_core_slot(core, (FlopSlot){
                        .is_fp = is_fp, .is_f32 = (n->flags & FLAG_F32) != 0,
                    });
                    cf_flop_count(core, is_fp);
                    hs->h_slot = sl;
                    for (int L = 0; L < n_loops; L++) {
                        if (loops[L].hdr >= loops[target_L].hdr && loops[L].back <= loops[target_L].back) {
                            if (is_fp) loops[L].live_fp++;
                            else       loops[L].live_int++;
                        }
                    }
                }
                if (hit >= 0) {
                    s_licm_node_h[i] = (int8_t)hit;
                }
            }
        }
    }

    if (n_hoists == 0) return false;
    uint32_t est = (end - start) + (uint32_t)n_hoists * 12 + 32;
    if (est >= INLINE_BUF_CAP || g_cf.node_count + est >= MAX_NODES) return false;

    uint32_t out_cnt = 0;
    for (uint32_t i = start; i < end; i++) {
        /* Emit preheader computations right before L_hdr */
        for (int h = 0; h < n_hoists; h++) {
            if (hoists[h].pre_hdr == i) {
                const LicmHoist *hs = &hoists[h];
                if (hs->kind == 4) {
                    uint16_t kv = inl_emit(&out_cnt, hs->l0_op,
                                           hs->l0_fl & (FLAG_PURE | FLAG_FLOAT | FLAG_F32 | FLAG_NONNEG),
                                           0, WIRE_NONE, WIRE_NONE, WIRE_NONE, hs->l0_imm);
                    uint16_t ivv = inl_emit(&out_cnt, OP_FFLOP_RD, FLAG_PURE, 0,
                                            WIRE_NONE, WIRE_NONE, WIRE_NONE, hs->iv_slot);
                    uint16_t mv = inl_emit(&out_cnt, OP_MUL, FLAG_PURE, 0, kv, ivv, WIRE_NONE, 0);
                    inl_emit(&out_cnt, OP_FFLOP_WR, 0, 0, mv, WIRE_NONE, WIRE_NONE, (int32_t)hs->h_slot);
                    continue;
                }
                if (hs->kind == 5) {
                    uint16_t wr_val = inl_emit(&out_cnt, OP_CONST,
                                               hs->flags & (FLAG_PURE | FLAG_NONNEG | FLAG_FLOAT | FLAG_F32),
                                               0, WIRE_NONE, WIRE_NONE, WIRE_NONE, hs->imm);
                    inl_emit(&out_cnt, OP_FFLOP_WR, hs->flags & (FLAG_FLOAT | FLAG_F32), 0,
                             wr_val, WIRE_NONE, WIRE_NONE, (int32_t)hs->h_slot);
                    continue;
                }
                if (hs->kind == 2 && hs->op == OP_CONST) {
                    uint16_t wr_val = inl_emit(&out_cnt, OP_CONST, hs->flags & (FLAG_PURE | FLAG_NONNEG),
                                               0, WIRE_NONE, WIRE_NONE, WIRE_NONE, hs->imm);
                    inl_emit(&out_cnt, OP_FFLOP_WR, 0, 0, wr_val, WIRE_NONE, WIRE_NONE, (int32_t)hs->h_slot);
                    continue;
                }
                uint16_t w0 = inl_emit(&out_cnt, hs->l0_op, hs->l0_fl & (FLAG_PURE | FLAG_FLOAT | FLAG_F32 | FLAG_NONNEG),
                                       0, WIRE_NONE, WIRE_NONE, WIRE_NONE, hs->l0_imm);
                uint16_t w1 = WIRE_NONE;
                if (hs->l1_op != 0) {
                    w1 = inl_emit(&out_cnt, hs->l1_op, hs->l1_fl & (FLAG_PURE | FLAG_FLOAT | FLAG_F32 | FLAG_NONNEG),
                                  0, WIRE_NONE, WIRE_NONE, WIRE_NONE, hs->l1_imm);
                }
                uint16_t wr_val = WIRE_NONE;
                if (hs->kind == 1) {
                    if (hs->aux > 0) {
                        wr_val = inl_emit(&out_cnt, OP_DSP_ADD_SHL, FLAG_PURE, hs->aux, w0, w1, WIRE_NONE, 0);
                    } else {
                        wr_val = inl_emit(&out_cnt, OP_ADD, FLAG_PURE, 0, w0, w1, WIRE_NONE, 0);
                    }
                    inl_emit(&out_cnt, OP_FFLOP_WR, 0, 0, wr_val, WIRE_NONE, WIRE_NONE, (int32_t)hs->h_slot);
                } else {
                    wr_val = inl_emit(&out_cnt, hs->op, hs->flags & (FLAG_PURE | FLAG_FLOAT | FLAG_F32 | FLAG_NONNEG),
                                      hs->aux, w0, w1, WIRE_NONE, hs->imm);
                    inl_emit(&out_cnt, OP_FFLOP_WR, hs->flags & (FLAG_FLOAT | FLAG_F32), 0,
                             wr_val, WIRE_NONE, WIRE_NONE, (int32_t)hs->h_slot);
                }
            }
        }

        Node n = g_cf.nodes[i];
        if (n.flags & FLAG_DEAD) { s_caller_map[i] = WIRE_NONE; continue; }

        int8_t hi = s_licm_node_h[i];
        if (hi >= 0) {
            const LicmHoist *hs = &hoists[hi];
            if (hs->kind == 4) {
                uint16_t wrd = inl_emit(&out_cnt, OP_FFLOP_RD, FLAG_PURE, 0,
                                        WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)hs->h_slot);
                s_caller_map[i] = wrd;
                g_cf.stat_const_fold++;
                continue;
            }
            if (hs->kind == 1) {
                uint16_t wptr = inl_emit(&out_cnt, OP_FFLOP_RD, FLAG_PURE, 0,
                                         WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)hs->h_slot);
                n.in0 = wptr;
                if (s_licm_var_idx[i] != WIRE_NONE) {
                    n.in1 = s_caller_map[s_licm_var_idx[i]];
                } else {
                    n.in1 = WIRE_NONE;
                    n.imm = s_licm_imm_off[i];
                }
                if (n.in2 != WIRE_NONE) n.in2 = s_caller_map[n.in2];
                n.reg = REG_NONE;
                s_caller_map[i] = (uint16_t)out_cnt;
                s_inl_buf[out_cnt++] = n;
                g_cf.stat_const_fold++;
                continue;
            } else {
                uint8_t rfl = FLAG_PURE | (hs->flags & (FLAG_FLOAT | FLAG_F32));
                uint16_t wrd = inl_emit(&out_cnt, OP_FFLOP_RD, rfl, 0,
                                        WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)hs->h_slot);
                s_caller_map[i] = wrd;
                g_cf.stat_const_fold++;
                continue;
            }
        }

        if (n.in0 != WIRE_NONE) n.in0 = s_caller_map[n.in0];
        if (n.in1 != WIRE_NONE) n.in1 = s_caller_map[n.in1];
        if (n.in2 != WIRE_NONE) n.in2 = s_caller_map[n.in2];
        n.reg = REG_NONE;
        if (out_cnt >= INLINE_BUF_CAP) return false;
        s_caller_map[i] = (uint16_t)out_cnt;
        s_inl_buf[out_cnt++] = n;

        /* Kind 4: advance the strength-reduced IV right after the real IV
         * write so the invariant t == k * iv is preserved at every point. */
        if (n.op == OP_FFLOP_WR) {
            for (int h = 0; h < n_hoists; h++) {
                const LicmHoist *hs = &hoists[h];
                if (hs->kind != 4 || hs->iv_wr != i) continue;
                uint16_t tr = inl_emit(&out_cnt, OP_FFLOP_RD, FLAG_PURE, 0,
                                       WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)hs->h_slot);
                uint16_t kv = inl_emit(&out_cnt, hs->l0_op,
                                       hs->l0_fl & (FLAG_PURE | FLAG_FLOAT | FLAG_F32 | FLAG_NONNEG),
                                       0, WIRE_NONE, WIRE_NONE, WIRE_NONE, hs->l0_imm);
                uint16_t av = inl_emit(&out_cnt, OP_ADD, FLAG_PURE, 0, tr, kv, WIRE_NONE, 0);
                inl_emit(&out_cnt, OP_FFLOP_WR, 0, 0, av, WIRE_NONE, WIRE_NONE, (int32_t)hs->h_slot);
            }
        }
    }

    if (g_cf.node_count + out_cnt >= MAX_NODES) return false;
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
    return true;
}

