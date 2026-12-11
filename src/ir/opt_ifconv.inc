/* ============================================================================
 * Pass 4a: General Netlist Branchless If-Conversion (Diamond -> OP_MUX)
 * Converts short straight-line if/else diamonds (including symmetric conditional
 * array stores like `if (a[i] <= a[j]) tmp[k++] = a[i++]; else tmp[k++] = a[j++];`)
 * into branchless OP_MUX / conditional-increment instructions, eliminating
 * unpredictable branch mispredictions and redundant loads!
 * ============================================================================ */
static CF_SCRATCH(uint32_t, s_opt_loop_end, MAX_NODES);
static CF_SCRATCH(uint8_t, s_opt_skip_node, MAX_NODES);
static CF_SCRATCH(uint16_t, s_ifc_subst, MAX_NODES);
static CF_SCRATCH(uint16_t, s_ifc_arm_map, MAX_NODES);

static uint16_t inl_emit(uint32_t *out_cnt, uint8_t op, uint8_t flags, uint8_t aux,
                         uint16_t in0, uint16_t in1, uint16_t in2, int32_t imm) {
    Node nd;
    memset(&nd, 0, sizeof(nd));
    nd.op    = op;
    nd.flags = flags;
    nd.aux   = aux;
    nd.reg   = REG_NONE;
    nd.in0   = in0;
    nd.in1   = in1;
    nd.in2   = in2;
    nd.imm   = imm;
    uint16_t id = (uint16_t)(*out_cnt);
    s_inl_buf[(*out_cnt)++] = nd;
    return id;
}

static bool pass_if_convert(IPCore *core) {
    if (g_cf.cli_flags & CLI_VERILOG) return false;
    if (g_cf_pgo_gen_path[0]) return false;
    if (ty_is_quad(core->ret_type)) return false;
    /* RV64IMAFD has no csel: a branchless select costs 5 instructions
     * (mask build + xor/and/xor) and forces both arms to be evaluated, whereas
     * a real branch costs 2-3 and executes only one arm. GCC and Clang also
     * branch here on RISC-V, so keep control flow intact for that target. */
    if (g_cf.target_arch == ARCH_RV64) return false;
    /* Xtensa has MOVNEZ/MOVEQZ, but the first backend keeps branches so the
     * emitter does not have to cover OP_MUX yet. */
    if (g_cf.target_arch == ARCH_XTENSA) return false;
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
    for (uint32_t i = start; i < end; i++) {
        const Node *n = &g_cf.nodes[i];
        if (!(n->flags & FLAG_DEAD) && is_opt_branch(n->op)) {
            s_opt_lbl_uses[n->imm]++;
        }
    }

    uint16_t pl_wire[16];
    int16_t  pl_base[16], pl_idx[16];
    int32_t  pl_imm[16];
    uint8_t  pl_aux[16];
    int      pl_cnt = 0;

    uint32_t out_cnt = 0;
    bool     did_any = false;
    uint32_t br_ord  = 0;

    for (uint32_t i = start; i < end; i++) {
        Node n = g_cf.nodes[i];
        if (n.flags & FLAG_DEAD) { s_caller_map[i] = WIRE_NONE; continue; }

        /* Try early-return or diamond if-conversion at conditional branch `i` */
        bool is_cond_br = (n.op == OP_BR_CMP || n.op == OP_BR_CMP_IMM || n.op == OP_BR_FCMP ||
                           n.op == OP_BRZ || n.op == OP_BRNZ);
        uint32_t cur_br_ord = is_cond_br ? br_ord++ : 0;
        if (is_cond_br && out_cnt + 96 < INLINE_BUF_CAP) {
            uint64_t pgo_tk = 0, pgo_nt = 0;
            double br_H = -1.0;
            if (cf_pgo_get_branch(core->name, cur_br_ord, &pgo_tk, &pgo_nt)) {
                br_H = cf_branch_entropy(pgo_tk, pgo_nt);
            }
            /* Low-entropy (highly biased) branch: hardware predictor is ~0 cycles;
             * veto if-conversion to avoid speculative execution and register pressure. */
            bool pgo_veto = (br_H >= 0.0 && br_H < 0.20);
            bool pgo_high = (br_H >= 0.70);
            uint32_t max_ret_cnt  = pgo_high ? 20u : 12u;
            uint32_t max_arm_cnt  = pgo_high ? 40u : 24u;
            uint32_t max_tot_cnt  = pgo_high ? 56u : 32u;
            int      max_wr_slots = pgo_high ? 8   : 4;
            uint32_t else_lbl = (uint32_t)n.imm;
            uint32_t else_pos = s_opt_lbl_pos[else_lbl];
            if (!pgo_veto && else_pos > i + 1 && else_pos < end && s_opt_lbl_uses[else_lbl] == 1) {
                int32_t jmp_pos = -1;
                for (int32_t k = (int32_t)else_pos - 1; k > (int32_t)i; k--) {
                    if (!(g_cf.nodes[k].flags & FLAG_DEAD)) { jmp_pos = k; break; }
                }
                /* Case A: Early-return guard `if (cond) return v0; return v1;` -> `return OP_MUX(v0, v1, cond)` */
                if (jmp_pos > (int32_t)i && g_cf.nodes[jmp_pos].op == OP_RET &&
                    g_cf.nodes[jmp_pos].in0 != WIRE_NONE) {
                    int32_t ret1_pos = -1;
                    bool ok_ret = true;
                    uint32_t cnt0 = 0, cnt1 = 0;
                    for (uint32_t k = i + 1; k < (uint32_t)jmp_pos && ok_ret; k++) {
                        const Node *kn = &g_cf.nodes[k];
                        if (kn->flags & FLAG_DEAD) continue;
                        if (++cnt0 > max_ret_cnt) { ok_ret = false; break; }
                        uint8_t kop = kn->op;
                        if (kop == OP_LABEL || is_opt_branch(kop) || kop == OP_FFLOP_WR ||
                            kop == OP_MEM_LD || kop == OP_MEM_ST || kop == OP_RET || kop == OP_ARG ||
                            kop == OP_CORE_CALL || kop == OP_CORE_TAIL || kop == OP_EXTERN_CALL || kop == OP_CALL_IND ||
                            kop == OP_SDIV || kop == OP_SMOD || kop == OP_UDIV || kop == OP_UMOD || kop == OP_FDIV ||
                            kop == OP_POKE8 || kop == OP_POKE32 || kop == OP_POKE64 ||
                            kop == OP_OUTB || kop == OP_OUTW || kop == OP_WFI || kop == OP_POWEROFF ||
                            kop == OP_MEM_BLOCK || kop == OP_TLS_ADDR || cf_op_is_atomic(kop) ||
                            cf_op_is_inline_asm(kop)) {
                            ok_ret = false;
                        }
                    }
                    for (uint32_t k = else_pos + 1; k < end && ok_ret; k++) {
                        const Node *kn = &g_cf.nodes[k];
                        if (kn->flags & FLAG_DEAD) continue;
                        if (kn->op == OP_RET) { ret1_pos = (int32_t)k; break; }
                        if (++cnt1 > 12) { ok_ret = false; break; }
                        uint8_t kop = kn->op;
                        if (kop == OP_LABEL || is_opt_branch(kop) || kop == OP_FFLOP_WR ||
                            kop == OP_MEM_LD || kop == OP_MEM_ST || kop == OP_ARG ||
                            kop == OP_CORE_CALL || kop == OP_CORE_TAIL || kop == OP_EXTERN_CALL || kop == OP_CALL_IND ||
                            kop == OP_SDIV || kop == OP_SMOD || kop == OP_UDIV || kop == OP_UMOD || kop == OP_FDIV ||
                            kop == OP_POKE8 || kop == OP_POKE32 || kop == OP_POKE64 ||
                            kop == OP_OUTB || kop == OP_OUTW || kop == OP_WFI || kop == OP_POWEROFF ||
                            kop == OP_MEM_BLOCK || kop == OP_TLS_ADDR || cf_op_is_atomic(kop) ||
                            cf_op_is_inline_asm(kop)) {
                            ok_ret = false;
                        }
                    }
                    if (ok_ret && ret1_pos > (int32_t)else_pos &&
                        g_cf.nodes[ret1_pos].in0 != WIRE_NONE &&
                        (g_cf.nodes[jmp_pos].flags & (FLAG_FLOAT | FLAG_F32)) ==
                        (g_cf.nodes[ret1_pos].flags & (FLAG_FLOAT | FLAG_F32))) {
                        for (uint32_t u = (uint32_t)ret1_pos + 1; ok_ret && u < end; u++) {
                            const Node *un = &g_cf.nodes[u];
                            if (un->flags & FLAG_DEAD) continue;
                            if ((un->in0 != WIRE_NONE && un->in0 > i && un->in0 <= (uint32_t)ret1_pos) ||
                                (un->in1 != WIRE_NONE && un->in1 > i && un->in1 <= (uint32_t)ret1_pos) ||
                                (un->in2 != WIRE_NONE && un->in2 > i && un->in2 <= (uint32_t)ret1_pos)) {
                                ok_ret = false;
                            }
                        }
                        if (ok_ret) {
                            did_any = true;
                            uint16_t cond_w = WIRE_NONE;
                            if (n.op == OP_BR_CMP) {
                                cond_w = inl_emit(&out_cnt, OP_CMP, FLAG_PURE | FLAG_BOOL,
                                                  invert_cc(n.aux), s_caller_map[n.in0], s_caller_map[n.in1],
                                                  WIRE_NONE, 0);
                            } else if (n.op == OP_BR_CMP_IMM) {
                                cond_w = inl_emit(&out_cnt, OP_CMP_IMM, FLAG_PURE | FLAG_BOOL,
                                                  invert_cc(n.aux), s_caller_map[n.in0], WIRE_NONE,
                                                  WIRE_NONE, (int32_t)(uint16_t)n.next);
                            } else if (n.op == OP_BR_FCMP) {
                                cond_w = inl_emit(&out_cnt, OP_FCMP, FLAG_PURE | FLAG_BOOL | (n.flags & FLAG_F32),
                                                  invert_cc(n.aux), s_caller_map[n.in0], s_caller_map[n.in1],
                                                  WIRE_NONE, 0);
                            } else if (n.op == OP_BRZ) {
                                uint16_t ci = s_caller_map[n.in0];
                                if (s_inl_buf[ci].flags & FLAG_BOOL) cond_w = ci;
                                else cond_w = inl_emit(&out_cnt, OP_CMP_IMM, FLAG_PURE | FLAG_BOOL,
                                                       CC_NE, ci, WIRE_NONE, WIRE_NONE, 0);
                            } else {
                                cond_w = inl_emit(&out_cnt, OP_CMP_IMM, FLAG_PURE | FLAG_BOOL,
                                                  CC_EQ, s_caller_map[n.in0], WIRE_NONE, WIRE_NONE, 0);
                            }
                            for (uint32_t k = i + 1; k < (uint32_t)jmp_pos; k++) {
                                Node kn = g_cf.nodes[k];
                                if (kn.flags & FLAG_DEAD) { s_ifc_arm_map[k] = WIRE_NONE; continue; }
                                if (kn.in0 != WIRE_NONE) kn.in0 = (kn.in0 > i) ? s_ifc_arm_map[kn.in0] : s_caller_map[kn.in0];
                                if (kn.in1 != WIRE_NONE) kn.in1 = (kn.in1 > i) ? s_ifc_arm_map[kn.in1] : s_caller_map[kn.in1];
                                if (kn.in2 != WIRE_NONE) kn.in2 = (kn.in2 > i) ? s_ifc_arm_map[kn.in2] : s_caller_map[kn.in2];
                                kn.reg = REG_NONE;
                                s_ifc_arm_map[k] = (uint16_t)out_cnt;
                                s_inl_buf[out_cnt++] = kn;
                            }
                            for (uint32_t k = else_pos + 1; k < (uint32_t)ret1_pos; k++) {
                                Node kn = g_cf.nodes[k];
                                if (kn.flags & FLAG_DEAD) { s_ifc_arm_map[k] = WIRE_NONE; continue; }
                                if (kn.in0 != WIRE_NONE) kn.in0 = (kn.in0 > i) ? s_ifc_arm_map[kn.in0] : s_caller_map[kn.in0];
                                if (kn.in1 != WIRE_NONE) kn.in1 = (kn.in1 > i) ? s_ifc_arm_map[kn.in1] : s_caller_map[kn.in1];
                                if (kn.in2 != WIRE_NONE) kn.in2 = (kn.in2 > i) ? s_ifc_arm_map[kn.in2] : s_caller_map[kn.in2];
                                kn.reg = REG_NONE;
                                s_ifc_arm_map[k] = (uint16_t)out_cnt;
                                s_inl_buf[out_cnt++] = kn;
                            }
                            uint16_t v0 = g_cf.nodes[jmp_pos].in0;
                            uint16_t v1 = g_cf.nodes[ret1_pos].in0;
                            uint16_t mv0 = (v0 > i) ? s_ifc_arm_map[v0] : s_caller_map[v0];
                            uint16_t mv1 = (v1 > i) ? s_ifc_arm_map[v1] : s_caller_map[v1];
                            uint8_t rfl = g_cf.nodes[jmp_pos].flags & (FLAG_FLOAT | FLAG_F32);
                            uint16_t res_w = inl_emit(&out_cnt, OP_MUX, FLAG_PURE | rfl, 0, mv0, mv1, cond_w, 0);
                            inl_emit(&out_cnt, OP_RET, rfl, 0, res_w, WIRE_NONE, WIRE_NONE, 0);
                            g_cf.stat_mux_gates++;
                            pl_cnt = 0;
                            i = (uint32_t)ret1_pos;
                            continue;
                        }
                    }
                }
                /* Case B: Straight-line if/else diamond OR short single-arm if (triangle) */
                bool is_diamond = (jmp_pos > (int32_t)i && g_cf.nodes[jmp_pos].op == OP_JMP);
                bool is_tri     = (!is_diamond && jmp_pos > (int32_t)i && g_cf.nodes[jmp_pos].op != OP_RET);
                if (is_diamond || is_tri) {
                    uint32_t join_pos = is_diamond ? s_opt_lbl_pos[(uint32_t)g_cf.nodes[jmp_pos].imm] : else_pos;
                    if ((is_diamond && join_pos > else_pos && join_pos < end) || is_tri) {
                        /* Validate both arms: straight-line, pure + pre-loaded MEM_LD + matching MEM_ST */
                        bool ok = true;
                        uint32_t arm_s[2] = { i + 1, is_diamond ? else_pos + 1 : else_pos };
                        uint32_t arm_e[2] = { is_diamond ? (uint32_t)jmp_pos : else_pos, join_pos };

                        typedef struct {
                            int16_t base_sl, idx_sl;
                            int32_t imm;
                            uint8_t aux;
                            uint16_t base_w, idx_w, val_w;
                        } ArmStore;
                        ArmStore arm_st[2][2];
                        int      arm_nst[2] = { 0, 0 };
                        uint8_t  arm_wr[2][MAX_LOCALS];
                        uint32_t arm_cnt[2] = { 0, 0 };
                        memset(arm_wr, 0, sizeof(arm_wr));

                        for (int a = 0; a < 2 && ok; a++) {
                            for (uint32_t k = arm_s[a]; k < arm_e[a]; k++) {
                                const Node *kn = &g_cf.nodes[k];
                                if (kn->flags & FLAG_DEAD) continue;
                                arm_cnt[a]++;
                                if (arm_cnt[a] > max_arm_cnt) { ok = false; break; }
                                uint8_t kop = kn->op;
                                if (kop == OP_LABEL || is_opt_branch(kop) ||
                                    kop == OP_CORE_CALL || kop == OP_CORE_TAIL ||
                                    kop == OP_EXTERN_CALL || kop == OP_CALL_IND || kop == OP_RET || kop == OP_ARG ||
                                    kop == OP_SDIV || kop == OP_SMOD || kop == OP_UDIV ||
                                    kop == OP_UMOD || kop == OP_FDIV ||
                                    kop == OP_POKE8 || kop == OP_POKE32 || kop == OP_POKE64 ||
                                    kop == OP_OUTB || kop == OP_OUTW || kop == OP_WFI || kop == OP_POWEROFF ||
                                    kop == OP_MEM_BLOCK || kop == OP_TLS_ADDR || cf_op_is_atomic(kop) ||
                                    cf_op_is_inline_asm(kop)) {
                                    ok = false; break;
                                }
                                s_ifc_subst[k] = WIRE_NONE;
                                if (kop == OP_MEM_LD) {
                                    if (kn->in0 == WIRE_NONE || g_cf.nodes[kn->in0].op != OP_FFLOP_RD ||
                                        (kn->in1 != WIRE_NONE && g_cf.nodes[kn->in1].op != OP_FFLOP_RD)) {
                                        ok = false; break;
                                    }
                                    int16_t bs = (int16_t)g_cf.nodes[kn->in0].imm;
                                    int16_t is = (kn->in1 == WIRE_NONE) ? -1 : (int16_t)g_cf.nodes[kn->in1].imm;
                                    if (arm_wr[a][bs] || (is >= 0 && arm_wr[a][is])) { ok = false; break; }
                                    int hit = -1;
                                    for (int p = 0; p < pl_cnt; p++) {
                                        if (pl_base[p] == bs && pl_idx[p] == is &&
                                            pl_imm[p] == kn->imm && pl_aux[p] == kn->aux) {
                                            hit = p; break;
                                        }
                                    }
                                    if (hit < 0) {
                                        /* Also safe to speculate if join_pos unconditionally stores
                                         * to the exact same (bs, is, imm, aux) address right after. */
                                        bool post_st = false;
                                        int scan = 0;
                                        for (uint32_t j = join_pos + 1; j < end && scan < 8; j++) {
                                            const Node *jn = &g_cf.nodes[j];
                                            if (jn->flags & FLAG_DEAD) continue;
                                            scan++;
                                            uint8_t jop = jn->op;
                                            if (jop == OP_LABEL || is_opt_branch(jop) || jop == OP_RET ||
                                                jop == OP_CORE_CALL || jop == OP_CORE_TAIL ||
                                                jop == OP_EXTERN_CALL || jop == OP_CALL_IND) break;
                                            if (jop == OP_FFLOP_WR && (jn->imm == bs || jn->imm == is)) break;
                                            if (jop == OP_MEM_ST && jn->imm == kn->imm && jn->aux == kn->aux &&
                                                jn->in0 != WIRE_NONE && g_cf.nodes[jn->in0].op == OP_FFLOP_RD &&
                                                (int16_t)g_cf.nodes[jn->in0].imm == bs &&
                                                ((is < 0 && jn->in1 == WIRE_NONE) ||
                                                 (is >= 0 && jn->in1 != WIRE_NONE &&
                                                  g_cf.nodes[jn->in1].op == OP_FFLOP_RD &&
                                                  (int16_t)g_cf.nodes[jn->in1].imm == is))) {
                                                post_st = true;
                                                break;
                                            }
                                        }
                                        if (!post_st) { ok = false; break; }
                                    } else {
                                        s_ifc_subst[k] = pl_wire[hit];
                                    }
                                } else if (kop == OP_MEM_ST) {
                                    if (arm_nst[a] >= 2 || kn->in0 == WIRE_NONE ||
                                        g_cf.nodes[kn->in0].op != OP_FFLOP_RD ||
                                        (kn->in1 != WIRE_NONE && g_cf.nodes[kn->in1].op != OP_FFLOP_RD)) {
                                        ok = false; break;
                                    }
                                    int16_t bs = (int16_t)g_cf.nodes[kn->in0].imm;
                                    int16_t is = (kn->in1 == WIRE_NONE) ? -1 : (int16_t)g_cf.nodes[kn->in1].imm;
                                    if (arm_wr[a][bs] || (is >= 0 && arm_wr[a][is])) { ok = false; break; }
                                    ArmStore *st = &arm_st[a][arm_nst[a]++];
                                    st->base_sl = bs; st->idx_sl = is;
                                    st->imm = kn->imm; st->aux = kn->aux;
                                    st->base_w = kn->in0; st->idx_w = kn->in1; st->val_w = kn->in2;
                                } else if (kop == OP_FFLOP_WR) {
                                    arm_wr[a][kn->imm] = 1;
                                }
                            }
                        }

                        if (ok && arm_nst[0] == arm_nst[1] && (arm_cnt[0] + arm_cnt[1]) <= max_tot_cnt) {
                            for (int s = 0; s < arm_nst[0]; s++) {
                                if (arm_st[0][s].base_sl != arm_st[1][s].base_sl ||
                                    arm_st[0][s].idx_sl  != arm_st[1][s].idx_sl  ||
                                    arm_st[0][s].imm     != arm_st[1][s].imm     ||
                                    arm_st[0][s].aux     != arm_st[1][s].aux) {
                                    ok = false; break;
                                }
                            }
                        } else {
                            ok = false;
                        }

                        /* Ensure no node outside [i+1..join_pos) references wires inside the diamond */
                        for (uint32_t u = join_pos; ok && u < end; u++) {
                            const Node *un = &g_cf.nodes[u];
                            if (un->flags & FLAG_DEAD) continue;
                            if ((un->in0 != WIRE_NONE && un->in0 > i && un->in0 < join_pos) ||
                                (un->in1 != WIRE_NONE && un->in1 > i && un->in1 < join_pos) ||
                                (un->in2 != WIRE_NONE && un->in2 > i && un->in2 < join_pos)) {
                                ok = false;
                            }
                        }

                        /* Count total distinct Flip-Flops written; avoid over-converting huge state blocks */
                        int n_wr_slots = 0;
                        for (uint16_t sl = 0; ok && sl < core->num_locals; sl++) {
                            if (arm_wr[0][sl] || arm_wr[1][sl]) n_wr_slots++;
                        }
                        if (ok && n_wr_slots > max_wr_slots && arm_nst[0] == 0) ok = false;
                        if (ok && is_tri && (arm_cnt[0] > (pgo_high ? 12u : 8u) || n_wr_slots == 0 || n_wr_slots > (pgo_high ? 4 : 2))) ok = false;

                        if (ok) {
                            did_any = true;
                            /* 1. Compute boolean `cond` (1 when THEN executes, 0 when ELSE executes) */
                            uint16_t cond_w = WIRE_NONE;
                            if (n.op == OP_BR_CMP) {
                                cond_w = inl_emit(&out_cnt, OP_CMP, FLAG_PURE | FLAG_BOOL,
                                                  invert_cc(n.aux), s_caller_map[n.in0], s_caller_map[n.in1],
                                                  WIRE_NONE, 0);
                            } else if (n.op == OP_BR_CMP_IMM) {
                                cond_w = inl_emit(&out_cnt, OP_CMP_IMM, FLAG_PURE | FLAG_BOOL,
                                                  invert_cc(n.aux), s_caller_map[n.in0], WIRE_NONE,
                                                  WIRE_NONE, (int32_t)(uint16_t)n.next);
                            } else if (n.op == OP_BR_FCMP) {
                                cond_w = inl_emit(&out_cnt, OP_FCMP, FLAG_PURE | FLAG_BOOL | (n.flags & FLAG_F32),
                                                  invert_cc(n.aux), s_caller_map[n.in0], s_caller_map[n.in1],
                                                  WIRE_NONE, 0);
                            } else if (n.op == OP_BRZ) {
                                uint16_t ci = s_caller_map[n.in0];
                                if (s_inl_buf[ci].flags & FLAG_BOOL) cond_w = ci;
                                else cond_w = inl_emit(&out_cnt, OP_CMP_IMM, FLAG_PURE | FLAG_BOOL,
                                                       CC_NE, ci, WIRE_NONE, WIRE_NONE, 0);
                            } else { /* OP_BRNZ */
                                cond_w = inl_emit(&out_cnt, OP_CMP_IMM, FLAG_PURE | FLAG_BOOL,
                                                  CC_EQ, s_caller_map[n.in0], WIRE_NONE, WIRE_NONE, 0);
                            }

                            /* 2. Clone pure computations of both arms independently */
                            uint16_t arm_final[2][MAX_LOCALS];
                            uint8_t  arm_is_add[2][MAX_LOCALS];
                            int32_t  arm_add_c[2][MAX_LOCALS];
                            uint16_t st_base_m[2][2], st_idx_m[2][2], st_val_m[2][2];
                            memset(arm_is_add, 0, sizeof(arm_is_add));

                            for (int a = 0; a < 2; a++) {
                                for (uint16_t sl = 0; sl < core->num_locals; sl++) arm_final[a][sl] = WIRE_NONE;
                                int st_i = 0;
                                for (uint32_t k = arm_s[a]; k < arm_e[a]; k++) {
                                    Node kn = g_cf.nodes[k];
                                    if (kn.flags & FLAG_DEAD) { s_ifc_arm_map[k] = WIRE_NONE; continue; }
                                    if (kn.op == OP_MEM_LD && s_ifc_subst[k] != WIRE_NONE) {
                                        s_ifc_arm_map[k] = s_caller_map[s_ifc_subst[k]];
                                        continue;
                                    }
                                    if (kn.op == OP_FFLOP_RD && arm_final[a][kn.imm] != WIRE_NONE) {
                                        s_ifc_arm_map[k] = arm_final[a][kn.imm];
                                        continue;
                                    }
                                    if (kn.in0 != WIRE_NONE) kn.in0 = (kn.in0 > i) ? s_ifc_arm_map[kn.in0] : s_caller_map[kn.in0];
                                    if (kn.in1 != WIRE_NONE) kn.in1 = (kn.in1 > i) ? s_ifc_arm_map[kn.in1] : s_caller_map[kn.in1];
                                    if (kn.in2 != WIRE_NONE) kn.in2 = (kn.in2 > i) ? s_ifc_arm_map[kn.in2] : s_caller_map[kn.in2];

                                    if (kn.op == OP_MEM_ST) {
                                        st_base_m[a][st_i] = kn.in0;
                                        st_idx_m[a][st_i]  = kn.in1;
                                        st_val_m[a][st_i]  = kn.in2;
                                        st_i++;
                                        s_ifc_arm_map[k] = WIRE_NONE;
                                        continue;
                                    }
                                    if (kn.op == OP_FFLOP_WR) {
                                        int sl = kn.imm;
                                        arm_final[a][sl] = kn.in0;
                                        const Node *vn = &s_inl_buf[kn.in0];
                                        if (vn->op == OP_ADD_IMM && vn->in0 != WIRE_NONE &&
                                            s_inl_buf[vn->in0].op == OP_FFLOP_RD &&
                                            s_inl_buf[vn->in0].imm == sl) {
                                            arm_is_add[a][sl] = 1;
                                            arm_add_c[a][sl]  = vn->imm;
                                        }
                                        s_ifc_arm_map[k] = WIRE_NONE;
                                        continue;
                                    }
                                    kn.reg = REG_NONE;
                                    s_ifc_arm_map[k] = (uint16_t)out_cnt;
                                    s_inl_buf[out_cnt++] = kn;
                                }
                            }

                            /* 3. Emit branchless MUXed stores BEFORE updating Flip-Flops (preserves k++!) */
                            for (int s = 0; s < arm_nst[0]; s++) {
                                uint8_t mk = MEM_AUX_KIND(arm_st[0][s].aux);
                                uint8_t fl = FLAG_PURE;
                                if (mk == MEM_F32)      fl |= FLAG_FLOAT | FLAG_F32;
                                else if (mk == MEM_F64) fl |= FLAG_FLOAT;
                                uint16_t mv = inl_emit(&out_cnt, OP_MUX, fl, 0,
                                                       st_val_m[0][s], st_val_m[1][s], cond_w, 0);
                                inl_emit(&out_cnt, OP_MEM_ST, 0, arm_st[0][s].aux,
                                         st_base_m[0][s], st_idx_m[0][s], mv, arm_st[0][s].imm);
                            }

                            /* 4. Emit branchless Flip-Flop updates (shared k++, 1-insn i += cond, MUX) */
                            for (uint16_t sl = 0; sl < core->num_locals; sl++) {
                                if (!arm_wr[0][sl] && !arm_wr[1][sl]) continue;
                                uint8_t fl = FLAG_PURE;
                                if (core->slots[sl].is_fp) {
                                    fl |= FLAG_FLOAT | (core->slots[sl].is_f32 ? FLAG_F32 : 0);
                                }
                                uint16_t res_w = WIRE_NONE;
                                if (arm_wr[0][sl] && arm_wr[1][sl] &&
                                    arm_is_add[0][sl] && arm_is_add[1][sl] &&
                                    arm_add_c[0][sl] == arm_add_c[1][sl]) {
                                    /* Re-emit sl + c AFTER MEM_ST so it coalesces directly into sl with 0 spills! */
                                    uint16_t rd = inl_emit(&out_cnt, OP_FFLOP_RD, FLAG_PURE, 0,
                                                           WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)sl);
                                    res_w = inl_emit(&out_cnt, OP_ADD_IMM, FLAG_PURE, 0,
                                                     rd, WIRE_NONE, WIRE_NONE, arm_add_c[0][sl]);
                                } else if (arm_wr[0][sl] && !arm_wr[1][sl] &&
                                           arm_is_add[0][sl] && arm_add_c[0][sl] == 1 && !core->slots[sl].is_fp) {
                                    uint16_t rd = inl_emit(&out_cnt, OP_FFLOP_RD, FLAG_PURE, 0,
                                                           WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)sl);
                                    res_w = inl_emit(&out_cnt, OP_ADD, FLAG_PURE, 0, rd, cond_w, WIRE_NONE, 0);
                                } else if (!arm_wr[0][sl] && arm_wr[1][sl] &&
                                           arm_is_add[1][sl] && arm_add_c[1][sl] == 1 && !core->slots[sl].is_fp) {
                                    /* Symmetric ELSE increment: sl += (cond ^ 1) AFTER MEM_ST -> 0 spills! */
                                    uint16_t rd = inl_emit(&out_cnt, OP_FFLOP_RD, FLAG_PURE, 0,
                                                           WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)sl);
                                    uint16_t one = inl_emit(&out_cnt, OP_CONST, FLAG_PURE | FLAG_NONNEG, 0,
                                                            WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)cf_add_const(1));
                                    uint16_t nc = inl_emit(&out_cnt, OP_XOR, FLAG_PURE | FLAG_BOOL, 0,
                                                           cond_w, one, WIRE_NONE, 0);
                                    res_w = inl_emit(&out_cnt, OP_ADD, FLAG_PURE, 0, rd, nc, WIRE_NONE, 0);
                                } else {
                                    uint16_t vt = arm_wr[0][sl] ? arm_final[0][sl]
                                                  : inl_emit(&out_cnt, OP_FFLOP_RD, fl, 0,
                                                             WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)sl);
                                    uint16_t vf = arm_wr[1][sl] ? arm_final[1][sl]
                                                  : inl_emit(&out_cnt, OP_FFLOP_RD, fl, 0,
                                                             WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)sl);
                                    res_w = inl_emit(&out_cnt, OP_MUX, fl, 0, vt, vf, cond_w, 0);
                                }
                                inl_emit(&out_cnt, OP_FFLOP_WR, fl & (FLAG_FLOAT | FLAG_F32), 0,
                                         res_w, WIRE_NONE, WIRE_NONE, (int32_t)sl);
                            }

                            g_cf.stat_mux_gates++;
                            pl_cnt = 0;
                            i = join_pos - 1; /* next iteration emits join_pos (L_join) */
                            continue;
                        }
                    }
                }
            }
        }

        /* Maintain predecessor BB load table for subsequent diamonds */
        if (n.op == OP_LABEL || is_barrier_op(n.op) || n.op == OP_MEM_ST ||
            n.op == OP_POKE8 || n.op == OP_POKE32 || n.op == OP_POKE64) {
            pl_cnt = 0;
        } else if (n.op == OP_FFLOP_WR) {
            int16_t ws = (int16_t)n.imm;
            for (int p = 0; p < pl_cnt; ) {
                if (pl_base[p] == ws || pl_idx[p] == ws) {
                    pl_cnt--;
                    pl_wire[p] = pl_wire[pl_cnt]; pl_base[p] = pl_base[pl_cnt];
                    pl_idx[p]  = pl_idx[pl_cnt];  pl_imm[p]  = pl_imm[pl_cnt];
                    pl_aux[p]  = pl_aux[pl_cnt];
                } else {
                    p++;
                }
            }
        } else if (n.op == OP_MEM_LD && n.in0 != WIRE_NONE && g_cf.nodes[n.in0].op == OP_FFLOP_RD &&
                   (n.in1 == WIRE_NONE || g_cf.nodes[n.in1].op == OP_FFLOP_RD) && pl_cnt < 16) {
            pl_wire[pl_cnt] = (uint16_t)i;
            pl_base[pl_cnt] = (int16_t)g_cf.nodes[n.in0].imm;
            pl_idx[pl_cnt]  = (n.in1 == WIRE_NONE) ? -1 : (int16_t)g_cf.nodes[n.in1].imm;
            pl_imm[pl_cnt]  = n.imm;
            pl_aux[pl_cnt]  = n.aux;
            pl_cnt++;
        }

        if (n.in0 != WIRE_NONE) n.in0 = s_caller_map[n.in0];
        if (n.in1 != WIRE_NONE) n.in1 = s_caller_map[n.in1];
        if (n.in2 != WIRE_NONE) n.in2 = s_caller_map[n.in2];
        n.reg = REG_NONE;
        if (out_cnt >= INLINE_BUF_CAP) return false;
        s_caller_map[i] = (uint16_t)out_cnt;
        s_inl_buf[out_cnt++] = n;
    }

    if (!did_any) return false;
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

/* ============================================================================
 * Pass 4a2: Bit-Manipulation Loop Idiom Recognition (Brian Kernighan POPCNT)
 * Recognizes `while (m != 0) { m &= m - 1; c++; }` and lowers it directly to
 * hardware `c += OP_POPCNT(m); m = 0;` (zero branches, O(1) instructions!).
 * ============================================================================ */
static bool pass_recognize_bit_idioms(IPCore *core) {
    if (g_cf.cli_flags & CLI_VERILOG) return false;
    if (g_cf.target_arch == ARCH_X64 && (g_cf.cli_flags & CLI_BARE_METAL)) return false;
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

        /* Look for Brian Kernighan popcount loop (header-tested OR rotated bottom-tested!) */
        if (n.op == OP_LABEL && s_opt_lbl_uses[n.imm] == 1 && out_cnt + 16 < INLINE_BUF_CAP) {
            uint32_t hdr_lbl = (uint32_t)n.imm;
            /* Find the unique back-edge branch to hdr_lbl */
            int32_t back_pos = -1;
            for (uint32_t k = i + 1; k < end && k < i + 36; k++) {
                const Node *kn = &g_cf.nodes[k];
                if (kn->flags & FLAG_DEAD) continue;
                if (is_opt_branch(kn->op) && (uint32_t)kn->imm == hdr_lbl) { back_pos = (int32_t)k; break; }
            }
            if (back_pos > (int32_t)i + 3) {
                const Node *bk = &g_cf.nodes[back_pos];
                int sm = -1, sc = -1;
                uint32_t body_start = i + 1;
                bool shape_ok = false;

                if (bk->op == OP_JMP) {
                    /* Header-tested: L_hdr: rd_m = FFLOP_RD(sm); BRZ/BR_CMP_IMM(==0)->L_exit; ...; JMP L_hdr; L_exit: */
                    int32_t p1 = -1, p2 = -1;
                    for (uint32_t k = i + 1; k < (uint32_t)back_pos; k++) {
                        if (g_cf.nodes[k].flags & FLAG_DEAD) continue;
                        if (p1 < 0) p1 = (int32_t)k;
                        else { p2 = (int32_t)k; break; }
                    }
                    if (p1 > 0 && p2 > 0 && g_cf.nodes[p1].op == OP_FFLOP_RD) {
                        const Node *br = &g_cf.nodes[p2];
                        bool is_zero_exit = (br->op == OP_BRZ && br->in0 == (uint16_t)p1) ||
                                            (br->op == OP_BR_CMP_IMM && br->in0 == (uint16_t)p1 &&
                                             br->aux == CC_EQ && br->next == 0);
                        uint32_t exit_pos = is_zero_exit ? s_opt_lbl_pos[br->imm] : 0;
                        if (is_zero_exit && exit_pos > (uint32_t)back_pos && exit_pos < end) {
                            bool adj = true;
                            for (uint32_t k = (uint32_t)back_pos + 1; k < exit_pos; k++) {
                                if (!(g_cf.nodes[k].flags & FLAG_DEAD)) { adj = false; break; }
                            }
                            if (adj) {
                                sm = g_cf.nodes[p1].imm;
                                body_start = (uint32_t)p2 + 1;
                                shape_ok = true;
                            }
                        }
                    }
                } else if ((bk->op == OP_BRNZ ||
                            (bk->op == OP_BR_CMP_IMM && bk->aux == CC_NE && bk->next == 0)) &&
                           bk->in0 > i && bk->in0 < (uint32_t)back_pos &&
                           g_cf.nodes[bk->in0].op == OP_FFLOP_RD) {
                    /* Rotated bottom-tested: L_hdr: ...; BRNZ/BR_CMP_IMM(m != 0)->L_hdr */
                    sm = g_cf.nodes[bk->in0].imm;
                    body_start = i + 1;
                    shape_ok = true;
                }

                if (shape_ok && sm >= 0 && !core->slots[sm].is_fp) {
                    bool saw_m_wr = false, saw_c_wr = false, is_32bit = false, ok = true;
                    for (uint32_t k = body_start; k < (uint32_t)back_pos && ok; k++) {
                        const Node *kn = &g_cf.nodes[k];
                        if (kn->flags & FLAG_DEAD) continue;
                        uint8_t kop = kn->op;
                        if (kop == OP_LABEL) {
                            /* Allow dead continue labels with 0 incoming branches */
                            if (s_opt_lbl_uses[kn->imm] != 0) { ok = false; break; }
                            continue;
                        }
                        if (is_opt_branch(kop) || kop == OP_MEM_LD || kop == OP_MEM_ST || kop == OP_MEM_BLOCK ||
                            kop == OP_TLS_ADDR || cf_op_is_atomic(kop) || cf_op_is_inline_asm(kop) ||
                            kop == OP_CORE_CALL || kop == OP_CORE_TAIL || kop == OP_EXTERN_CALL ||
                            kop == OP_CALL_IND || kop == OP_RET || kop == OP_ARG) {
                            ok = false; break;
                        }
                        if (kop == OP_FFLOP_WR) {
                            if (kn->imm == sm && !saw_m_wr) {
                                /* Must write sm = sm & (sm - 1) (optionally SXTW/UXTW) */
                                uint16_t w = kn->in0;
                                if (w > i && (g_cf.nodes[w].op == OP_SXTW || g_cf.nodes[w].op == OP_UXTW)) {
                                    is_32bit = true;
                                    w = g_cf.nodes[w].in0;
                                }
                                if (w > i && g_cf.nodes[w].op == OP_AND) {
                                    uint16_t a = g_cf.nodes[w].in0, b = g_cf.nodes[w].in1;
                                    bool m_a = (a > i && g_cf.nodes[a].op == OP_FFLOP_RD && g_cf.nodes[a].imm == sm);
                                    bool m_b = (b > i && g_cf.nodes[b].op == OP_FFLOP_RD && g_cf.nodes[b].imm == sm);
                                    uint16_t sub_w = m_a ? b : (m_b ? a : WIRE_NONE);
                                    if (sub_w != WIRE_NONE && sub_w > i) {
                                        const Node *sn = &g_cf.nodes[sub_w];
                                        bool is_m1 = (sn->op == OP_SUB_IMM && sn->imm == 1) ||
                                                     (sn->op == OP_ADD_IMM && sn->imm == -1);
                                        bool sub_of_m = is_m1 && sn->in0 > i &&
                                                        g_cf.nodes[sn->in0].op == OP_FFLOP_RD &&
                                                        g_cf.nodes[sn->in0].imm == sm;
                                        if (sub_of_m) saw_m_wr = true;
                                        else ok = false;
                                    } else ok = false;
                                } else ok = false;
                            } else if (kn->imm != sm && !saw_c_wr && !core->slots[kn->imm].is_fp) {
                                /* Must write sc = sc + 1 (optionally SXTW/UXTW) */
                                sc = kn->imm;
                                uint16_t w = kn->in0;
                                if (w > i && (g_cf.nodes[w].op == OP_SXTW || g_cf.nodes[w].op == OP_UXTW)) {
                                    w = g_cf.nodes[w].in0;
                                }
                                if (w > i && g_cf.nodes[w].op == OP_ADD_IMM && g_cf.nodes[w].imm == 1 &&
                                    g_cf.nodes[w].in0 > i && g_cf.nodes[g_cf.nodes[w].in0].op == OP_FFLOP_RD &&
                                    g_cf.nodes[g_cf.nodes[w].in0].imm == sc) {
                                    saw_c_wr = true;
                                } else ok = false;
                            } else {
                                ok = false;
                            }
                        }
                    }
                    /* Verify no external wire references into [i..back_pos] */
                    for (uint32_t u = (uint32_t)back_pos + 1; ok && u < end; u++) {
                        const Node *un = &g_cf.nodes[u];
                        if (un->flags & FLAG_DEAD) continue;
                        if ((un->in0 != WIRE_NONE && un->in0 >= i && un->in0 <= (uint32_t)back_pos) ||
                            (un->in1 != WIRE_NONE && un->in1 >= i && un->in1 <= (uint32_t)back_pos) ||
                            (un->in2 != WIRE_NONE && un->in2 >= i && un->in2 <= (uint32_t)back_pos)) {
                            ok = false;
                        }
                    }
                    if (ok && saw_m_wr && saw_c_wr && sc >= 0) {
                        did_any = true;
                        /* Emit L_hdr: c += popcnt(m); m = 0; */
                        s_caller_map[i] = (uint16_t)out_cnt;
                        s_inl_buf[out_cnt++] = n; /* OP_LABEL hdr_lbl */
                        uint16_t wm = inl_emit(&out_cnt, OP_FFLOP_RD, FLAG_PURE, 0,
                                               WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)sm);
                        if (is_32bit) {
                            wm = inl_emit(&out_cnt, OP_UXTW, FLAG_PURE | FLAG_NONNEG, 0,
                                          wm, WIRE_NONE, WIRE_NONE, 0);
                        }
                        uint16_t wpc = inl_emit(&out_cnt, OP_POPCNT, FLAG_PURE | FLAG_NONNEG, 0,
                                                wm, WIRE_NONE, WIRE_NONE, 0);
                        uint16_t wc  = inl_emit(&out_cnt, OP_FFLOP_RD, FLAG_PURE, 0,
                                                WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)sc);
                        uint16_t wadd = inl_emit(&out_cnt, OP_ADD, FLAG_PURE, 0,
                                                 wc, wpc, WIRE_NONE, 0);
                        inl_emit(&out_cnt, OP_FFLOP_WR, 0, 0, wadd, WIRE_NONE, WIRE_NONE, (int32_t)sc);
                        uint16_t wz = inl_emit(&out_cnt, OP_CONST, FLAG_PURE | FLAG_NONNEG, 0,
                                               WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)cf_add_const(0));
                        inl_emit(&out_cnt, OP_FFLOP_WR, 0, 0, wz, WIRE_NONE, WIRE_NONE, (int32_t)sm);
                        g_cf.stat_const_fold++;
                        i = (uint32_t)back_pos;
                        continue;
                    }
                }
            }
        }

        if (n.in0 != WIRE_NONE) n.in0 = s_caller_map[n.in0];
        if (n.in1 != WIRE_NONE) n.in1 = s_caller_map[n.in1];
        if (n.in2 != WIRE_NONE) n.in2 = s_caller_map[n.in2];
        n.reg = REG_NONE;
        if (out_cnt >= INLINE_BUF_CAP) return false;
        s_caller_map[i] = (uint16_t)out_cnt;
        s_inl_buf[out_cnt++] = n;
    }

    if (!did_any) return false;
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

/* ============================================================================
 * Pass 4b: Signed Constant-Divisor Strength Reduction (Granlund-Montgomery)
 * Replaces OP_SDIV(x, C) and OP_SMOD(x, C) (for non-pow2 C >= 3) with exact
 * 64-bit signed magic-multiply (OP_SMULH + shift + sign-adjust), reusing the
 * quotient wire when x / C and x % C appear in the same basic block!
 * ============================================================================ */
typedef struct {
    int64_t M;
    int     shift;
    bool    add_n;
} DivMagic64;

/* Granlund-Montgomery magic for a signed division by `d` on a `width`-bit
 * machine word.  The emitted IR is width-agnostic (SMULH, ASR, and the sign-fix
 * LSR all run at the target's word width), so the magic must be computed for
 * that same width.  Computing it for 64 bits and truncating gave a wrong
 * quotient on ILP32, e.g. 57600 / 100 came out as 1296. */
static DivMagic64 compute_sdiv_magic(int64_t d, unsigned width) {
    uint64_t ad  = (uint64_t)d;
    uint64_t t   = 1ULL << (width - 1u);
    uint64_t anc = t - 1ULL - (t % ad);
    int      p   = (int)width - 1;
    uint64_t q1  = t / anc;
    uint64_t r1  = t - q1 * anc;
    uint64_t q2  = t / ad;
    uint64_t r2  = t - q2 * ad;
    uint64_t delta;
    do {
        p++;
        q1 <<= 1; r1 <<= 1;
        if (r1 >= anc) { q1++; r1 -= anc; }
        q2 <<= 1; r2 <<= 1;
        if (r2 >= ad)  { q2++; r2 -= ad;  }
        delta = ad - r2;
    } while (q1 < delta || (q1 == delta && r1 == 0));
    DivMagic64 res;
    uint64_t m = q2 + 1ULL;
    if (width == 16)     res.M = (int64_t)(int16_t)m;
    else if (width == 32) res.M = (int64_t)(int32_t)m;
    else                 res.M = (int64_t)m;
    res.shift = p - (int)width;
    res.add_n = (res.M < 0);
    return res;
}

/* ============================================================================
 * Pass: Branch Sinking through Boolean MUX Trees
 *
 * A predicate inlined into an `if` leaves the branch testing a MUX tree of
 * comparisons (`if (rect_contains_point(...))` is the Punity hot loop).  The
 * tree computes a 0/1 value, which then costs a compare-against-zero and a
 * branch.  When one MUX arm is the constant that makes the branch outcome
 * known, the branch can be split into two branches on the selector and the
 * other arm - no code duplication, no extra labels:
 *     brz (s ? 0 : f)  ==  brnz s -> L ; brz f -> L
 *     brz (s ? t : 0)  ==  brz  s -> L ; brz t -> L
 *     brnz(s ? 1 : f)  ==  brnz s -> L ; brnz f -> L
 *     brnz(s ? t : 1)  ==  brnz s -> L ; brnz t -> L
 * Every emitted leaf branch is then fused into a compare-and-branch where the
 * condition is a CMP / CMP_IMM / FCMP, exactly as the same expression written
 * directly in an `if` would be.  Bounded in depth and node count so a huge
 * boolean expression cannot explode the core.
 * ========================================================================== */
typedef struct {
    uint32_t out_cnt;
    bool     changed;
} BrSinkCtx;

static bool brs_is_const(uint16_t w, int64_t v) {
    if (w == WIRE_NONE) return false;
    const Node *n = &s_inl_buf[w];
    return n->op == OP_CONST && g_cf.consts[n->imm] == v;
}

static void brs_branch(BrSinkCtx *ctx, uint8_t brop, uint16_t w, uint32_t target, int depth) {
    if (depth <= 3 && w != WIRE_NONE) {
        const Node *n = &s_inl_buf[w];
        if (n->op == OP_MUX) {
            /* OP_MUX layout: in0 = value when true, in1 = value when false,
             * in2 = condition (see pass_if_convert's emitters). */
            uint16_t t = n->in0, f = n->in1, sel = n->in2;
            if (brop == OP_BRZ && brs_is_const(t, 0)) {
                ctx->changed = true;
                brs_branch(ctx, OP_BRNZ, sel, target, depth + 1);
                brs_branch(ctx, OP_BRZ,  f,   target, depth + 1);
                return;
            }
            if (brop == OP_BRZ && brs_is_const(f, 0)) {
                ctx->changed = true;
                brs_branch(ctx, OP_BRZ, sel, target, depth + 1);
                brs_branch(ctx, OP_BRZ, t,   target, depth + 1);
                return;
            }
            if (brop == OP_BRNZ && brs_is_const(t, 1)) {
                ctx->changed = true;
                brs_branch(ctx, OP_BRNZ, sel, target, depth + 1);
                brs_branch(ctx, OP_BRNZ, f,   target, depth + 1);
                return;
            }
            if (brop == OP_BRNZ && brs_is_const(f, 1)) {
                ctx->changed = true;
                brs_branch(ctx, OP_BRNZ, sel, target, depth + 1);
                brs_branch(ctx, OP_BRNZ, t,   target, depth + 1);
                return;
            }
        }
    }

    /* Strip boolean normalisation and fuse the leaf comparison. */
    uint16_t cw = w;
    bool invert = false;
    for (;;) {
        const Node *bn = &s_inl_buf[cw];
        if (bn->op != OP_CMP_IMM || bn->imm != 0 ||
            (bn->aux != CC_NE && bn->aux != CC_EQ)) break;
        if (bn->aux == CC_EQ) invert = !invert;
        cw = bn->in0;
    }
    uint8_t eff = brop;
    if (invert) eff = (eff == OP_BRZ) ? OP_BRNZ : OP_BRZ;

    const Node *cn = &s_inl_buf[cw];
    if (cn->op == OP_CMP) {
        ctx->changed = true;
        inl_emit(&ctx->out_cnt, OP_BR_CMP, 0,
                 (eff == OP_BRZ) ? invert_cc(cn->aux) : cn->aux,
                 cn->in0, cn->in1, WIRE_NONE, (int32_t)target);
        return;
    }
    if (cn->op == OP_CMP_IMM && cn->imm >= 0 && cn->imm <= 61440) {
        ctx->changed = true;
        uint16_t branch = inl_emit(&ctx->out_cnt, OP_BR_CMP_IMM, 0,
                                   (eff == OP_BRZ) ? invert_cc(cn->aux) : cn->aux,
                                   cn->in0, WIRE_NONE, WIRE_NONE, (int32_t)target);
        s_inl_buf[branch].next = (uint16_t)cn->imm;
        return;
    }
    if (cn->op == OP_FCMP) {
        ctx->changed = true;
        inl_emit(&ctx->out_cnt, OP_BR_FCMP, cn->flags & FLAG_F32,
                 (eff == OP_BRZ) ? invert_cc(cn->aux) : cn->aux,
                 cn->in0, cn->in1, WIRE_NONE, (int32_t)target);
        return;
    }
    if (cw != w) ctx->changed = true;
    inl_emit(&ctx->out_cnt, eff, 0, 0, cw, WIRE_NONE, WIRE_NONE, (int32_t)target);
}

static bool pass_branch_sink(IPCore *core) {
    if (g_cf.cli_flags & CLI_VERILOG) return false;
    uint32_t start = core->start_node, end = core->end_node;
    if (end <= start) return false;
    if (end - start + 128 >= INLINE_BUF_CAP) return false;

    BrSinkCtx ctx;
    ctx.out_cnt = 0;
    ctx.changed = false;
    for (uint32_t i = start; i < end; i++) {
        Node n = g_cf.nodes[i];
        if (n.flags & FLAG_DEAD) { s_caller_map[i] = WIRE_NONE; continue; }
        if (n.in0 != WIRE_NONE) n.in0 = s_caller_map[n.in0];
        if (n.in1 != WIRE_NONE) n.in1 = s_caller_map[n.in1];
        if (n.in2 != WIRE_NONE) n.in2 = s_caller_map[n.in2];
        if ((n.op == OP_BRZ || n.op == OP_BRNZ) && n.in0 != WIRE_NONE &&
            ctx.out_cnt + 16 < INLINE_BUF_CAP) {
            brs_branch(&ctx, n.op, n.in0, (uint32_t)n.imm, 0);
            s_caller_map[i] = WIRE_NONE;
            continue;
        }
        n.reg = REG_NONE;
        if (ctx.out_cnt >= INLINE_BUF_CAP) return false;
        s_caller_map[i] = (uint16_t)ctx.out_cnt;
        s_inl_buf[ctx.out_cnt++] = n;
    }

    if (!ctx.changed) return false;
    if (g_cf.node_count + ctx.out_cnt >= MAX_NODES) return false;
    uint32_t base = g_cf.node_count;
    for (uint32_t k = 0; k < ctx.out_cnt; k++) {
        Node cn = s_inl_buf[k];
        if (cn.in0 != WIRE_NONE) cn.in0 = (uint16_t)(cn.in0 + base);
        if (cn.in1 != WIRE_NONE) cn.in1 = (uint16_t)(cn.in1 + base);
        if (cn.in2 != WIRE_NONE) cn.in2 = (uint16_t)(cn.in2 + base);
        g_cf.nodes[base + k] = cn;
    }
    g_cf.node_count  = base + ctx.out_cnt;
    core->start_node = base;
    core->end_node   = base + ctx.out_cnt;
    return true;
}

static bool pass_expand_const_div(IPCore *core) {
    if (g_cf.cli_flags & CLI_VERILOG) return false;
    uint32_t start = core->start_node;
    uint32_t end   = core->end_node;
    if (end <= start) return false;

    uint32_t n_divs = 0;
    for (uint32_t i = start; i < end; i++) {
        const Node *n = &g_cf.nodes[i];
        if (n->flags & FLAG_DEAD) continue;
        if (n->op == OP_SDIV || n->op == OP_SMOD) {
            int64_t d = 0;
            if (is_int_const(n->in1, &d) && d >= 3 && is_pow2(d) < 0) n_divs++;
        }
    }
    if (n_divs == 0) return false;
    uint32_t est = (end - start) + n_divs * 10 + 16;
    if (est >= INLINE_BUF_CAP || g_cf.node_count + est >= MAX_NODES) return false;

    /* Small per-BB quotient cache so `r = x / C; c = x % C;` shares one SMULH! */
    uint16_t qc_x[4], qc_q[4];
    int16_t  qc_slot[4];
    int64_t  qc_d[4];
    int      qc_n = 0;

    uint32_t out_cnt = 0;
    for (uint32_t i = start; i < end; i++) {
        Node n = g_cf.nodes[i];
        if (n.flags & FLAG_DEAD) {
            s_caller_map[i] = WIRE_NONE;
            continue;
        }
        if (is_barrier_op(n.op)) qc_n = 0;
        if (n.op == OP_FFLOP_WR) {
            for (int c = 0; c < qc_n; c++) {
                if (qc_slot[c] == n.imm) qc_slot[c] = -1;
            }
        }

        int64_t d = 0;
        unsigned mag_width = cf_target_ilp16() ? 16u
                           : (cf_target_ilp32() ? 32u : 64u);
        if ((n.op == OP_SDIV || n.op == OP_SMOD) &&
            is_int_const(n.in1, &d) && d >= 3 && is_pow2(d) < 0 &&
            d <= (int64_t)((1u << (mag_width - 1u)) - 1u)) {
            uint16_t mx = s_caller_map[n.in0];
            int16_t  xslot = (g_cf.nodes[n.in0].op == OP_FFLOP_RD) ? (int16_t)g_cf.nodes[n.in0].imm : -1;

            /* Check same-BB quotient cache */
            uint16_t q_wire = WIRE_NONE;
            for (int c = 0; c < qc_n; c++) {
                if (qc_d[c] == d && (qc_x[c] == mx || (xslot >= 0 && qc_slot[c] == xslot))) {
                    q_wire = qc_q[c];
                    break;
                }
            }
            if (q_wire == WIRE_NONE) {
                DivMagic64 mg = compute_sdiv_magic(d, mag_width);
                uint16_t w_m = inl_emit(&out_cnt, OP_CONST, FLAG_PURE, 0,
                                        WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)cf_add_const(mg.M));
                uint16_t w_q = inl_emit(&out_cnt, OP_SMULH, FLAG_PURE, 0,
                                        mx, w_m, WIRE_NONE, 0);
                if (mg.add_n) {
                    w_q = inl_emit(&out_cnt, OP_ADD, FLAG_PURE, 0, w_q, mx, WIRE_NONE, 0);
                }
                if (mg.shift > 0) {
                    w_q = inl_emit(&out_cnt, OP_ASR_IMM, FLAG_PURE, (uint8_t)mg.shift,
                                   w_q, WIRE_NONE, WIRE_NONE, 0);
                }
                uint16_t w_s = inl_emit(&out_cnt, OP_LSR_IMM, FLAG_PURE | FLAG_NONNEG,
                                        (uint8_t)(mag_width - 1u),
                                        w_q, WIRE_NONE, WIRE_NONE, 0);
                q_wire = inl_emit(&out_cnt, OP_ADD, FLAG_PURE, 0, w_q, w_s, WIRE_NONE, 0);
                if (qc_n < 4) {
                    qc_x[qc_n] = mx; qc_slot[qc_n] = xslot; qc_d[qc_n] = d; qc_q[qc_n] = q_wire;
                    qc_n++;
                }
            }
            if (n.op == OP_SDIV) {
                s_caller_map[i] = q_wire;
            } else {
                uint16_t w_d  = inl_emit(&out_cnt, OP_CONST, FLAG_PURE | FLAG_NONNEG, 0,
                                         WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)cf_add_const(d));
                uint16_t w_qd = inl_emit(&out_cnt, OP_MUL, FLAG_PURE, 0, q_wire, w_d, WIRE_NONE, 0);
                uint16_t w_rm = inl_emit(&out_cnt, OP_SUB, FLAG_PURE, 0, mx, w_qd, WIRE_NONE, 0);
                s_caller_map[i] = w_rm;
            }
            g_cf.stat_const_fold++;
            continue;
        }

        if (n.in0 != WIRE_NONE) n.in0 = s_caller_map[n.in0];
        if (n.in1 != WIRE_NONE) n.in1 = s_caller_map[n.in1];
        if (n.in2 != WIRE_NONE) n.in2 = s_caller_map[n.in2];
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
    return true;
}

