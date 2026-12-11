/* ============================================================================
 * Pass 5: Out-of-Line Cold Loop-Exit Layout
 * Inside loops, turns:
 *     if (!exit_cond) goto L_cont;   // TAKEN on every hot iteration!
 *     <short exit: return / break>
 *   L_cont:
 *     <hot loop body>
 * into straight-line hot fallthrough:
 *     if (exit_cond) goto L_cold;    // NOT-TAKEN on hot iterations!
 *     <hot loop body>
 *   ... (after core's final RET/JMP) ...
 *   L_cold:
 *     <short exit: return / break>
 * ============================================================================ */
static void pass_outline_cold_exits(IPCore *core) {
    if (g_cf_pgo_gen_path[0]) return;
    uint32_t start = core->start_node;
    uint32_t end   = core->end_node;
    if (end <= start) return;

    /* Ensure the core terminates unconditionally so appending cold blocks never falls through */
    int32_t last_live = -1;
    for (uint32_t i = start; i < end; i++) {
        const Node *n = &g_cf.nodes[i];
        if (n->flags & FLAG_DEAD) continue;
        last_live = (int32_t)i;
        if (n->op == OP_LABEL) {
            s_opt_lbl_pos[n->imm]  = i;
            s_opt_lbl_uses[n->imm] = 0;
        }
    }
    if (last_live < 0) return;
    uint8_t last_op = g_cf.nodes[last_live].op;
    if (last_op != OP_RET && last_op != OP_JMP && last_op != OP_CORE_TAIL) return;

    /* Count label references and locate innermost enclosing loop end for each node */
    memset(s_opt_loop_end + start, 0, (end - start) * sizeof(*s_opt_loop_end));
    bool has_loop = false;
    for (uint32_t i = start; i < end; i++) {
        const Node *n = &g_cf.nodes[i];
        if (n->flags & FLAG_DEAD) continue;
        if (is_opt_branch(n->op)) {
            s_opt_lbl_uses[n->imm]++;
            uint32_t target = s_opt_lbl_pos[n->imm];
            if (target >= start && target < i) {
                has_loop = true;
                for (uint32_t k = target; k <= i; k++) {
                    if (s_opt_loop_end[k] == 0 || i < s_opt_loop_end[k]) {
                        s_opt_loop_end[k] = i;
                    }
                }
            }
        }
    }
    if (!has_loop) return;
    memset(s_opt_skip_node + start, 0, end - start);

    /* Identify self-contained short exit blocks guarded by a conditional branch inside a loop */
    uint32_t c_br[32], c_bstart[32], c_bend[32], c_lbl[32];
    int n_cands = 0;
    uint32_t total_cold_nodes = 0;

    uint32_t out_br_ord = 0;
    for (uint32_t i = start; i < end && n_cands < 32; i++) {
        const Node *n = &g_cf.nodes[i];
        if (n->flags & FLAG_DEAD) continue;
        bool is_cbr = (n->op == OP_BRZ || n->op == OP_BRNZ ||
                       n->op == OP_BR_CMP || n->op == OP_BR_CMP_IMM || n->op == OP_BR_FCMP);
        uint32_t cur_ord = is_cbr ? out_br_ord++ : 0;
        if (s_opt_loop_end[i] == 0) continue;
        if (n->op != OP_BRZ && n->op != OP_BRNZ &&
            n->op != OP_BR_CMP && n->op != OP_BR_CMP_IMM) continue;

        uint64_t pgo_tk = 0, pgo_nt = 0;
        bool pgo_cold_ft = false;
        if (cf_pgo_get_branch(core->name, cur_ord, &pgo_tk, &pgo_nt)) {
            double H = cf_branch_entropy(pgo_tk, pgo_nt);
            if (H >= 0.0 && H < 0.20 && pgo_tk * 100ULL > (pgo_tk + pgo_nt) * 97ULL) {
                pgo_cold_ft = true;
            }
        }
        uint32_t max_cold_live = pgo_cold_ft ? 24u : 8u;

        uint32_t cont_lbl = (uint32_t)n->imm;
        uint32_t cont_pos = s_opt_lbl_pos[cont_lbl];
        if (cont_pos <= i + 1 || cont_pos > s_opt_loop_end[i]) continue;

        uint32_t bstart = i + 1;
        uint32_t bend   = cont_pos;
        uint32_t live_cnt = 0;
        int32_t  blk_last = -1;
        bool ok = true;
        for (uint32_t k = bstart; k < bend; k++) {
            const Node *kn = &g_cf.nodes[k];
            if (kn->flags & FLAG_DEAD) continue;
            if (kn->op == OP_LABEL || kn->op == OP_CORE_CALL ||
                kn->op == OP_EXTERN_CALL || kn->op == OP_CALL_IND || kn->op == OP_CORE_TAIL || kn->op == OP_ARG) {
                ok = false; break;
            }
            if ((kn->in0 != WIRE_NONE && (kn->in0 < bstart || kn->in0 >= k)) ||
                (kn->in1 != WIRE_NONE && (kn->in1 < bstart || kn->in1 >= k)) ||
                (kn->in2 != WIRE_NONE && (kn->in2 < bstart || kn->in2 >= k))) {
                ok = false; break;
            }
            live_cnt++;
            blk_last = (int32_t)k;
        }
        if (!ok || live_cnt == 0 || live_cnt > max_cold_live || blk_last < 0) continue;

        const Node *ln = &g_cf.nodes[blk_last];
        bool exits_loop = (ln->op == OP_RET) ||
                          (ln->op == OP_JMP && (pgo_cold_ft || s_opt_lbl_pos[ln->imm] > s_opt_loop_end[i]));
        if (!exits_loop) continue;

        /* Verify no wire outside [bstart..bend) references a wire inside [bstart..bend) */
        for (uint32_t u = bend; u < end; u++) {
            const Node *un = &g_cf.nodes[u];
            if (un->flags & FLAG_DEAD) continue;
            if ((un->in0 != WIRE_NONE && un->in0 >= bstart && un->in0 < bend) ||
                (un->in1 != WIRE_NONE && un->in1 >= bstart && un->in1 < bend) ||
                (un->in2 != WIRE_NONE && un->in2 >= bstart && un->in2 < bend)) {
                ok = false; break;
            }
        }
        if (!ok) continue;
        if (g_cf.label_count >= cf_label_limit()) break;

        uint32_t cold_lbl = cf_new_label(0);
        c_br[n_cands]     = i;
        c_bstart[n_cands] = bstart;
        c_bend[n_cands]   = bend;
        c_lbl[n_cands]    = cold_lbl;
        n_cands++;
        total_cold_nodes += live_cnt + 1;

        for (uint32_t k = bstart; k < bend; k++) s_opt_skip_node[k] = 1;
        if (s_opt_lbl_uses[cont_lbl] == 1) s_opt_skip_node[cont_pos] = 1;
        i = cont_pos - 1;
    }

    if (n_cands == 0) return;
    if ((end - start) + total_cold_nodes + 16 >= INLINE_BUF_CAP) return;
    if (g_cf.node_count + (end - start) + total_cold_nodes + 16 >= MAX_NODES) return;

    /* Rebuild hot body in s_inl_buf[] with inverted branches */
    uint32_t out_cnt = 0;
    int cand_cur = 0;
    for (uint32_t i = start; i < end; i++) {
        Node n = g_cf.nodes[i];
        if ((n.flags & FLAG_DEAD) || s_opt_skip_node[i]) {
            s_caller_map[i] = WIRE_NONE;
            continue;
        }
        if (cand_cur < n_cands && i == c_br[cand_cur]) {
            if (n.op == OP_BRZ)       n.op = OP_BRNZ;
            else if (n.op == OP_BRNZ) n.op = OP_BRZ;
            else                      n.aux = invert_cc(n.aux);
            n.imm = (int32_t)c_lbl[cand_cur];
            cand_cur++;
        }
        if (n.in0 != WIRE_NONE) n.in0 = s_caller_map[n.in0];
        if (n.in1 != WIRE_NONE) n.in1 = s_caller_map[n.in1];
        if (n.in2 != WIRE_NONE) n.in2 = s_caller_map[n.in2];
        n.reg = REG_NONE;
        s_caller_map[i] = (uint16_t)out_cnt;
        s_inl_buf[out_cnt++] = n;
    }

    uint32_t cold_rel_start = out_cnt;

    /* Append cold exit trampolines after core's unconditional terminator */
    for (int c = 0; c < n_cands; c++) {
        Node lbl;
        memset(&lbl, 0, sizeof(lbl));
        lbl.op  = OP_LABEL;
        lbl.reg = REG_NONE;
        lbl.in0 = lbl.in1 = lbl.in2 = WIRE_NONE;
        lbl.imm = (int32_t)c_lbl[c];
        s_inl_buf[out_cnt++] = lbl;

        for (uint32_t k = c_bstart[c]; k < c_bend[c]; k++) {
            Node cn = g_cf.nodes[k];
            if (cn.flags & FLAG_DEAD) { s_cal_map[k] = WIRE_NONE; continue; }
            if (cn.in0 != WIRE_NONE) cn.in0 = s_cal_map[cn.in0];
            if (cn.in1 != WIRE_NONE) cn.in1 = s_cal_map[cn.in1];
            if (cn.in2 != WIRE_NONE) cn.in2 = s_cal_map[cn.in2];
            cn.reg = REG_NONE;
            s_cal_map[k] = (uint16_t)out_cnt;
            s_inl_buf[out_cnt++] = cn;
        }
    }

    /* Copy into g_cf.nodes[] and rebase wire IDs */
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
    core->cold_start = base + cold_rel_start;
    core->end_node   = base + out_cnt;
}

/* ============================================================================
 * Pass: Switch-Loop Tail Duplication (Threaded Dispatch)
 * In interpreter/state-machine loops (`for (;;) { op = code[pc++]; switch (op) { ... } }`),
 * duplicates the short dispatch header + OP_SWITCH_TBL to the end of each `case`
 * arm (replacing `OP_JMP L_hdr`), giving each opcode its own indirect-branch
 * predictor (BTB) entry instead of aliasing all opcodes onto one `br`.
 * ============================================================================ */
static void pass_switch_tail_dup(IPCore *core) {
    if ((g_cf.cli_flags & (CLI_VERILOG | CLI_DENSITY)) || core->label_addresses ||
        g_cf.target_arch == ARCH_WASM || g_cf_pgo_gen_path[0]) return;
    uint32_t start = core->start_node, end = core->end_node;
    if (end <= start) return;

    /* Map labels to positions and find trivial trampoline labels (L_brk: OP_JMP L_hdr) */
    for (uint32_t i = start; i < end; i++) {
        const Node *n = &g_cf.nodes[i];
        if (!(n->flags & FLAG_DEAD) && n->op == OP_LABEL) s_opt_lbl_pos[n->imm] = i;
    }

    /* Find a qualifying OP_SWITCH_TBL preceded by a short, self-contained header */
    uint32_t sw_pos = 0, hdr_pos = 0, hdr_lbl = 0;
    uint32_t hdr_live = 0;
    int32_t  tramp_lbl = -1;
    uint32_t n_sites = 0;
    bool found = false;
    for (uint32_t i = start; i < end; i++) {
        const Node *n = &g_cf.nodes[i];
        if ((n->flags & FLAG_DEAD) || n->op != OP_SWITCH_TBL) continue;
        uint32_t tid = (uint32_t)n->imm;
        if (g_cf.switch_tables[tid].count == 0 || g_cf.switch_tables[tid].count > 32) continue;

        /* Walk backward to find the loop-header OP_LABEL (targeted by >=2 backedges).
         * Allow up to 3 conditional guards (e.g. `if (pc < 0 || pc >= len) break;`)
         * and up to 2 internal labels inside the header. */
        int32_t lp = -1;
        uint32_t live = 1; /* count OP_SWITCH_TBL itself */
        uint32_t n_guards = 0, n_int_lbls = 0;
        bool ok = true;
        for (int32_t p = (int32_t)i - 1; p >= (int32_t)start; p--) {
            const Node *pn = &g_cf.nodes[p];
            if ((pn->flags & FLAG_DEAD) || pn->op == OP_NOP) continue;
            if (pn->op == OP_LABEL) {
                uint32_t cand_lbl = (uint32_t)pn->imm;
                /* Check if cand_lbl is targeted by >= 2 OP_JMPs after sw_pos (directly or via trampoline) */
                int32_t cand_tramp = -1;
                for (uint32_t t = i + 1; t < end; t++) {
                    const Node *tn = &g_cf.nodes[t];
                    if ((tn->flags & FLAG_DEAD) || tn->op != OP_LABEL) continue;
                    uint32_t k = t + 1;
                    while (k < end && ((g_cf.nodes[k].flags & FLAG_DEAD) ||
                                       g_cf.nodes[k].op == OP_NOP || g_cf.nodes[k].op == OP_LABEL)) k++;
                    if (k < end && g_cf.nodes[k].op == OP_JMP && (uint32_t)g_cf.nodes[k].imm == cand_lbl) {
                        cand_tramp = tn->imm;
                        break;
                    }
                }
                uint32_t sites = 0;
                for (uint32_t t = i + 1; t < end; t++) {
                    const Node *tn = &g_cf.nodes[t];
                    if ((tn->flags & FLAG_DEAD) || tn->op != OP_JMP) continue;
                    if ((uint32_t)tn->imm == cand_lbl || (cand_tramp >= 0 && tn->imm == cand_tramp)) sites++;
                }
                if (sites >= 2) {
                    lp = p; hdr_lbl = cand_lbl; tramp_lbl = cand_tramp; n_sites = sites;
                    break;
                }
                if (++n_int_lbls > 2 || ++live > 24) { ok = false; break; }
                continue;
            }
            if (pn->op == OP_BRZ || pn->op == OP_BRNZ ||
                pn->op == OP_BR_CMP || pn->op == OP_BR_CMP_IMM || pn->op == OP_JMP) {
                if (++n_guards > 4 || ++live > 24) { ok = false; break; }
                continue;
            }
            if (is_opt_branch(pn->op) || pn->op == OP_RET || pn->op == OP_SWITCH_TBL ||
                pn->op == OP_CORE_CALL || pn->op == OP_EXTERN_CALL || pn->op == OP_CALL_IND ||
                pn->op == OP_CORE_TAIL || pn->op == OP_MEM_ST || pn->op == OP_MEM_BLOCK ||
                pn->op == OP_X87 ||
                cf_op_is_atomic(pn->op) || cf_op_is_inline_asm(pn->op)) {
                ok = false; break;
            }
            if (++live > 24) { ok = false; break; }
        }
        if (!ok || lp < 0) continue;

        /* Verify all wire operands inside (lp..i] are defined within (lp..i] */
        for (uint32_t k = (uint32_t)lp + 1; k <= i && ok; k++) {
            const Node *kn = &g_cf.nodes[k];
            if ((kn->flags & FLAG_DEAD) || kn->op == OP_NOP) continue;
            if ((kn->in0 != WIRE_NONE && (kn->in0 <= (uint32_t)lp || kn->in0 >= k)) ||
                (kn->in1 != WIRE_NONE && (kn->in1 <= (uint32_t)lp || kn->in1 >= k)) ||
                (kn->in2 != WIRE_NONE && (kn->in2 <= (uint32_t)lp || kn->in2 >= k))) {
                ok = false;
            }
        }
        if (!ok) continue;
        sw_pos   = i;
        hdr_pos  = (uint32_t)lp;
        hdr_live = live;
        found    = true;
        break;
    }
    if (!found || n_sites < 2 || n_sites > 32) return;
    uint32_t extra = n_sites * hdr_live;
    if ((end - start) + extra + 16 >= INLINE_BUF_CAP) return;
    if (g_cf.node_count + (end - start) + extra + 16 >= MAX_NODES) return;

    /* Collect any internal labels inside (hdr_pos..sw_pos) so each clone gets fresh ones */
    uint32_t int_lbl_old[4];
    int n_int_old = 0;
    for (uint32_t k = hdr_pos + 1; k < sw_pos; k++) {
        const Node *kn = &g_cf.nodes[k];
        if (!(kn->flags & FLAG_DEAD) && kn->op == OP_LABEL && n_int_old < 4) {
            int_lbl_old[n_int_old++] = (uint32_t)kn->imm;
        }
    }
    if (g_cf.label_count + n_sites * (uint32_t)n_int_old + 4 >= cf_label_limit()) return;

    /* Rebuild core in s_inl_buf[], replacing each backedge OP_JMP with a cloned dispatch */
    uint32_t out_cnt = 0;
    for (uint32_t i = start; i < end; i++) {
        Node n = g_cf.nodes[i];
        if (n.flags & FLAG_DEAD) { s_caller_map[i] = WIRE_NONE; continue; }
        if (i > sw_pos && n.op == OP_JMP &&
            ((uint32_t)n.imm == hdr_lbl || (tramp_lbl >= 0 && n.imm == tramp_lbl))) {
            s_caller_map[i] = WIRE_NONE;
            uint32_t int_lbl_new[4];
            for (int m = 0; m < n_int_old; m++) int_lbl_new[m] = cf_new_label(0);
            for (uint32_t k = hdr_pos + 1; k <= sw_pos; k++) {
                Node kn = g_cf.nodes[k];
                if ((kn.flags & FLAG_DEAD) || kn.op == OP_NOP) { s_cal_map[k] = WIRE_NONE; continue; }
                if (kn.op == OP_LABEL || is_opt_branch(kn.op)) {
                    for (int m = 0; m < n_int_old; m++) {
                        if ((uint32_t)kn.imm == int_lbl_old[m]) { kn.imm = (int32_t)int_lbl_new[m]; break; }
                    }
                }
                if (kn.in0 != WIRE_NONE) kn.in0 = s_cal_map[kn.in0];
                if (kn.in1 != WIRE_NONE) kn.in1 = s_cal_map[kn.in1];
                if (kn.in2 != WIRE_NONE) kn.in2 = s_cal_map[kn.in2];
                kn.reg = REG_NONE;
                s_cal_map[k] = (uint16_t)out_cnt;
                s_inl_buf[out_cnt++] = kn;
            }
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
    core->cold_start = 0;
    core->end_node   = base + out_cnt;
}

/* ============================================================================
 * Pass 3b: Associative Self-Recursion Accumulator Loopify (TRE)
 * Converts associative integer accumulator recursion:
 *     return expr + f(a...);   (or *, |, ^; e.g. fib(n-1)+fib(n-2), n*fact(n-1))
 * into an iterative accumulator loop (cuts fib calls by 50%, turns fact/sum
 * into 0-call loops!).
 * ============================================================================ */
static bool pass_tail_accum_loop(uint32_t cid) {
    if (g_cf.cli_flags & CLI_VERILOG) return false;
    IPCore *core = &g_cf.cores[cid];
    if (!core->is_defined || core->local_mem_bytes > 0 || cf_preemptible_function(core)) return false;
    if (ty_is_float(core->ret_type) || (core->ret_type.base == TY_VOID && core->ret_type.ptr_depth == 0)) return false;
    if (core->num_params == 0 || core->num_params > 6 || core->num_locals + 1 >= MAX_LOCALS) return false;

    uint32_t start = core->start_node;
    uint32_t end   = core->end_node;
    if (end <= start || (end - start) + 32 >= INLINE_BUF_CAP) return false;

    /* Count wire uses in core */
    for (uint32_t i = start; i < end; i++) s_dsp_uses[i] = 0;
    for (uint32_t i = start; i < end; i++) {
        const Node *n = &g_cf.nodes[i];
        if (n->flags & FLAG_DEAD) continue;
        if (n->op == OP_CORE_TAIL) return false;
        if (n->in0 != WIRE_NONE && n->in0 >= start && n->in0 < end) s_dsp_uses[n->in0]++;
        if (n->in1 != WIRE_NONE && n->in1 >= start && n->in1 < end) s_dsp_uses[n->in1]++;
        if (n->in2 != WIRE_NONE && n->in2 >= start && n->in2 < end) s_dsp_uses[n->in2]++;
    }

    typedef struct {
        uint32_t ret_pos;
        uint32_t call_pos;
        uint32_t arg_start;
        uint16_t other_w;
    } TailSite;
    TailSite sites[8];
    int      n_sites = 0;
    int      n_base  = 0;
    uint8_t  acc_op  = 0;
    uint8_t  ext_op  = 0;

    for (uint32_t i = start; i < end; i++) {
        const Node *n = &g_cf.nodes[i];
        if ((n->flags & FLAG_DEAD) || n->op != OP_RET) continue;
        if (n->in0 == WIRE_NONE) return false;

        uint16_t rv = n->in0;
        uint8_t  this_ext = 0;
        if (rv >= start && rv < i &&
            (g_cf.nodes[rv].op == OP_SXTW || g_cf.nodes[rv].op == OP_UXTW) &&
            s_dsp_uses[rv] == 1) {
            this_ext = g_cf.nodes[rv].op;
            rv = g_cf.nodes[rv].in0;
        }
        bool matched = false;
        if (rv >= start && rv < i && s_dsp_uses[rv] == 1 && !(g_cf.nodes[rv].flags & FLAG_FLOAT)) {
            uint8_t rop = g_cf.nodes[rv].op;
            if (rop == OP_ADD || rop == OP_MUL || rop == OP_OR || rop == OP_XOR) {
                uint16_t a = g_cf.nodes[rv].in0, b = g_cf.nodes[rv].in1;
                uint16_t cw = WIRE_NONE, ow = WIRE_NONE;
                if (b >= start && b < rv && g_cf.nodes[b].op == OP_CORE_CALL &&
                    (uint32_t)g_cf.nodes[b].imm == cid && s_dsp_uses[b] == 1) {
                    cw = b; ow = a;
                } else if (a >= start && a < rv && g_cf.nodes[a].op == OP_CORE_CALL &&
                           (uint32_t)g_cf.nodes[a].imm == cid && s_dsp_uses[a] == 1) {
                    cw = a; ow = b;
                }
                if (cw != WIRE_NONE && ow != WIRE_NONE && ow < cw) {
                    /* Walk backwards from cw to find contiguous OP_ARG bundle */
                    uint32_t as = cw;
                    while (as > start) {
                        const Node *pn = &g_cf.nodes[as - 1];
                        if (pn->flags & FLAG_DEAD) { as--; continue; }
                        if (pn->op == OP_ARG) { as--; continue; }
                        break;
                    }
                    /* Verify ow was computed BEFORE arg bundle, and nothing side-effecting lies in (cw..i) */
                    bool clean = (ow < as);
                    for (uint32_t k = cw + 1; k < i && clean; k++) {
                        const Node *kn = &g_cf.nodes[k];
                        if (kn->flags & FLAG_DEAD) continue;
                        if (k == rv || k == n->in0) continue;
                        clean = false;
                    }
                    if (clean && n_sites < 8) {
                        if (n_sites == 0) { acc_op = rop; ext_op = this_ext; }
                        else if (acc_op != rop || ext_op != this_ext) return false;
                        sites[n_sites].ret_pos   = i;
                        sites[n_sites].call_pos  = cw;
                        sites[n_sites].arg_start = as;
                        sites[n_sites].other_w   = ow;
                        n_sites++;
                        matched = true;
                    }
                }
            }
        }
        if (!matched) n_base++;
    }

    if (n_sites == 0 || n_base == 0 || g_cf.label_count + 1 >= cf_label_limit()) return false;
    if (g_cf.node_count + (end - start) * 2 + 48 >= MAX_NODES) return false;

    /* Check if the function has a rotatable single-entry base-case guard:
     *   [entry pure ops] -> br(cond, rec_lbl) -> [base pure ops] -> RET -> LABEL(rec_lbl) -> ... -> tail_site (last)
     * When rotatable, emit the entry guard before acc init (preserving shrink-wrapping),
     * place loop_lbl after acc init, and rotate the guard to the loop latch so each
     * iteration executes a single conditional backedge with zero unconditional JMPs. */
    bool rotatable = false;
    uint32_t rot_br_pos = 0, rot_base_ret = 0, rot_rec_lbl_pos = 0;
    if (n_sites == 1 && n_base == 1 && (end - start) * 2 + 48 < INLINE_BUF_CAP) {
        uint32_t br_p = UINT32_MAX, ret_p = UINT32_MAX, lbl_p = UINT32_MAX;
        bool ok = true;
        for (uint32_t i = start; i < end && ok; i++) {
            const Node *n = &g_cf.nodes[i];
            if ((n->flags & FLAG_DEAD) || n->op == OP_NOP) continue;
            uint8_t op = n->op;
            if (br_p == UINT32_MAX) {
                if (op == OP_BR_CMP_IMM || op == OP_BR_CMP || op == OP_BRZ || op == OP_BRNZ) {
                    br_p = i;
                } else if (op == OP_LABEL || op == OP_CORE_CALL || op == OP_EXTERN_CALL ||
                           op == OP_CALL_IND || op == OP_MEM_ST || op == OP_FFLOP_WR ||
                           op == OP_X87 ||
                           op == OP_RET || op == OP_JMP || op == OP_JMP_IND || op == OP_SWITCH_TBL || op == OP_BR_FCMP) {
                    ok = false;
                }
            } else if (ret_p == UINT32_MAX) {
                if (op == OP_RET) {
                    ret_p = i;
                } else if (op == OP_LABEL || op == OP_CORE_CALL || op == OP_EXTERN_CALL ||
                           op == OP_CALL_IND || op == OP_MEM_ST || op == OP_FFLOP_WR ||
                           op == OP_X87 || is_opt_branch(op)) {
                    ok = false;
                }
            } else {
                if (op == OP_LABEL && n->imm == g_cf.nodes[br_p].imm) {
                    lbl_p = i;
                } else {
                    ok = false;
                }
                break;
            }
        }
        /* Tail site must be the last live node in the core */
        if (ok && lbl_p != UINT32_MAX && sites[0].arg_start > lbl_p) {
            for (uint32_t i = sites[0].ret_pos + 1; i < end; i++) {
                const Node *n = &g_cf.nodes[i];
                if (!(n->flags & FLAG_DEAD) && n->op != OP_NOP) { ok = false; break; }
            }
        } else {
            ok = false;
        }
        /* Any wire defined before lbl_p and used after lbl_p must be OP_FFLOP_RD or OP_CONST */
        if (ok) {
            for (uint32_t i = lbl_p + 1; i < end && ok; i++) {
                const Node *n = &g_cf.nodes[i];
                if ((n->flags & FLAG_DEAD) || n->op == OP_NOP) continue;
                uint16_t ins[3] = { n->in0, n->in1, n->in2 };
                for (int k = 0; k < 3; k++) {
                    uint16_t w = ins[k];
                    if (w != WIRE_NONE && w >= start && w < lbl_p) {
                        uint8_t wop = g_cf.nodes[w].op;
                        if (wop != OP_FFLOP_RD && wop != OP_CONST) { ok = false; break; }
                    }
                }
            }
        }
        if (ok) {
            rotatable = true;
            rot_br_pos = br_p;
            rot_base_ret = ret_p;
            rot_rec_lbl_pos = lbl_p;
        }
    }

    uint16_t acc_slot = cf_add_core_slot(core, (FlopSlot){0});
    cf_flop_count(core, 0);
    uint32_t loop_lbl = cf_new_label(0);

    uint32_t out_cnt = 0;
    if (rotatable) {
        /* 1. Entry guard [start .. rot_base_ret] (no acc needed: acc == identity on entry) */
        for (uint32_t i = start; i <= rot_base_ret; i++) {
            Node n = g_cf.nodes[i];
            if (n.flags & FLAG_DEAD) { s_caller_map[i] = WIRE_NONE; continue; }
            if (n.in0 != WIRE_NONE) n.in0 = s_caller_map[n.in0];
            if (n.in1 != WIRE_NONE) n.in1 = s_caller_map[n.in1];
            if (n.in2 != WIRE_NONE) n.in2 = s_caller_map[n.in2];
            n.reg = REG_NONE;
            s_caller_map[i] = (uint16_t)out_cnt;
            s_inl_buf[out_cnt++] = n;
        }
        /* 2. Preheader: LABEL(rec_lbl), acc_slot = identity, LABEL(loop_lbl) */
        inl_emit(&out_cnt, OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE,
                 g_cf.nodes[rot_rec_lbl_pos].imm);
        uint16_t w_id = inl_emit(&out_cnt, OP_CONST, FLAG_PURE | FLAG_NONNEG, 0,
                                 WIRE_NONE, WIRE_NONE, WIRE_NONE,
                                 (int32_t)cf_add_const(acc_op == OP_MUL ? 1 : 0));
        inl_emit(&out_cnt, OP_FFLOP_WR, 0, 0, w_id, WIRE_NONE, WIRE_NONE, (int32_t)acc_slot);
        inl_emit(&out_cnt, OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)loop_lbl);

        /* Re-materialize any entry FFLOP_RD / CONST wires used inside the loop body */
        for (uint32_t i = start; i < rot_rec_lbl_pos; i++) {
            const Node *en = &g_cf.nodes[i];
            if ((en->flags & FLAG_DEAD) || (en->op != OP_FFLOP_RD && en->op != OP_CONST)) continue;
            bool used_in_body = false;
            for (uint32_t j = rot_rec_lbl_pos + 1; j < end; j++) {
                const Node *bn = &g_cf.nodes[j];
                if (bn->flags & FLAG_DEAD) continue;
                if (bn->in0 == i || bn->in1 == i || bn->in2 == i) { used_in_body = true; break; }
            }
            if (used_in_body) {
                Node cn = *en;
                cn.in0 = cn.in1 = cn.in2 = WIRE_NONE;
                cn.reg = REG_NONE;
                s_caller_map[i] = (uint16_t)out_cnt;
                s_inl_buf[out_cnt++] = cn;
            }
        }

        /* 3. Loop body [rot_rec_lbl_pos + 1 .. sites[0].arg_start - 1] */
        for (uint32_t i = rot_rec_lbl_pos + 1; i < sites[0].arg_start; i++) {
            Node n = g_cf.nodes[i];
            if (n.flags & FLAG_DEAD) { s_caller_map[i] = WIRE_NONE; continue; }
            if (n.in0 != WIRE_NONE) n.in0 = s_caller_map[n.in0];
            if (n.in1 != WIRE_NONE) n.in1 = s_caller_map[n.in1];
            if (n.in2 != WIRE_NONE) n.in2 = s_caller_map[n.in2];
            n.reg = REG_NONE;
            if (out_cnt >= INLINE_BUF_CAP) return false;
            s_caller_map[i] = (uint16_t)out_cnt;
            s_inl_buf[out_cnt++] = n;
        }

        /* 4. Tail site: update acc_slot and param slots */
        uint16_t arg_w[8];
        for (int p = 0; p < 8; p++) arg_w[p] = WIRE_NONE;
        for (uint32_t k = sites[0].arg_start; k < sites[0].call_pos; k++) {
            const Node *an = &g_cf.nodes[k];
            if (!(an->flags & FLAG_DEAD) && an->op == OP_ARG) {
                uint8_t ridx = an->aux & ~ARG_QUAD;
                uint8_t pi = 0, pf = 0;
                bool afp = (an->flags & FLAG_FLOAT) != 0;
                for (uint8_t p = 0; p < core->num_params; p++) {
                    bool pfp = (core->slots[p].is_fp != 0);
                    uint8_t want = pfp ? pf++ : pi++;
                    if (pfp == afp && want == ridx) {
                        arg_w[p] = s_caller_map[an->in0];
                        break;
                    }
                }
            }
        }
        uint16_t w_acc = inl_emit(&out_cnt, OP_FFLOP_RD, FLAG_PURE, 0,
                                  WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)acc_slot);
        uint16_t w_upd = inl_emit(&out_cnt, acc_op, FLAG_PURE, 0,
                                  w_acc, s_caller_map[sites[0].other_w], WIRE_NONE, 0);
        if (ext_op) {
            w_upd = inl_emit(&out_cnt, ext_op, FLAG_PURE, 0, w_upd, WIRE_NONE, WIRE_NONE, 0);
        }
        inl_emit(&out_cnt, OP_FFLOP_WR, 0, 0, w_upd, WIRE_NONE, WIRE_NONE, (int32_t)acc_slot);
        for (uint8_t p = 0; p < core->num_params; p++) {
            if (arg_w[p] != WIRE_NONE) {
                uint8_t fl = core->slots[p].is_fp
                             ? (FLAG_FLOAT | (core->slots[p].is_f32 ? FLAG_F32 : 0)) : 0;
                inl_emit(&out_cnt, OP_FFLOP_WR, fl, 0, arg_w[p], WIRE_NONE, WIRE_NONE, (int32_t)p);
            }
        }

        /* 5. Rotated latch: re-evaluate entry guard on updated params -> branch to loop_lbl,
         *    else fall through directly into acc_op(acc_slot, base_val) + OP_RET. */
        for (uint32_t i = start; i <= rot_base_ret; i++) {
            Node n = g_cf.nodes[i];
            if (n.flags & FLAG_DEAD) { s_caller_map[i] = WIRE_NONE; continue; }
            if (i == rot_br_pos) {
                if (n.in0 != WIRE_NONE) n.in0 = s_caller_map[n.in0];
                if (n.in1 != WIRE_NONE) n.in1 = s_caller_map[n.in1];
                if (n.in2 != WIRE_NONE) n.in2 = s_caller_map[n.in2];
                n.imm = (int32_t)loop_lbl;
                n.reg = REG_NONE;
                if (out_cnt >= INLINE_BUF_CAP) return false;
                s_caller_map[i] = (uint16_t)out_cnt;
                s_inl_buf[out_cnt++] = n;
                continue;
            }
            if (i == rot_base_ret) {
                uint16_t wa = inl_emit(&out_cnt, OP_FFLOP_RD, FLAG_PURE, 0,
                                       WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)acc_slot);
                uint16_t wf = inl_emit(&out_cnt, acc_op, FLAG_PURE, 0,
                                       wa, s_caller_map[n.in0], WIRE_NONE, 0);
                if (ext_op) {
                    wf = inl_emit(&out_cnt, ext_op, FLAG_PURE, 0, wf, WIRE_NONE, WIRE_NONE, 0);
                }
                inl_emit(&out_cnt, OP_RET, n.flags & (FLAG_FLOAT | FLAG_F32), 0,
                         wf, WIRE_NONE, WIRE_NONE, 0);
                continue;
            }
            if (n.in0 != WIRE_NONE) n.in0 = s_caller_map[n.in0];
            if (n.in1 != WIRE_NONE) n.in1 = s_caller_map[n.in1];
            if (n.in2 != WIRE_NONE) n.in2 = s_caller_map[n.in2];
            n.reg = REG_NONE;
            if (out_cnt >= INLINE_BUF_CAP) return false;
            s_caller_map[i] = (uint16_t)out_cnt;
            s_inl_buf[out_cnt++] = n;
        }
    } else {
        uint16_t w_id = inl_emit(&out_cnt, OP_CONST, FLAG_PURE | FLAG_NONNEG, 0,
                                 WIRE_NONE, WIRE_NONE, WIRE_NONE,
                                 (int32_t)cf_add_const(acc_op == OP_MUL ? 1 : 0));
        inl_emit(&out_cnt, OP_FFLOP_WR, 0, 0, w_id, WIRE_NONE, WIRE_NONE, (int32_t)acc_slot);
        inl_emit(&out_cnt, OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)loop_lbl);

        for (uint32_t i = start; i < end; i++) {
            Node n = g_cf.nodes[i];
            if (n.flags & FLAG_DEAD) { s_caller_map[i] = WIRE_NONE; continue; }

            /* Check if i starts a tail-accum site */
            int hit = -1;
            for (int s = 0; s < n_sites; s++) {
                if (i == sites[s].arg_start) { hit = s; break; }
            }
            if (hit >= 0) {
                uint16_t arg_w[8];
                for (int p = 0; p < 8; p++) arg_w[p] = WIRE_NONE;
                for (uint32_t k = sites[hit].arg_start; k < sites[hit].call_pos; k++) {
                    const Node *an = &g_cf.nodes[k];
                    if (!(an->flags & FLAG_DEAD) && an->op == OP_ARG) {
                        uint8_t ridx = an->aux & ~ARG_QUAD;
                        /* Find param slot corresponding to integer/fp ridx */
                        uint8_t pi = 0, pf = 0;
                        bool afp = (an->flags & FLAG_FLOAT) != 0;
                        for (uint8_t p = 0; p < core->num_params; p++) {
                            bool pfp = (core->slots[p].is_fp != 0);
                            uint8_t want = pfp ? pf++ : pi++;
                            if (pfp == afp && want == ridx) {
                                arg_w[p] = s_caller_map[an->in0];
                                break;
                            }
                        }
                    }
                }
                /* acc = acc_op(acc, other); param_p = arg_w[p]; goto loop_lbl; */
                uint16_t w_acc = inl_emit(&out_cnt, OP_FFLOP_RD, FLAG_PURE, 0,
                                          WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)acc_slot);
                uint16_t w_upd = inl_emit(&out_cnt, acc_op, FLAG_PURE, 0,
                                          w_acc, s_caller_map[sites[hit].other_w], WIRE_NONE, 0);
                if (ext_op) {
                    w_upd = inl_emit(&out_cnt, ext_op, FLAG_PURE, 0, w_upd, WIRE_NONE, WIRE_NONE, 0);
                }
                inl_emit(&out_cnt, OP_FFLOP_WR, 0, 0, w_upd, WIRE_NONE, WIRE_NONE, (int32_t)acc_slot);
                for (uint8_t p = 0; p < core->num_params; p++) {
                    if (arg_w[p] != WIRE_NONE) {
                        uint8_t fl = core->slots[p].is_fp
                                     ? (FLAG_FLOAT | (core->slots[p].is_f32 ? FLAG_F32 : 0)) : 0;
                        inl_emit(&out_cnt, OP_FFLOP_WR, fl, 0, arg_w[p], WIRE_NONE, WIRE_NONE, (int32_t)p);
                    }
                }
                inl_emit(&out_cnt, OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)loop_lbl);
                i = sites[hit].ret_pos;
                continue;
            }

            if (n.op == OP_RET && n.in0 != WIRE_NONE) {
                uint16_t w_acc = inl_emit(&out_cnt, OP_FFLOP_RD, FLAG_PURE, 0,
                                          WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)acc_slot);
                uint16_t w_fin = inl_emit(&out_cnt, acc_op, FLAG_PURE, 0,
                                          w_acc, s_caller_map[n.in0], WIRE_NONE, 0);
                if (ext_op) {
                    w_fin = inl_emit(&out_cnt, ext_op, FLAG_PURE, 0, w_fin, WIRE_NONE, WIRE_NONE, 0);
                }
                inl_emit(&out_cnt, OP_RET, n.flags & (FLAG_FLOAT | FLAG_F32), 0,
                         w_fin, WIRE_NONE, WIRE_NONE, 0);
                continue;
            }

            if (n.in0 != WIRE_NONE) n.in0 = s_caller_map[n.in0];
            if (n.in1 != WIRE_NONE) n.in1 = s_caller_map[n.in1];
            if (n.in2 != WIRE_NONE) n.in2 = s_caller_map[n.in2];
            n.reg = REG_NONE;
            if (out_cnt >= INLINE_BUF_CAP) return false;
            s_caller_map[i] = (uint16_t)out_cnt;
            s_inl_buf[out_cnt++] = n;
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
    core->has_tail_call = 1;    /* the loopified recursion re-enters via body_offset */
    g_cf.stat_tail_calls++;
    return true;
}

/* CFG peephole cleanup: fallthrough jump elimination and branch-over-jump inversion.
 * Excludes OP_BR_FCMP so IEEE-754 NaN ordering semantics are never altered. */
static CF_SCRATCH(uint32_t, s_cfg_lbl_jmp, MAX_LABELS);
static CF_SCRATCH(uint8_t, s_cfg_lbl_ref, MAX_LABELS);

static void pass_cfg_peephole(IPCore *core) {
    if ((g_cf.cli_flags & CLI_VERILOG) || core->label_addresses) return;
    uint32_t start = core->start_node, end = core->end_node;
    if (end <= start) return;

    /* Thread jump-to-jump trampolines: if OP_LABEL L1 is immediately followed
     * by OP_JMP L2, rewrite branches/jumps targeting L1 to target L2 directly. */
    for (uint32_t i = start; i < end; i++) {
        const Node *n = &g_cf.nodes[i];
        if (!(n->flags & FLAG_DEAD) && n->op == OP_LABEL) s_cfg_lbl_jmp[n->imm] = UINT32_MAX;
    }
    for (uint32_t i = start; i < end; i++) {
        const Node *n = &g_cf.nodes[i];
        if ((n->flags & FLAG_DEAD) || n->op != OP_LABEL) continue;
        uint32_t k = i + 1;
        while (k < end && ((g_cf.nodes[k].flags & FLAG_DEAD) ||
                           g_cf.nodes[k].op == OP_NOP || g_cf.nodes[k].op == OP_LABEL)) k++;
        if (k < end && g_cf.nodes[k].op == OP_JMP && (uint32_t)g_cf.nodes[k].imm != (uint32_t)n->imm) {
            s_cfg_lbl_jmp[n->imm] = (uint32_t)g_cf.nodes[k].imm;
        }
    }
    for (uint32_t i = start; i < end; i++) {
        Node *n = &g_cf.nodes[i];
        if ((n->flags & FLAG_DEAD) || n->op == OP_NOP) continue;
        if (n->op == OP_JMP || n->op == OP_BRZ || n->op == OP_BRNZ ||
            n->op == OP_BR_CMP || n->op == OP_BR_CMP_IMM || n->op == OP_BR_FCMP) {
            uint32_t tgt = (uint32_t)n->imm;
            for (int depth = 0; depth < 8 && tgt < MAX_LABELS && s_cfg_lbl_jmp[tgt] != UINT32_MAX; depth++) {
                uint32_t next = s_cfg_lbl_jmp[tgt];
                if (next == tgt) break;
                tgt = next;
            }
            n->imm = (int32_t)tgt;
        }
    }
    /* Drop unreferenced labels so dead trampoline blocks are pruned below */
    memset(s_cfg_lbl_ref, 0, g_cf.label_count * sizeof(*s_cfg_lbl_ref));
    bool has_indirect_br = false;
    for (uint32_t i = start; i < end; i++) {
        const Node *n = &g_cf.nodes[i];
        if ((n->flags & FLAG_DEAD) || n->op == OP_NOP) continue;
        if (n->op == OP_SWITCH_TBL || n->op == OP_JMP_IND) {
            has_indirect_br = true;
        } else if ((n->op == OP_JMP || n->op == OP_BRZ || n->op == OP_BRNZ ||
                    n->op == OP_BR_CMP || n->op == OP_BR_CMP_IMM || n->op == OP_BR_FCMP ||
                    n->op == OP_LABEL_ADDR) && (uint32_t)n->imm < MAX_LABELS) {
            s_cfg_lbl_ref[n->imm] = 1;
        }
    }
    if (!has_indirect_br) {
        for (uint32_t i = start; i < end; i++) {
            Node *n = &g_cf.nodes[i];
            if (!(n->flags & FLAG_DEAD) && n->op == OP_LABEL &&
                (uint32_t)n->imm < MAX_LABELS && !s_cfg_lbl_ref[n->imm]) {
                n->op = OP_NOP; n->flags |= FLAG_DEAD;
            }
        }
    }

    /* Prune unreachable non-label nodes immediately following an unconditional
     * terminator (OP_JMP, OP_RET, OP_CORE_TAIL) up to the next OP_LABEL. */
    for (uint32_t i = start; i < end; i++) {
        Node *n = &g_cf.nodes[i];
        if ((n->flags & FLAG_DEAD) || n->op == OP_NOP) continue;
        if (n->op == OP_JMP || n->op == OP_RET || n->op == OP_CORE_TAIL) {
            uint32_t k = i + 1;
            while (k < end) {
                Node *kn = &g_cf.nodes[k];
                if ((kn->flags & FLAG_DEAD) || kn->op == OP_NOP) { k++; continue; }
                if (kn->op == OP_LABEL) break;
                kn->op = OP_NOP; kn->in0 = kn->in1 = kn->in2 = WIRE_NONE;
                kn->flags |= FLAG_DEAD;
                k++;
            }
        }
    }

    for (uint32_t i = start; i < end; i++) {
        Node *n = &g_cf.nodes[i];
        if ((n->flags & FLAG_DEAD) || n->op == OP_NOP) continue;

        uint32_t j = i + 1;
        while (j < end && ((g_cf.nodes[j].flags & FLAG_DEAD) || g_cf.nodes[j].op == OP_NOP)) j++;
        if (j >= end) continue;

        Node *jn = &g_cf.nodes[j];
        if (n->op == OP_JMP || n->op == OP_BRZ || n->op == OP_BRNZ ||
            n->op == OP_BR_CMP || n->op == OP_BR_CMP_IMM || n->op == OP_BR_FCMP) {
            /* Eliminate fall-through branch whose target appears among consecutive following labels */
            bool fell_through = false;
            for (uint32_t m = j; m < end; m++) {
                const Node *mn = &g_cf.nodes[m];
                if ((mn->flags & FLAG_DEAD) || mn->op == OP_NOP) continue;
                if (mn->op == OP_LABEL) {
                    if (mn->imm == n->imm) {
                        n->op = OP_NOP; n->in0 = n->in1 = n->in2 = WIRE_NONE;
                        n->flags |= FLAG_DEAD;
                        fell_through = true;
                        break;
                    }
                    continue;
                }
                break;
            }
            if (fell_through || n->op == OP_JMP) continue;
        }

        if (n->op == OP_BRZ || n->op == OP_BRNZ ||
            n->op == OP_BR_CMP || n->op == OP_BR_CMP_IMM) {
            if (jn->op != OP_JMP) continue;
            uint32_t k = j + 1;
            while (k < end && ((g_cf.nodes[k].flags & FLAG_DEAD) || g_cf.nodes[k].op == OP_NOP)) k++;
            if (k >= end) continue;
            const Node *kn = &g_cf.nodes[k];
            if (kn->op == OP_LABEL && kn->imm == n->imm) {
                if (n->op == OP_BRZ) n->op = OP_BRNZ;
                else if (n->op == OP_BRNZ) n->op = OP_BRZ;
                else n->aux = invert_cc(n->aux);
                n->imm = jn->imm;
                jn->op = OP_NOP; jn->in0 = jn->in1 = jn->in2 = WIRE_NONE;
                jn->flags |= FLAG_DEAD;
            }
        }
    }
}

/* ============================================================================
 * Pass: Scalar Replacement of Aggregates (SROA)
 * Promotes non-escaping, type-consistent fixed-offset stack slots/fields
 * into Flip-Flop registers (FlopSlot), eliminating stack frame traffic and
 * unlocking leaf inlining + frameless returns.
 * ============================================================================ */
#define SROA_MAX_BASES  64
#define SROA_MAX_SLICES 64

/* Resolve `w` to a live OP_STACK_ADDR wire, looking through one OP_COPY.
 * The synthesizer materialises a stack base once and COPYs it per access, so
 * every `a[i]` reaches the memory op as STACK_ADDR -> COPY -> MEM_*; without
 * this the base looks address-taken and pass_sroa never promotes an array. */
static uint32_t sroa_base_wire(const Node *nodes, uint32_t start, uint32_t end, uint16_t w) {
    if (w == WIRE_NONE || w < start || w >= end) return WIRE_NONE;
    const Node *n = &nodes[w];
    if (n->flags & FLAG_DEAD) return WIRE_NONE;
    if (n->op == OP_STACK_ADDR) return w;
    if (n->op == OP_COPY && n->in0 >= start && n->in0 < end) {
        const Node *s = &nodes[n->in0];
        if (!(s->flags & FLAG_DEAD) && s->op == OP_STACK_ADDR) return n->in0;
    }
    return WIRE_NONE;
}

/* True when no use of `w` is anything other than a direct-frame memory base
 * (in0 of a MEM_LD / MEM_ST carrying an immediate offset).  Only then is
 * copying the base out harmless -- i.e. the address never really escapes.
 * A copy with no uses at all is dead and equally harmless. */
static bool sroa_wire_only_mem_base(const Node *nodes, uint32_t start, uint32_t end, uint16_t w) {
    for (uint32_t i = start; i < end; i++) {
        const Node *n = &nodes[i];
        if (n->flags & FLAG_DEAD) continue;
        uint16_t ops[3] = { n->in0, n->in1, n->in2 };
        for (int k = 0; k < 3; k++) {
            if (ops[k] != w) continue;
            if (k != 0) return false;
            if (n->op != OP_MEM_LD && n->op != OP_MEM_ST) return false;
            if (n->in1 != WIRE_NONE || n->imm < 0) return false;
        }
    }
    return true;
}

static bool pass_sroa(IPCore *core) {
    const bool sroa_dbg = getenv("CF_SROA_DEBUG") != NULL;
#define SROA_LOG(...) do { if (sroa_dbg) { fprintf(stderr, "[sroa %s] ", core->name); \
                           fprintf(stderr, __VA_ARGS__); } } while (0)
    /* A quad parameter is initialized by the prologue, not by IR, so its
     * stack object can look read-before-write here; promoting it would read
     * uninitialized flip-flops. */
    for (uint8_t p = 0; p < core->num_params; p++)
        if (ty_is_quad(g_cf.param_types[core->param_offset + p])) return false;
    if (core->local_mem_bytes == 0 || core->dynamic_stack || core->label_addresses ||
        core->uses_va_start || core->has_tail_call || (g_cf.cli_flags & CLI_VERILOG)) {
        SROA_LOG("skip: lmem=%u dyn=%d lbladdr=%d va=%d tail=%d\n",
                 core->local_mem_bytes, core->dynamic_stack, core->label_addresses,
                 core->uses_va_start, core->has_tail_call);
        return false;
    }
    uint32_t start = core->start_node, end = core->end_node;
    if (end <= start || (end - start) + 32 >= INLINE_BUF_CAP ||
        g_cf.node_count + (end - start) + 32 >= MAX_NODES) {
        return false;
    }

    int32_t bases[SROA_MAX_BASES];
    uint8_t base_tainted[SROA_MAX_BASES];
    int n_bases = 0;
    bool has_stack_addr = false;

    for (uint32_t i = start; i < end; i++) {
        const Node *n = &g_cf.nodes[i];
        if ((n->flags & FLAG_DEAD) || n->op != OP_STACK_ADDR) continue;
        has_stack_addr = true;
        if (n->imm < 0) return false;
        int k = 0;
        while (k < n_bases && bases[k] != n->imm) k++;
        if (k == n_bases) {
            if (n_bases >= SROA_MAX_BASES) return false;
            bases[n_bases] = n->imm;
            base_tainted[n_bases] = 0;
            n_bases++;
        }
    }
    if (!has_stack_addr) return false;

    /* Sort bases ascending so each untainted base owns [bases[b], bases[b+1]). */
    for (int i = 1; i < n_bases; i++) {
        int32_t v = bases[i];
        int j = i - 1;
        while (j >= 0 && bases[j] > v) {
            bases[j + 1] = bases[j];
            j--;
        }
        bases[j + 1] = v;
    }

    /* OP_X86_ASM_STORE writes an inline-asm operand home straight to the
     * frame: it carries the offset in `imm` instead of taking a STACK_ADDR
     * operand, so the scan above never sees that store.  Taint any base
     * whose range covers such an offset - promoting it would leave the asm
     * store on the stack while the load reads an uninitialized flop
     * (irq_save()'s saved EFLAGS came back as garbage and klog_capture()
     * restored a corrupt EFLAGS). */
    for (uint32_t i = start; i < end; i++) {
        const Node *n = &g_cf.nodes[i];
        if ((n->flags & FLAG_DEAD) || n->op != OP_X86_ASM_STORE || n->imm < 0) continue;
        for (int b = 0; b < n_bases; b++) {
            int64_t lo = bases[b];
            int64_t hi = (b + 1 < n_bases) ? (int64_t)bases[b + 1]
                                           : (int64_t)core->local_mem_bytes;
            if ((int64_t)n->imm >= lo && (int64_t)n->imm < hi) {
                base_tainted[b] = 1;
                break;
            }
        }
    }

    /* Any non-direct use of an OP_STACK_ADDR taints that stack base offset. */
    for (uint32_t i = start; i < end; i++) {
        const Node *n = &g_cf.nodes[i];
        if (n->flags & FLAG_DEAD) continue;
        uint16_t ops[3] = { n->in0, n->in1, n->in2 };
        for (int k = 0; k < 3; k++) {
            uint16_t w = ops[k];
            if (w == WIRE_NONE || w < start || w >= end) continue;
            const Node *wn = &g_cf.nodes[w];
            if ((wn->flags & FLAG_DEAD) || wn->op != OP_STACK_ADDR) continue;
            bool ok;
            if (n->op == OP_COPY && k == 0) {
                /* base -> COPY: legal when the copy only ever feeds a base. */
                ok = sroa_wire_only_mem_base(g_cf.nodes, start, end, (uint16_t)i);
            } else {
                ok = (n->op == OP_MEM_LD || n->op == OP_MEM_ST) &&
                     k == 0 && w != n->in1 && w != n->in2 &&
                     n->in1 == WIRE_NONE && n->imm >= 0;
            }
            if (!ok) {
                if (sroa_dbg)
                    SROA_LOG("taint base(off=%d) via w%u op=%s k=%d in1=%d in2=%d imm=%d\n",
                             (int)wn->imm, i, cf_op_name(n->op), k, (int)n->in1,
                             (int)n->in2, (int)n->imm);
                for (int b = 0; b < n_bases; b++) {
                    if (bases[b] == wn->imm) { base_tainted[b] = 1; break; }
                }
            }
        }
    }

    typedef struct {
        int64_t off;
        uint8_t width;
        uint8_t mk;
        uint8_t is_fp;
        uint8_t is_f32;
        uint8_t bad;
        uint8_t promote;
        uint16_t slot;
        uint16_t hits;
    } SroaSlice;
    SroaSlice slices[SROA_MAX_SLICES];
    int n_slices = 0;

    for (uint32_t i = start; i < end; i++) {
        const Node *n = &g_cf.nodes[i];
        if ((n->flags & FLAG_DEAD) || (n->op != OP_MEM_LD && n->op != OP_MEM_ST)) continue;
        if (sroa_dbg)
            SROA_LOG("mem w%u op=%s in0=%d in1=%d in2=%d imm=%d aux=%u\n", i,
                     cf_op_name(n->op), (int)n->in0, (int)n->in1, (int)n->in2,
                     (int)n->imm, (unsigned)n->aux);
        if (n->in1 != WIRE_NONE || n->in0 == WIRE_NONE || n->in0 < start || n->in0 >= end) continue;
        uint16_t base_w = sroa_base_wire(g_cf.nodes, start, end, n->in0);
        if (base_w == WIRE_NONE) continue;
        const Node *bn = &g_cf.nodes[base_w];
        if ((bn->flags & FLAG_DEAD) || bn->op != OP_STACK_ADDR || n->imm < 0) continue;

        int b_idx = -1;
        for (int b = 0; b < n_bases; b++) {
            if (bases[b] == bn->imm) { b_idx = b; break; }
        }
        if (b_idx < 0 || base_tainted[b_idx]) continue;

        uint8_t mk = MEM_AUX_KIND(n->aux);
        uint8_t width = cf_mem_width(mk);
        int64_t abs_off = (int64_t)bn->imm + (int64_t)n->imm;
        int64_t next_bound = (b_idx + 1 < n_bases) ? (int64_t)bases[b_idx + 1]
                                                   : (int64_t)core->local_mem_bytes;
        if (abs_off < 0 || abs_off + (int64_t)width > next_bound ||
            abs_off + (int64_t)width > (int64_t)core->local_mem_bytes) {
            base_tainted[b_idx] = 1;
            continue;
        }
        bool supported = (mk == MEM_I32 || mk == MEM_U32 || mk == MEM_I64 ||
                          mk == MEM_F32 || mk == MEM_F64);
        int found = -1;
        for (int s = 0; s < n_slices; s++) {
            if (slices[s].off == abs_off && slices[s].width == width && slices[s].mk == mk) {
                found = s;
                break;
            }
        }
        if (found >= 0) {
            if (!supported) slices[found].bad = 1;
            else slices[found].hits++;
        } else {
            if (n_slices >= SROA_MAX_SLICES) return false;
            SroaSlice *sl = &slices[n_slices++];
            sl->off     = abs_off;
            sl->width   = width;
            sl->mk      = mk;
            sl->is_fp   = (mk == MEM_F32 || mk == MEM_F64) ? 1 : 0;
            sl->is_f32  = (mk == MEM_F32) ? 1 : 0;
            sl->bad     = supported ? 0 : 1;
            sl->promote = 0;
            sl->slot    = 0;
            sl->hits    = 1;
        }
    }

    if (n_slices == 0) { SROA_LOG("no slices (bases=%d)\n", n_bases); return false; }

    /* Reject any overlapping slices or slices owned by a tainted base. */
    for (int a = 0; a < n_slices; a++) {
        for (int b = 0; b < n_bases; b++) {
            if (!base_tainted[b]) continue;
            int64_t lo = (int64_t)bases[b];
            int64_t hi = (b + 1 < n_bases) ? (int64_t)bases[b + 1] : (int64_t)core->local_mem_bytes;
            if (slices[a].off < hi && lo < slices[a].off + slices[a].width) {
                slices[a].bad = 1;
                break;
            }
        }
        for (int c = a + 1; c < n_slices; c++) {
            if (slices[a].off < slices[c].off + slices[c].width &&
                slices[c].off < slices[a].off + slices[a].width) {
                slices[a].bad = 1;
                slices[c].bad = 1;
            }
        }
    }

    /* Promote hottest clean slices, but only into the half of the register pool
     * the core is not already using.  Promoted slices compete with the core's
     * own temporaries, and the two failure modes are measurable: on ARM64
     * promoting 16 slices of a 36-double kernel costs 12.4 ms against 6.5 ms
     * for 8, and promoting into an already-saturated core (raytracer's `shade`
     * sits at 8/16 fp before SROA) turns 2.10 ms into 5.25 ms.  Keeping the
     * promoted set plus the existing slots inside half the pool leaves the
     * other half for operands and spilled-value scratch. */
    int sroa_int_pool = 8, sroa_fp_pool = 8;
    switch (g_cf.target_arch) {
    case ARCH_ARM64: sroa_int_pool = 12; sroa_fp_pool = 16; break;
    case ARCH_X64:   sroa_int_pool = 5;  sroa_fp_pool = 8;  break;
    case ARCH_RV64:  sroa_int_pool = 11; sroa_fp_pool = 12; break;
    default: break;
    }
    int sroa_int_bud = sroa_int_pool / 2;
    int sroa_fp_bud  = sroa_fp_pool  / 2;
    if (sroa_int_bud < 1) sroa_int_bud = 1;
    if (sroa_fp_bud  < 1) sroa_fp_bud  = 1;
    int promo_int = 0, promo_fp = 0, promoted = 0;
    while (core->num_locals < MAX_LOCALS) {
        int best = -1;
        uint16_t best_hits = 0;
        for (int s = 0; s < n_slices; s++) {
            if (slices[s].bad || slices[s].promote) continue;
            if (slices[s].is_fp ? (promo_fp >= sroa_fp_bud) : (promo_int >= sroa_int_bud)) continue;
            if (slices[s].hits > best_hits) {
                best_hits = slices[s].hits;
                best = s;
            }
        }
        if (best < 0) break;
        SroaSlice *sl = &slices[best];
        FlopSlot fs = {
            .is_fp = sl->is_fp, .is_f32 = sl->is_f32, .is_vec = 0,
            .phys = REG_NONE, .spill_idx = 0
        };
        sl->slot = cf_add_core_slot(core, fs);
        cf_flop_count(core, sl->is_fp);
        sl->promote = 1;
        promoted++;
        if (sl->is_fp) promo_fp++;
        else promo_int++;
    }
    {
        int n_bad = 0;
        for (int s = 0; s < n_slices; s++) if (slices[s].bad) n_bad++;
        int n_taint = 0;
        for (int b = 0; b < n_bases; b++) if (base_tainted[b]) n_taint++;
        SROA_LOG("bases=%d tainted=%d slices=%d bad=%d promoted=%d\n",
                 n_bases, n_taint, n_slices, n_bad, promoted);
    }
    if (promoted == 0) return false;

    /* Rewrite promoted MEM_LD / MEM_ST via s_inl_buf so 32-bit stores can insert SXTW/UXTW cleanly. */
    uint32_t out_cnt = 0;
    for (uint32_t i = start; i < end; i++) {
        Node n = g_cf.nodes[i];
        if (n.flags & FLAG_DEAD) { s_caller_map[i] = WIRE_NONE; continue; }
        int match = -1;
        if ((n.op == OP_MEM_LD || n.op == OP_MEM_ST) &&
            n.in1 == WIRE_NONE && n.in0 != WIRE_NONE && n.in0 >= start && n.in0 < end &&
            n.imm >= 0) {
            uint16_t bw = sroa_base_wire(g_cf.nodes, start, end, n.in0);
            if (bw != WIRE_NONE) {
                int64_t abs_off = (int64_t)g_cf.nodes[bw].imm + (int64_t)n.imm;
                uint8_t mk = MEM_AUX_KIND(n.aux);
                for (int s = 0; s < n_slices; s++) {
                    if (slices[s].promote && slices[s].off == abs_off && slices[s].mk == mk) {
                        match = s;
                        break;
                    }
                }
            }
        }
        if (match >= 0) {
            const SroaSlice *sl = &slices[match];
            if (out_cnt + 2 >= INLINE_BUF_CAP) return false;
            if (n.op == OP_MEM_LD) {
                uint8_t fl = FLAG_PURE | (sl->is_fp ? FLAG_FLOAT : 0u) | (sl->is_f32 ? FLAG_F32 : 0u);
                s_caller_map[i] = inl_emit(&out_cnt, OP_FFLOP_RD, fl, 0,
                                           WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)sl->slot);
            } else {
                uint16_t vw = s_caller_map[n.in2];
                if (sl->mk == MEM_I32) {
                    vw = inl_emit(&out_cnt, OP_SXTW, FLAG_PURE, 0, vw, WIRE_NONE, WIRE_NONE, 0);
                } else if (sl->mk == MEM_U32) {
                    vw = inl_emit(&out_cnt, OP_UXTW, FLAG_PURE, 0, vw, WIRE_NONE, WIRE_NONE, 0);
                }
                uint8_t wfl = (sl->is_fp ? FLAG_FLOAT : 0u) | (sl->is_f32 ? FLAG_F32 : 0u);
                s_caller_map[i] = inl_emit(&out_cnt, OP_FFLOP_WR, wfl, 0,
                                           vw, WIRE_NONE, WIRE_NONE, (int32_t)sl->slot);
            }
            continue;
        }
        if (out_cnt + 1 >= INLINE_BUF_CAP) return false;
        if (n.in0 != WIRE_NONE) n.in0 = s_caller_map[n.in0];
        if (n.in1 != WIRE_NONE) n.in1 = s_caller_map[n.in1];
        if (n.in2 != WIRE_NONE) n.in2 = s_caller_map[n.in2];
        n.reg = REG_NONE;
        s_caller_map[i] = (uint16_t)out_cnt;
        s_inl_buf[out_cnt++] = n;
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
    pass_dce(core->start_node, core->end_node);

    bool still_stack = false;
    for (uint32_t i = core->start_node; i < core->end_node; i++) {
        const Node *n = &g_cf.nodes[i];
        if (!(n->flags & FLAG_DEAD) &&
            (n->op == OP_STACK_ADDR || n->op == OP_ALLOCA || n->op == OP_VA_BASE)) {
            still_stack = true;
            break;
        }
    }
    if (!still_stack) core->local_mem_bytes = 0;
    return true;
}
