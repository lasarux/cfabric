/* ============================================================================
 * Small-Leaf IP Core Inlining (Netlist-to-Netlist Circuit Instantiation)
 * Inlines small pure-leaf functions (mandel_iter, clamp01, collatz_steps, ...)
 * directly into caller netlists so BOTH ARM64, x86-64, and Verilog benefit!
 * ============================================================================ */
#define INLINE_MAX_LEAF_NODES    160
#define INLINE_MAX_SINGLE_LEAF   260
#define INLINE_MAX_NONLEAF_NODES 48
#define INLINE_BUF_CAP           16384

static CF_SCRATCH(Node, s_inl_buf, INLINE_BUF_CAP);
static CF_SCRATCH(uint16_t, s_caller_map, MAX_NODES);
static CF_SCRATCH(uint16_t, s_cal_map, MAX_NODES);
static CF_SCRATCH(int32_t, s_lbl_remap, MAX_LABELS);

/* Call-site counts per core.  These used to be recomputed by scanning every
 * node of every core on each query, and core_is_inlinable() asks once per
 * OP_CORE_CALL in the caller -- so Round 2 was O(call-sites x whole-program)
 * and dominated compile time on multi-function translation units.  One pass
 * per rebuild, invalidated only when inlining actually rewrites the netlist,
 * which is exactly when the answer can change. */
static uint32_t s_callsite_cnt[MAX_CORES];
static uint8_t  s_core_addr_taken[MAX_CORES];
static bool     s_callsite_ready;

static void invalidate_callsite_counts(void) { s_callsite_ready = false; }

static void rebuild_callsite_counts(void) {
    memset(s_callsite_cnt, 0, sizeof(s_callsite_cnt));
    memset(s_core_addr_taken, 0, sizeof(s_core_addr_taken));
    for (uint32_t c = 0; c < g_cf.core_count; c++) {
        const IPCore *cr = &g_cf.cores[c];
        if (!cr->is_defined) continue;
        for (uint32_t i = cr->start_node; i < cr->end_node; i++) {
            const Node *n = &g_cf.nodes[i];
            if (n->flags & FLAG_DEAD) continue;
            if ((n->op == OP_CORE_CALL || n->op == OP_CORE_TAIL) &&
                (uint32_t)n->imm < MAX_CORES) {
                s_callsite_cnt[n->imm]++;
            } else if (n->op == OP_CORE_ADDR && n->aux == 0 && (uint32_t)n->imm < MAX_CORES) {
                s_core_addr_taken[n->imm] = 1;
            }
        }
    }
    uint32_t icnt = 0;
    const GlobalInit *inits = cf_global_initializers(&icnt);
    for (uint32_t i = 0; i < icnt; i++) {
        if (inits[i].sym_kind == INIT_CORE && inits[i].sym_id < MAX_CORES) {
            s_core_addr_taken[inits[i].sym_id] = 1;
        }
    }
    s_callsite_ready = true;
}

static uint32_t count_core_callsites(uint32_t cid) {
    if (!s_callsite_ready) rebuild_callsite_counts();
    return (cid < MAX_CORES) ? s_callsite_cnt[cid] : 0;
}

static uint32_t count_core_loops(const IPCore *c) {
    uint32_t loops = 0;
    for (uint32_t i = c->start_node; i < c->end_node; i++) {
        const Node *n = &g_cf.nodes[i];
        if (!(n->flags & FLAG_DEAD) && n->op == OP_LABEL) s_opt_lbl_pos[n->imm] = i;
    }
    for (uint32_t i = c->start_node; i < c->end_node; i++) {
        const Node *n = &g_cf.nodes[i];
        if (!(n->flags & FLAG_DEAD) &&
            (n->op == OP_JMP || n->op == OP_BRZ || n->op == OP_BRNZ ||
             n->op == OP_BR_CMP || n->op == OP_BR_CMP_IMM || n->op == OP_BR_FCMP)) {
            uint32_t t = s_opt_lbl_pos[n->imm];
            if (t >= c->start_node && t < i) loops++;
        }
    }
    return loops;
}

static bool is_opt_branch(uint8_t op);
CF_SCRATCH(uint32_t, g_cf_node_heat, MAX_NODES);
uint64_t g_cf_pgo_core_counts[CF_PGO_TABLE(MAX_CORES)];
uint64_t g_cf_pgo_lbl_counts[CF_PGO_TABLE(MAX_LABELS)];
uint64_t g_cf_pgo_br_taken[CF_PGO_TABLE(MAX_PGO_BRANCHES)];
uint64_t g_cf_pgo_br_not_taken[CF_PGO_TABLE(MAX_PGO_BRANCHES)];
uint16_t g_cf_pgo_br_core_id[CF_PGO_TABLE(MAX_PGO_BRANCHES)];
uint16_t g_cf_pgo_br_ordinal[CF_PGO_TABLE(MAX_PGO_BRANCHES)];
uint32_t g_cf_pgo_br_count = 0;
char     g_cf_pgo_gen_path[512];
char     g_cf_pgo_use_path[512];

typedef struct {
    char     name[64];
    uint64_t count;
} PgoCoreEntry;

typedef struct {
    char     core[64];
    uint32_t ordinal;
    uint64_t count;
} PgoLblEntry;

typedef struct {
    char     core[64];
    uint32_t ordinal;
    uint64_t taken;
    uint64_t not_taken;
} PgoBrEntry;

static PgoCoreEntry s_pgo_cores[CF_PGO_TABLE(MAX_CORES)];
static uint32_t     s_pgo_core_cnt = 0;
static PgoLblEntry  s_pgo_lbls[CF_PGO_TABLE(MAX_LABELS)];
static uint32_t     s_pgo_lbl_cnt = 0;
static PgoBrEntry   s_pgo_brs[CF_PGO_TABLE(MAX_PGO_BRANCHES)];
static uint32_t     s_pgo_br_cnt = 0;

/* Coverage of the last --heatmap report: how many loop headers actually
 * received a measured count.  A low ratio means the profile was trained on a
 * build whose layout differs and the map should be treated as approximate. */
static uint32_t     s_heat_pgo_loops_seen = 0;
static uint32_t     s_heat_pgo_loops_bound = 0;

void cf_pgo_save(const char *path) {
    FILE *f = fopen(path, "w");
    if (!f) {
        fprintf(stderr, "cfabric: warning: cannot write profile '%s'\n", path);
        return;
    }
    fprintf(f, "# CFabric PGO profile v2\n");
    for (uint32_t c = 0; c < g_cf.core_count; c++) {
        const IPCore *core = &g_cf.cores[c];
        if (core->no_profile || !cf_core_has_body(core)) continue;
        fprintf(f, "CORE %s %llu\n", core->name, (unsigned long long)g_cf_pgo_core_counts[c]);
        /* Loop counters are keyed by their ordinal among *loop headers* only.
         * Counting every label (the old key) made the ordinal depend on how
         * many straight-line labels a build happened to emit, so as soon as
         * heat-driven inlining changed the label layout between the training
         * build and the optimized build every count landed on the wrong label
         * (and usually on a label that is not a loop at all, which silently
         * disabled propagation and made a 12M-trip loop look cold). */
        uint32_t ord = 0;
        for (uint32_t i = core->start_node; i < core->end_node; i++) {
            const Node *n = &g_cf.nodes[i];
            if (!(n->flags & FLAG_DEAD) && n->op == OP_LABEL) {
                if (!cf_pnr_is_loop_header((uint32_t)n->imm, i)) continue;
                uint64_t cnt = (n->imm >= 0 && n->imm < MAX_LABELS) ? g_cf_pgo_lbl_counts[n->imm] : 0;
                if (cnt > 0) {
                    fprintf(f, "LBL %s %u %llu\n", core->name, ord, (unsigned long long)cnt);
                }
                ord++;
            }
        }
    }
    for (uint32_t b = 0; b < g_cf_pgo_br_count; b++) {
        uint64_t tk = g_cf_pgo_br_taken[b];
        uint64_t nt = g_cf_pgo_br_not_taken[b];
        if (tk == 0 && nt == 0) continue;
        uint16_t cid = g_cf_pgo_br_core_id[b];
        if (cid >= g_cf.core_count) continue;
        fprintf(f, "BR %s %u %llu %llu\n",
                g_cf.cores[cid].name, (unsigned)g_cf_pgo_br_ordinal[b],
                (unsigned long long)tk, (unsigned long long)nt);
    }
    fclose(f);
}

void cf_pgo_load(const char *path) {
    s_pgo_core_cnt = 0;
    s_pgo_lbl_cnt  = 0;
    s_pgo_br_cnt   = 0;
    FILE *f = fopen(path, "r");
    if (!f) {
        fprintf(stderr, "cfabric: warning: cannot read profile '%s'\n", path);
        return;
    }
    char line[256];
    while (fgets(line, sizeof(line), f)) {
        if (line[0] == '#' || line[0] == '\n') continue;
        char name[64];
        unsigned ord = 0;
        unsigned long long cnt = 0, cnt2 = 0;
        if (sscanf(line, "CORE %63s %llu", name, &cnt) == 2 && s_pgo_core_cnt < MAX_CORES) {
            snprintf(s_pgo_cores[s_pgo_core_cnt].name, 64, "%s", name);
            s_pgo_cores[s_pgo_core_cnt].count = (uint64_t)cnt;
            s_pgo_core_cnt++;
        } else if (sscanf(line, "LBL %63s %u %llu", name, &ord, &cnt) == 3 && s_pgo_lbl_cnt < MAX_LABELS) {
            snprintf(s_pgo_lbls[s_pgo_lbl_cnt].core, 64, "%s", name);
            s_pgo_lbls[s_pgo_lbl_cnt].ordinal = ord;
            s_pgo_lbls[s_pgo_lbl_cnt].count = (uint64_t)cnt;
            s_pgo_lbl_cnt++;
        } else if (sscanf(line, "BR %63s %u %llu %llu", name, &ord, &cnt, &cnt2) == 4 &&
                   s_pgo_br_cnt < MAX_PGO_BRANCHES) {
            snprintf(s_pgo_brs[s_pgo_br_cnt].core, 64, "%s", name);
            s_pgo_brs[s_pgo_br_cnt].ordinal = ord;
            s_pgo_brs[s_pgo_br_cnt].taken = (uint64_t)cnt;
            s_pgo_brs[s_pgo_br_cnt].not_taken = (uint64_t)cnt2;
            s_pgo_br_cnt++;
        }
    }
    fclose(f);
}

bool cf_pgo_get_branch(const char *core_name, uint32_t br_ord,
                       uint64_t *taken, uint64_t *not_taken) {
    if (!core_name || s_pgo_br_cnt == 0) return false;
    for (uint32_t k = 0; k < s_pgo_br_cnt; k++) {
        if (s_pgo_brs[k].ordinal == br_ord && strcmp(s_pgo_brs[k].core, core_name) == 0) {
            if (taken) *taken = s_pgo_brs[k].taken;
            if (not_taken) *not_taken = s_pgo_brs[k].not_taken;
            return true;
        }
    }
    return false;
}

double cf_branch_entropy(uint64_t taken, uint64_t not_taken) {
    uint64_t total = taken + not_taken;
    if (total < 64ULL) return -1.0;
    if (taken == 0ULL || not_taken == 0ULL) return 0.0;
    double p = (double)taken / (double)total;
    double q = 1.0 - p;
    return -(p * log2(p) + q * log2(q));
}

static uint32_t pgo_clamp(uint64_t v) {
    return v > 1000000000ULL ? 1000000000u : (uint32_t)v;
}

/* Longest chain of nested loops whose heat we track per core.  A core with
 * more back-edges than this keeps the innermost ones (the outer ranges are
 * still covered because a parent's heat is applied before its children). */
#define HEAT_MAX_LOOPS 256

void cf_compute_core_heat(const IPCore *core) {
    if (!core || !core->is_defined || core->end_node <= core->start_node) return;
    uint32_t start = core->start_node, end = core->end_node;

    /* Check if dynamic PGO data exists for this core */
    uint32_t base_heat = 1u;
    bool has_pgo = false;
    for (uint32_t k = 0; k < s_pgo_core_cnt; k++) {
        if (strcmp(s_pgo_cores[k].name, core->name) == 0) {
            base_heat = pgo_clamp(s_pgo_cores[k].count > 0 ? s_pgo_cores[k].count : 1ULL);
            has_pgo = true;
            break;
        }
    }

    for (uint32_t i = start; i < end; i++) {
        g_cf_node_heat[i] = base_heat;
        const Node *n = &g_cf.nodes[i];
        if (!(n->flags & FLAG_DEAD) && n->op == OP_LABEL) s_opt_lbl_pos[n->imm] = i;
    }

    /* ---- Recover the loop nest from the back-edges ------------------------
     * One record per back-edge: the header label it jumps to and the branch
     * that closes the loop.  s_opt_lbl_pos[] already resolved label ids. */
    typedef struct {
        uint32_t hdr, back, span;
        uint32_t count;      /* measured header executions (PGO) */
        bool     bound;      /* count came from the profile */
    } HeatLoop;
    HeatLoop loops[HEAT_MAX_LOOPS];
    uint32_t n_loops = 0;

    for (uint32_t back = start; back < end && n_loops < HEAT_MAX_LOOPS; back++) {
        const Node *bn = &g_cf.nodes[back];
        if ((bn->flags & FLAG_DEAD) || (bn->op != OP_JMP && !is_opt_branch(bn->op))) continue;
        uint32_t hdr = s_opt_lbl_pos[bn->imm];
        if (hdr < start || hdr >= back) continue;
        loops[n_loops].hdr   = hdr;
        loops[n_loops].back  = back;
        loops[n_loops].span  = back - hdr;
        loops[n_loops].count = 0;
        loops[n_loops].bound = false;
        n_loops++;
    }

    /* ---- Bind measured counts to loop headers -----------------------------
     * Same key as cf_pgo_save(): the ordinal among loop-header labels.  The
     * header set comes from the back-edges just collected (not from PnR, which
     * has not run yet when heat is computed for inlining). */
    if (has_pgo) {
        uint32_t ord = 0;
        for (uint32_t i = start; i < end; i++) {
            const Node *n = &g_cf.nodes[i];
            if ((n->flags & FLAG_DEAD) || n->op != OP_LABEL) continue;
            bool is_hdr = false;
            for (uint32_t L = 0; L < n_loops; L++) {
                if (loops[L].hdr == i) { is_hdr = true; break; }
            }
            if (!is_hdr) continue;
            for (uint32_t k = 0; k < s_pgo_lbl_cnt; k++) {
                if (s_pgo_lbls[k].ordinal != ord ||
                    strcmp(s_pgo_lbls[k].core, core->name) != 0) continue;
                for (uint32_t L = 0; L < n_loops; L++) {
                    if (loops[L].hdr == i) {
                        loops[L].count = pgo_clamp(s_pgo_lbls[k].count);
                        loops[L].bound = true;
                    }
                }
                break;
            }
            ord++;
        }
    }

    /* ---- Propagate outermost-first so inner headers inherit outer heat ----
     * A loop's body executes at least as often as its header, so the body heat
     * is the max of (measured header count, inherited heat).  Unmeasured loops
     * inherit the enclosing loop instead of silently dropping back to the core
     * entry count, which is what made a 12M-trip body look cold. */
    for (uint32_t a = 1; a < n_loops; a++) {          /* insertion sort, desc by span */
        HeatLoop key = loops[a];
        int b = (int)a - 1;
        while (b >= 0 && loops[b].span < key.span) {
            loops[b + 1] = loops[b];
            b--;
        }
        loops[b + 1] = key;
    }

    for (uint32_t L = 0; L < n_loops; L++) {
        uint32_t hdr = loops[L].hdr, back = loops[L].back;
        uint32_t hdr_heat = g_cf_node_heat[hdr];
        uint32_t body;
        if (loops[L].bound) {
            body = (loops[L].count > hdr_heat) ? loops[L].count : hdr_heat;
        } else if (has_pgo) {
            body = hdr_heat;                          /* inherit the enclosing trip count */
        } else {
            body = (hdr_heat < 1000000u) ? hdr_heat * 10u : hdr_heat;  /* 10^depth model */
        }
        for (uint32_t i = hdr; i <= back; i++) {
            if (body > g_cf_node_heat[i]) g_cf_node_heat[i] = body;
        }
    }

    if (has_pgo) {
        for (uint32_t L = 0; L < n_loops; L++) {
            s_heat_pgo_loops_seen++;
            if (loops[L].bound) s_heat_pgo_loops_bound++;
        }
    }
}

uint32_t cf_op_latency(uint8_t op) {
    switch (op) {
    case OP_FDIV: case OP_FSQRT:
        return 14u;
    case OP_SDIV: case OP_UDIV: case OP_SMOD: case OP_UMOD:
        return 10u;
    case OP_CORE_CALL: case OP_EXTERN_CALL: case OP_CALL_IND:
        return 6u;
    case OP_MEM_LD: case OP_MEM_ST: case OP_VLOAD: case OP_VSTORE:
        return 4u;
    case OP_MUL: case OP_FMUL: case OP_FADD: case OP_FSUB:
    case OP_DSP_MADD: case OP_DSP_MSUB: case OP_DSP_FMADD: case OP_DSP_FMSUB:
    case OP_VMUL: case OP_VFMA: case OP_VPADAL:
        return 3u;
    case OP_LABEL: case OP_NOP: case OP_CONST: case OP_ARG:
        return 0u;
    default:
        return 1u;
    }
}

void cf_dump_heatmap(void) {
    /* Report the pools the ARM64 allocator can actually colour into (10
     * callee-saved + x15/x14 ints, d8..d15 + d16..d23 floats); the old "/8f"
     * budget made a 16-register pool look like an 8-register one. */
    uint32_t int_bud = (g_cf.target_arch == ARCH_ARM64) ? 12u :
                       (g_cf.target_arch == ARCH_RV64)  ? 11u : 5u;
    uint32_t fp_bud  = (g_cf.target_arch == ARCH_ARM64) ? 16u :
                       (g_cf.target_arch == ARCH_RV64)  ? 12u : 8u;
    fprintf(stderr, "\n=== CFabric Component & Wire Heat Map ===\n");
    fprintf(stderr, "%-26s | %5s | %8s | %12s | %6s | %9s | %8s | %s\n",
            "IP Core", "Nodes", "MaxHeat", "CritCost", "Spills", "HotSpills", "HotCalls", "RegPressure");
    fprintf(stderr,
            "-------------------------------------------------------------------------------------------------------------\n");
    s_heat_pgo_loops_seen = 0;
    s_heat_pgo_loops_bound = 0;
    for (uint32_t c = 0; c < g_cf.core_count; c++) {
        const IPCore *core = &g_cf.cores[c];
        if (!core->is_defined || core->end_node <= core->start_node) continue;
        cf_compute_core_heat(core);
        uint32_t live = 0, max_h = 1, hot_spills = 0, hot_calls = 0;
        uint64_t crit_cost = 0;
        for (uint32_t i = core->start_node; i < core->end_node; i++) {
            const Node *n = &g_cf.nodes[i];
            if ((n->flags & FLAG_DEAD) || n->op == OP_NOP) continue;
            live++;
            uint32_t h = g_cf_node_heat[i];
            if (h > max_h) max_h = h;
            /* A spilled value costs a store and a reload on top of its op, so
             * charge it here; without this the model rated a 65-spill kernel
             * (10.5 ms) as cheaper than a 1-spill kernel (6.7 ms). */
            uint32_t lat = cf_op_latency(n->op);
            if (n->reg == REG_SPILLED) lat += 8u;
            crit_cost += (uint64_t)h * (uint64_t)lat;
            if (h >= 10u) {
                if (n->reg == REG_SPILLED) hot_spills++;
                if (n->op == OP_CORE_CALL || n->op == OP_EXTERN_CALL || n->op == OP_CALL_IND) hot_calls++;
            }
        }
        char rp[32];
        snprintf(rp, sizeof(rp), "%u/%ui %u/%uf",
                 core->num_int_flops, int_bud, core->num_fp_flops, fp_bud);
        fprintf(stderr, "%-26s | %5u | %8u | %12llu | %6u | %9u | %8u | %s\n",
                core->name, live, max_h, (unsigned long long)crit_cost,
                core->num_spills, hot_spills, hot_calls, rp);
    }
    if (s_heat_pgo_loops_seen) {
        fprintf(stderr, "[PGO] %u/%u loop headers bound to measured counts%s\n",
                s_heat_pgo_loops_bound, s_heat_pgo_loops_seen,
                s_heat_pgo_loops_bound < s_heat_pgo_loops_seen
                    ? " (unbound loops inherit their enclosing trip count)" : "");
    }
    if (s_pgo_br_cnt > 0) {
        fprintf(stderr, "\n[PGO] Branch Entropy Report (%u profiled branches):\n", s_pgo_br_cnt);
        fprintf(stderr, "%-24s | %4s | %10s | %10s | %6s | %6s | %s\n",
                "Core", "Ord", "Taken", "NotTaken", "p(tk)", "H(p)", "Class");
        for (uint32_t k = 0; k < s_pgo_br_cnt; k++) {
            uint64_t tk = s_pgo_brs[k].taken, nt = s_pgo_brs[k].not_taken;
            uint64_t tot = tk + nt;
            if (tot < 64ULL) continue;
            double p = (double)tk / (double)tot;
            double H = cf_branch_entropy(tk, nt);
            const char *cls = (H >= 0.70) ? "HIGH (MUX)" : (H <= 0.20 ? "LOW (BR/OUTLINE)" : "MED");
            fprintf(stderr, "%-24s | %4u | %10llu | %10llu | %6.3f | %6.3f | %s\n",
                    s_pgo_brs[k].core, s_pgo_brs[k].ordinal,
                    (unsigned long long)tk, (unsigned long long)nt, p, H, cls);
        }
    }
}

static bool checked_scalar_leaf(const IPCore *core) {
    if (!core->checked_scalar_inline || core->local_mem_bytes || ty_is_ptr_or_arr(core->ret_type))
        return false;
    const CType *params = g_cf.param_types + core->param_offset;
    for (unsigned i = 0; i < core->num_params; i++)
        if (ty_is_ptr_or_arr(params[i])) return false;

    unsigned live = 0;
    bool returned = false;
    for (uint32_t i = core->start_node; i < core->end_node; i++) {
        const Node *node = &g_cf.nodes[i];
        if (node->flags & FLAG_DEAD) continue;
        if (++live > 16 || returned) return false;
        uint8_t op = node->op;
        if (op == OP_RET) returned = true;
        else if (!(op == OP_FFLOP_RD || op == OP_FFLOP_WR || (op >= OP_CONST && op <= OP_CMP_IMM)))
            return false;
    }
    return returned;
}

static bool core_is_inlinable_impl(uint32_t cid, uint32_t caller_id, uint32_t site_heat) {
    if (cid == caller_id) return false;
    const IPCore *cal = &g_cf.cores[cid];
    if (cf_core_has_quad_abi(cal)) return false;
    if (!cal->is_defined || cal->label_addresses || cal->dynamic_stack || cal->has_volatile_memory ||
        cf_preemptible_function(cal)) return false;
    if (strcmp(cal->name, "__cf_init_globals") == 0 || strcmp(cal->name, "main") == 0) return false;
    if (g_cf_pgo_gen_path[0] && cal->no_profile && !g_cf.cores[caller_id].no_profile) return false;
    if (g_cf.cores[caller_id].checked_scalar_inline) return checked_scalar_leaf(cal);
    if (cal->no_inline) return false;
    uint32_t live = 0;
    bool has_call = false;
    for (uint32_t i = cal->start_node; i < cal->end_node; i++) {
        const Node *n = &g_cf.nodes[i];
        if (n->flags & FLAG_DEAD) continue;
        if (n->op == OP_VA_BASE || n->op == OP_CORE_TAIL) return false;
        if (n->op == OP_CORE_CALL) {
            if ((uint32_t)n->imm == cid || (uint32_t)n->imm == caller_id) return false;
            has_call = true;
        } else if (n->op == OP_EXTERN_CALL || n->op == OP_CALL_IND) {
            has_call = true;
        }
        live++;
    }
    if (live == 0) return false;
    if (cal->inline_hint && live <= INLINE_MAX_SINGLE_LEAF &&
        (!has_call || !(g_cf.cli_flags & CLI_VERILOG))) return true;
    /* Never inline multi-loop / nested-loop callees unless small leaf at a hot site */
    uint32_t cal_loops = count_core_loops(cal);
    uint32_t cs = count_core_callsites(cid);
    if (cal_loops >= 2) {
        bool tiny_hot = (!has_call && cal_loops == 2 && site_heat >= 100u && live <= 80);
        bool small_hot = (!has_call && cal_loops <= 3 && site_heat >= 10u && live <= 280 && cs <= 3);
        if (!tiny_hot && !small_hot)
            return false;
    }
    /* x86-64 is register-starved: duplicating a medium leaf into a hot loop at
     * several call sites costs more in spills and I-cache than the saved call
     * (3-Body Orbit: 12.3 ms inlined vs 7.6 ms out of line). */
    if (g_cf.target_arch == ARCH_X64 && site_heat >= 10u && cs > 1 && live > 64)
        return false;
    if (!has_call) {
        if (live <= INLINE_MAX_LEAF_NODES) return true;
        if (live <= INLINE_MAX_SINGLE_LEAF && cs <= 3) return true;
        if (site_heat >= 10u && cal_loops <= 1 && live <= 380 && cs <= 4) return true;
        return false;
    }
    if (g_cf.cli_flags & CLI_VERILOG) return false;
    /* Tiny loop-free non-leaf wrappers (e.g. fetch8 / gb_read8 / cpu_tick) */
    if (cal_loops == 0 && live <= 24) return true;
    /* Single-callsite non-address-taken non-preemptible helpers (<= 260 live nodes) */
    if (cs == 1 && !s_core_addr_taken[cid] && !cf_preemptible_function(cal) && live <= INLINE_MAX_SINGLE_LEAF)
        return true;
    /* Small non-leaf helper (1-level non-recursive, loop-free, <= 4 call sites) */
    if (cal_loops > 0) return false;
    return live <= INLINE_MAX_NONLEAF_NODES && cs <= 4;
}

static bool core_is_inlinable(uint32_t cid, uint32_t caller_id, uint32_t site_heat) {
    /* getenv() scans the whole environment and this runs once per call site
     * on every inlining round; cache the answer. */
    static int debug = -1;
    if (debug < 0) debug = getenv("CF_INLINE_DEBUG") != NULL;
    bool ok = core_is_inlinable_impl(cid, caller_id, site_heat);
    if (debug) {
        const IPCore *cal = &g_cf.cores[cid];
        uint32_t live = 0;
        bool has_call = false;
        for (uint32_t i = cal->start_node; i < cal->end_node; i++) {
            const Node *n = &g_cf.nodes[i];
            if (n->flags & FLAG_DEAD) continue;
            if (n->op == OP_CORE_CALL || n->op == OP_EXTERN_CALL || n->op == OP_CALL_IND) has_call = true;
            live++;
        }
        fprintf(stderr, "[inline] %s <- %s live=%u loops=%u cs=%u heat=%u call=%d -> %s\n",
                g_cf.cores[caller_id].name, cal->name, live, count_core_loops(cal),
                count_core_callsites(cid), site_heat, (int)has_call, ok ? "YES" : "no");
    }
    return ok;
}

static bool inline_into_core(uint32_t caller_id) {
    IPCore *caller = &g_cf.cores[caller_id];
    bool direct_return = caller->checked_scalar_inline;
    uint32_t start = caller->start_node;
    uint32_t end   = caller->end_node;
    uint32_t span = end - start;
    if (span >= INLINE_BUF_CAP || g_cf.node_count + span >= MAX_NODES) return false;

    /* Quick scan: does caller have any inlinable OP_CORE_CALL? */
    cf_compute_core_heat(caller);
    bool any_cand = false;
    for (uint32_t i = start; i < end; i++) {
        const Node *n = &g_cf.nodes[i];
        if (!(n->flags & FLAG_DEAD) && n->op == OP_CORE_CALL &&
            core_is_inlinable((uint32_t)n->imm, caller_id, g_cf_node_heat[i])) {
            any_cand = true;
            break;
        }
    }
    if (!any_cand) return false;

    /* Live integer Flip-Flops of the caller: the register-pressure gate below
     * asks for this on every candidate call site, but it depends only on the
     * caller's node range, which does not change until the rewrite at the end
     * of this function.  Count it once instead of once per call. */
    uint8_t caller_live_int[MAX_LOCALS], caller_live_fp[MAX_LOCALS];
    memset(caller_live_int, 0, sizeof(caller_live_int));
    memset(caller_live_fp, 0, sizeof(caller_live_fp));
    uint32_t caller_int_cnt = 0, caller_fp_cnt = 0;
    for (uint32_t ci = start; ci < end; ci++) {
        const Node *cn = &g_cf.nodes[ci];
        if (!(cn->flags & FLAG_DEAD) && (cn->op == OP_FFLOP_RD || cn->op == OP_FFLOP_WR)) {
            if (!caller->slots[cn->imm].is_fp && !caller_live_int[cn->imm]) {
                caller_live_int[cn->imm] = 1;
                caller_int_cnt++;
            } else if (caller->slots[cn->imm].is_fp && !caller_live_fp[cn->imm]) {
                caller_live_fp[cn->imm] = 1;
                caller_fp_cnt++;
            }
        }
    }

    uint32_t out_cnt = 0;
    bool did_inline  = false;
    uint32_t pending_args[MAX_CALL_ARGS];
    uint32_t n_pending = 0;

    for (uint32_t i = start; i < end; i++) {
        Node n = g_cf.nodes[i];
        if (n.flags & FLAG_DEAD) {
            s_caller_map[i] = WIRE_NONE;
            continue;
        }
        if (n.op == OP_ARG) {
            if (n_pending < MAX_CALL_ARGS) pending_args[n_pending++] = i;
            s_caller_map[i] = WIRE_NONE;
            continue;
        }

        if (n.op == OP_CORE_CALL && core_is_inlinable((uint32_t)n.imm, caller_id, g_cf_node_heat[i])) {
            IPCore *cal = &g_cf.cores[n.imm];
            bool has_ret = !(cal->ret_type.base == TY_VOID && cal->ret_type.ptr_depth == 0);
            /* On IA-32 a 64-bit integer return arrives as a lo/hi pair in
             * eax:edx and the call site stores it into the hidden result slot
             * carried by OP_CORE_CALL.in2 - the wire the frontend hands back
             * as the call's value.  Inlining has to copy the pair into that
             * slot, so remember it and never route the wide value through a
             * word-sized return slot. */
            bool wide_ret = ty_is_wide_int(cal->ret_type);
            uint16_t wide_ret_slot = wide_ret ? n.in2 : WIRE_NONE;
            uint32_t cal_span = cal->end_node - cal->start_node;

            /* Detect which callee slots are live and which params are read-only */
            uint8_t cal_used[MAX_LOCALS], cal_written[MAX_LOCALS];
            memset(cal_used, 0, sizeof(cal_used));
            memset(cal_written, 0, sizeof(cal_written));
            for (uint32_t j = cal->start_node; j < cal->end_node; j++) {
                const Node *cn = &g_cf.nodes[j];
                if (cn->flags & FLAG_DEAD) continue;
                if (cn->op == OP_FFLOP_RD) cal_used[cn->imm] = 1;
                if (cn->op == OP_FFLOP_WR) { cal_used[cn->imm] = 1; cal_written[cn->imm] = 1; }
            }

            /* Check if caller arguments for read-only params are direct FFLOP_RD or OP_CONST wires! */
            int reuse_caller_slot[MAX_CALL_ARGS];
            int reuse_const_node[MAX_CALL_ARGS];
            uint32_t new_int_slots = 0, new_fp_slots = 0, new_slots_total = 0;
            uint8_t pi = 0, pf = 0;
            for (uint8_t p = 0; p < cal->num_params; p++) {
                reuse_caller_slot[p] = -1;
                reuse_const_node[p]  = -1;
                bool pfp = (cal->slots[p].is_fp != 0);
                uint8_t want_ridx = pfp ? pf++ : pi++;
                if (cal_used[p] && !cal_written[p]) {
                    for (uint32_t a = 0; a < n_pending; a++) {
                        const Node *an = &g_cf.nodes[pending_args[a]];
                        bool afp = (an->flags & FLAG_FLOAT) != 0;
                        if (afp == pfp && (an->aux & ~ARG_QUAD) == want_ridx) {
                            const Node *src = &g_cf.nodes[an->in0];
                            if (src->op == OP_FFLOP_RD) {
                                reuse_caller_slot[p] = src->imm;
                            } else if ((src->op == OP_CONST && !pfp) ||
                                       src->op == OP_STACK_ADDR || src->op == OP_GLOB_ADDR) {
                                reuse_const_node[p] = (int)an->in0;
                            }
                            break;
                        }
                    }
                }
            }
            for (uint16_t s = 0; s < cal->num_locals; s++) {
                if (!cal_used[s]) continue;
                if (s < cal->num_params && (reuse_caller_slot[s] >= 0 || reuse_const_node[s] >= 0)) continue;
                new_slots_total++;
                if (!cal->slots[s].is_fp) new_int_slots++;
                else new_fp_slots++;
            }
            if (has_ret && !direct_return && !wide_ret) new_slots_total++;

            /* Gate looping callees against register-pressure thrashing in already-saturated callers */
            uint32_t cal_loops = count_core_loops(cal);
            uint32_t cs = count_core_callsites((uint32_t)n.imm);
            bool cal_has_call = false;
            for (uint32_t j = cal->start_node; j < cal->end_node; j++) {
                const Node *cn = &g_cf.nodes[j];
                if (cn->flags & FLAG_DEAD) continue;
                if (cn->op == OP_CORE_CALL || cn->op == OP_CORE_TAIL ||
                    cn->op == OP_EXTERN_CALL || cn->op == OP_CALL_IND) {
                    cal_has_call = true;
                    break;
                }
            }
            bool reg_ok = true;
            if (cal_loops > 0) {
                uint32_t arm_lim = (cs == 1) ? 16u : ((!cal_has_call && g_cf_node_heat[i] >= 10u) ? 18u : 14u);
                uint32_t limit = (g_cf.target_arch == ARCH_RV64) ? 11u :
                                 (g_cf.target_arch == ARCH_ARM64) ? arm_lim :
                                 (g_cf.target_arch == ARCH_XTENSA || g_cf.target_arch == ARCH_M68K) ? 4u :
                                 (g_cf.target_arch == ARCH_Z80 || g_cf.target_arch == ARCH_6502 ||
                                  g_cf.target_arch == ARCH_I8086 ||
                                  g_cf.target_arch == ARCH_PDP11) ? 2u : 7u;
                uint32_t fp_limit = (g_cf.target_arch == ARCH_ARM64) ? ((cs == 1) ? 14u : 12u) :
                                    (g_cf.target_arch == ARCH_RV64)  ? 12u : 10u;
                if (caller_int_cnt + new_int_slots > limit) reg_ok = false;
                if (new_fp_slots > 0 && caller_fp_cnt + new_fp_slots > fp_limit) reg_ok = false;
            } else if ((g_cf.target_arch == ARCH_ARM64 || g_cf.target_arch == ARCH_RV64) &&
                       cal_span > 96) {
                if (new_int_slots > 4 &&
                    caller_int_cnt + new_int_slots > ((g_cf.target_arch == ARCH_ARM64) ? 16u : 12u)) {
                    reg_ok = false;
                }
                if (new_fp_slots > 4 &&
                    caller_fp_cnt + new_fp_slots > ((g_cf.target_arch == ARCH_ARM64) ? 14u : 12u)) {
                    reg_ok = false;
                }
            }

            /* Keep room for the rest of the caller and the callee's return copies and jumps. */
            uint32_t reserved = out_cnt + (end - i) + 2 * cal_span + 32;
            bool size_ok = (cs <= 1) || (reserved < 4096u);
            if (reg_ok && size_ok && caller->num_locals + new_slots_total <= MAX_LOCALS &&
                reserved < INLINE_BUF_CAP && g_cf.node_count + reserved < MAX_NODES) {
                did_inline = true;
                caller->has_contract_checks |= cal->has_contract_checks;

                /* 1. Map callee locals (reusing caller slots & substituting const params!) */
                uint16_t slot_map[MAX_LOCALS];
                for (uint16_t s = 0; s < cal->num_locals; s++) {
                    if (!cal_used[s] || (s < cal->num_params && reuse_const_node[s] >= 0)) {
                        slot_map[s] = 0;
                        continue;
                    }
                    if (s < cal->num_params && reuse_caller_slot[s] >= 0) {
                        slot_map[s] = (uint16_t)reuse_caller_slot[s];
                        continue;
                    }
                    uint16_t ns = cf_add_core_slot(caller, (FlopSlot){
                        .is_fp = cal->slots[s].is_fp, .is_f32 = cal->slots[s].is_f32,
                        .is_vec = cal->slots[s].is_vec,
                    });
                    cf_flop_count(caller, cal->slots[s].is_fp);
                    slot_map[s] = ns;
                }
                int ret_slot = -1;
                if (has_ret && !direct_return && !wide_ret) {
                    bool rfp = ty_is_float(cal->ret_type);
                    uint16_t rs = cf_add_core_slot(caller, (FlopSlot){
                        .is_fp = rfp, .is_f32 = ty_is_f32(cal->ret_type),
                    });
                    cf_flop_count(caller, rfp);
                    ret_slot = (int)rs;
                }

                /* 2. Bind non-reused arguments -> callee parameter Flip-Flops */
                uint8_t int_idx = 0, fp_idx = 0;
                for (uint8_t p = 0; p < cal->num_params; p++) {
                    bool pfp = (cal->slots[p].is_fp != 0);
                    uint8_t want_ridx = pfp ? fp_idx++ : int_idx++;
                    if (!cal_used[p] || reuse_caller_slot[p] >= 0 || reuse_const_node[p] >= 0) continue;
                    uint16_t arg_wire = WIRE_NONE;
                    for (uint32_t a = 0; a < n_pending; a++) {
                        const Node *an = &g_cf.nodes[pending_args[a]];
                        bool afp = (an->flags & FLAG_FLOAT) != 0;
                        if (afp == pfp && (an->aux & ~ARG_QUAD) == want_ridx) {
                            arg_wire = s_caller_map[an->in0];
                            break;
                        }
                    }
                    if (arg_wire != WIRE_NONE) {
                        Node wr;
                        memset(&wr, 0, sizeof(wr));
                        wr.op    = OP_FFLOP_WR;
                        wr.flags = pfp ? (FLAG_FLOAT | (cal->slots[p].is_f32 ? FLAG_F32 : 0)) : 0;
                        wr.reg   = REG_NONE;
                        wr.in0   = arg_wire;
                        wr.in1   = WIRE_NONE;
                        wr.in2   = WIRE_NONE;
                        wr.imm   = (int32_t)slot_map[p];
                        s_inl_buf[out_cnt++] = wr;
                    }
                }
                n_pending = 0;

                /* 3. Pre-allocate fresh labels for all labels in callee + end_lbl */
                uint32_t end_lbl = (direct_return && !wide_ret) ? 0 : cf_new_label(0);
                for (uint32_t j = cal->start_node; j < cal->end_node; j++) {
                    const Node *cn = &g_cf.nodes[j];
                    if (!(cn->flags & FLAG_DEAD) && cn->op == OP_LABEL) {
                        s_lbl_remap[cn->imm] = (int32_t)cf_new_label(0);
                    }
                }

                /* 4. Clone callee nodes with remapped wires, slots, labels & OP_RET */
                uint32_t stack_rebase = (caller->local_mem_bytes + 15u) & ~15u;
                if (cal->local_mem_bytes > 0) {
                    caller->local_mem_bytes = stack_rebase + cal->local_mem_bytes;
                }
                for (uint32_t j = cal->start_node; j < cal->end_node; j++) {
                    Node cn = g_cf.nodes[j];
                    if (cn.flags & FLAG_DEAD) {
                        s_cal_map[j] = WIRE_NONE;
                        continue;
                    }
                    if (cn.in0 != WIRE_NONE) cn.in0 = s_cal_map[cn.in0];
                    if (cn.in1 != WIRE_NONE) cn.in1 = s_cal_map[cn.in1];
                    if (cn.in2 != WIRE_NONE) cn.in2 = s_cal_map[cn.in2];
                    cn.reg = REG_NONE;

                    if (cn.op == OP_FFLOP_RD && cn.imm < cal->num_params &&
                        reuse_const_node[cn.imm] >= 0) {
                        const Node *kn = &g_cf.nodes[reuse_const_node[cn.imm]];
                        cn.op    = kn->op;
                        cn.flags = kn->flags;
                        cn.in0   = cn.in1 = cn.in2 = WIRE_NONE;
                        cn.imm   = kn->imm;
                    } else if (cn.op == OP_FFLOP_RD || cn.op == OP_FFLOP_WR) {
                        cn.imm = (int32_t)slot_map[cn.imm];
                    } else if (cn.op == OP_LABEL || cn.op == OP_JMP || cn.op == OP_BRZ ||
                               cn.op == OP_BRNZ || cn.op == OP_BR_CMP ||
                               cn.op == OP_BR_CMP_IMM || cn.op == OP_BR_FCMP) {
                        cn.imm = s_lbl_remap[cn.imm];
                    } else if (cn.op == OP_STACK_ADDR || cn.op == OP_X86_ASM_STORE) {
                        /* Both carry a local-object offset in imm: the asm
                         * store writes an operand home straight to the frame
                         * (no STACK_ADDR operand to rebase for it). */
                        cn.imm += (int32_t)stack_rebase;
                    } else if (cn.op == OP_RET) {
                        if (direct_return && !wide_ret) {
                            s_caller_map[i] = cn.in0;
                            continue;
                        }
                        if (wide_ret) {
                            /* Store the lo/hi pair the callee returns into the
                             * caller's hidden result slot.  The call's value is
                             * then that slot, matching the real ABI.  Small
                             * copies are unrolled, as the frontend does, so
                             * every backend sees plain word loads and stores. */
                            if (cn.in0 != WIRE_NONE && wide_ret_slot != WIRE_NONE) {
                                uint16_t dst = s_caller_map[wide_ret_slot];
                                for (int32_t off = 0; off < 8; off += 4) {
                                    Node ld;
                                    memset(&ld, 0, sizeof(ld));
                                    ld.op  = OP_MEM_LD;
                                    ld.aux = (uint8_t)(MEM_AUX(MEM_U32, 0) | MEM_AUX_VOLATILE);
                                    ld.reg = REG_NONE;
                                    ld.in0 = cn.in0;
                                    ld.in1 = ld.in2 = WIRE_NONE;
                                    ld.imm = off;
                                    uint16_t lw = (uint16_t)out_cnt;
                                    s_inl_buf[out_cnt++] = ld;

                                    Node st;
                                    memset(&st, 0, sizeof(st));
                                    st.op  = OP_MEM_ST;
                                    st.aux = (uint8_t)(MEM_AUX(MEM_U32, 0) | MEM_AUX_VOLATILE);
                                    st.reg = REG_NONE;
                                    st.in0 = dst;
                                    st.in1 = WIRE_NONE;
                                    st.in2 = lw;
                                    st.imm = off;
                                    s_inl_buf[out_cnt++] = st;
                                }
                            }
                        } else if (ret_slot >= 0 && cn.in0 != WIRE_NONE) {
                            Node wr;
                            memset(&wr, 0, sizeof(wr));
                            wr.op    = OP_FFLOP_WR;
                            wr.flags = cn.flags & (FLAG_FLOAT | FLAG_F32);
                            wr.reg   = REG_NONE;
                            wr.in0   = cn.in0;
                            wr.in1   = WIRE_NONE;
                            wr.in2   = WIRE_NONE;
                            wr.imm   = (int32_t)ret_slot;
                            s_inl_buf[out_cnt++] = wr;
                        }
                        if (j + 1 < cal->end_node) {
                            Node jmp;
                            memset(&jmp, 0, sizeof(jmp));
                            jmp.op  = OP_JMP;
                            jmp.reg = REG_NONE;
                            jmp.in0 = jmp.in1 = jmp.in2 = WIRE_NONE;
                            jmp.imm = (int32_t)end_lbl;
                            s_inl_buf[out_cnt++] = jmp;
                        }
                        s_cal_map[j] = WIRE_NONE;
                        continue;
                    }
                    s_cal_map[j] = (uint16_t)out_cnt;
                    s_inl_buf[out_cnt++] = cn;
                }
                if (direct_return && !wide_ret) continue;

                /* 5. Emit end_lbl and read return value wire */
                Node el;
                memset(&el, 0, sizeof(el));
                el.op  = OP_LABEL;
                el.reg = REG_NONE;
                el.in0 = el.in1 = el.in2 = WIRE_NONE;
                el.imm = (int32_t)end_lbl;
                s_inl_buf[out_cnt++] = el;

                if (wide_ret) {
                    /* The value is the caller's hidden result slot, which the
                     * OP_RET handling above filled with the pair. */
                    s_caller_map[i] = wide_ret_slot != WIRE_NONE ? s_caller_map[wide_ret_slot]
                                                                 : WIRE_NONE;
                } else if (ret_slot >= 0) {
                    Node rd;
                    memset(&rd, 0, sizeof(rd));
                    rd.op    = OP_FFLOP_RD;
                    rd.flags = FLAG_PURE | (n.flags & (FLAG_FLOAT | FLAG_F32));
                    rd.reg   = REG_NONE;
                    rd.in0   = rd.in1 = rd.in2 = WIRE_NONE;
                    rd.imm   = (int32_t)ret_slot;
                    s_caller_map[i] = (uint16_t)out_cnt;
                    s_inl_buf[out_cnt++] = rd;
                } else {
                    s_caller_map[i] = WIRE_NONE;
                }
                continue;
            }
        }

        /* Flush buffered OP_ARG nodes for non-inlined calls */
        if (n_pending > 0 && (n.op == OP_CORE_CALL || n.op == OP_CORE_TAIL ||
                              n.op == OP_EXTERN_CALL || n.op == OP_CALL_IND)) {
            for (uint32_t a = 0; a < n_pending; a++) {
                Node an = g_cf.nodes[pending_args[a]];
                if (an.in0 != WIRE_NONE) an.in0 = s_caller_map[an.in0];
                an.reg = REG_NONE;
                if (out_cnt >= INLINE_BUF_CAP) cf_die(0, "inline buffer overflow");
                s_inl_buf[out_cnt++] = an;
            }
            n_pending = 0;
        }

        if (n.in0 != WIRE_NONE) n.in0 = s_caller_map[n.in0];
        if (n.in1 != WIRE_NONE) n.in1 = s_caller_map[n.in1];
        if (n.in2 != WIRE_NONE) n.in2 = s_caller_map[n.in2];
        n.reg = REG_NONE;
        if (out_cnt >= INLINE_BUF_CAP) cf_die(0, "inline buffer overflow");
        s_caller_map[i] = (uint16_t)out_cnt;
        s_inl_buf[out_cnt++] = n;
    }

    if (!did_inline) return false;
    if (g_cf.node_count + out_cnt >= MAX_NODES) return false;

    /* Copy expanded netlist into g_cf.nodes[] and rebase internal wire IDs */
    uint32_t base = g_cf.node_count;
    for (uint32_t k = 0; k < out_cnt; k++) {
        Node cn = s_inl_buf[k];
        if (cn.in0 != WIRE_NONE) cn.in0 = (uint16_t)(cn.in0 + base);
        if (cn.in1 != WIRE_NONE) cn.in1 = (uint16_t)(cn.in1 + base);
        if (cn.in2 != WIRE_NONE) cn.in2 = (uint16_t)(cn.in2 + base);
        g_cf.nodes[base + k] = cn;
    }
    g_cf.node_count    = base + out_cnt;
    caller->start_node = base;
    caller->end_node   = base + out_cnt;
    /* Call-site counts stay valid while the caller is rebuilt in scratch storage. */
    invalidate_callsite_counts();
    return true;
}

static bool is_opt_branch(uint8_t op) {
    return op == OP_JMP || op == OP_BRZ || op == OP_BRNZ ||
           op == OP_BR_CMP || op == OP_BR_CMP_IMM || op == OP_BR_FCMP;
}

/* Decode a comparison against zero. The result is the tested value and
 * whether a nonzero value makes the comparison true or the branch taken. */
static uint16_t null_test(const Node *n, bool *on_nonzero) {
    uint16_t wire = resolve_copy(n->in0);
    if (n->op == OP_LNOT || n->op == OP_BRZ || n->op == OP_BRNZ) {
        *on_nonzero = n->op == OP_BRNZ;
        if (n->op == OP_LNOT || wire == WIRE_NONE) return wire;
        const Node *cond = &g_cf.nodes[wire];
        if (cond->op == OP_LNOT || cond->op == OP_CMP || cond->op == OP_CMP_IMM) {
            bool cond_nonzero;
            uint16_t tested = null_test(cond, &cond_nonzero);
            if (tested != WIRE_NONE) {
                *on_nonzero = *on_nonzero == cond_nonzero;
                return tested;
            }
        }
        return wire;
    }

    if (n->aux != CC_EQ && n->aux != CC_NE) return WIRE_NONE;
    *on_nonzero = n->aux == CC_NE;
    if (n->op == OP_CMP_IMM) return n->imm == 0 ? wire : WIRE_NONE;
    if (n->op == OP_BR_CMP_IMM) return n->next == 0 ? wire : WIRE_NONE;
    if (n->op == OP_CMP || n->op == OP_BR_CMP) {
        uint16_t rhs = resolve_copy(n->in1);
        int64_t value;
        if (is_int_const(rhs, &value) && value == 0) return wire;
        if (is_int_const(wire, &value) && value == 0) return rhs;
    }
    return WIRE_NONE;
}

static uint16_t stable_pointer_param(uint16_t wire, const uint64_t *params) {
    if (wire == WIRE_NONE || g_cf.nodes[wire].op != OP_FFLOP_RD) return WIRE_NONE;
    uint32_t slot = (uint32_t)g_cf.nodes[wire].imm;
    if (slot >= MAX_CALL_ARGS || !(params[slot / 64] & (UINT64_C(1) << (slot % 64))))
        return WIRE_NONE;
    return (uint16_t)slot;
}

static bool call_returns_nonnull(uint16_t wire) {
    const Node *value = &g_cf.nodes[wire];
    uint32_t id = (uint32_t)value->imm;
    if (value->op == OP_CORE_CALL && id < g_cf.core_count)
        return g_cf.cores[id].nullability.returns_nonnull;
    if (value->op == OP_EXTERN_CALL && id < g_cf.extern_count)
        return g_cf.externs[id].nullability.returns_nonnull;
    return false;
}

/* The first nullability pass follows the tested parameter along fallthrough
 * and single-predecessor forward edges. Mutable and address-taken parameters
 * require value tracking beyond this pass. Address-taken slots lower to
 * memory, so a reload cannot inherit the fact attached to the incoming slot. */
static void pass_null_checks(const IPCore *core, bool has_result_contracts) {
    if (core->label_addresses || core->has_tail_call) return;
    uint64_t params[CF_PARAM_WORDS] = {0};
    bool has_pointer_param = false;
    for (unsigned i = 0; i < core->num_params && i < MAX_CALL_ARGS; i++) {
        if (g_cf.param_types[core->param_offset + i].ptr_depth) {
            params[i / 64] |= UINT64_C(1) << (i % 64);
            has_pointer_param = true;
        }
    }
    if (!has_pointer_param && !(has_result_contracts && core->has_calls)) return;

    uint32_t start = core->start_node, end = core->end_node;
    for (uint32_t i = start; i < end; i++) {
        const Node *n = &g_cf.nodes[i];
        if (n->flags & FLAG_DEAD) continue;
        switch (n->op) {
        case OP_LABEL:
            s_opt_lbl_uses[n->imm] = 0;
            break;
        case OP_FFLOP_WR:
            if ((uint32_t)n->imm < MAX_CALL_ARGS)
                params[n->imm / 64] &= ~(UINT64_C(1) << (n->imm % 64));
            break;
        case OP_SWITCH_TBL: case OP_JMP_IND: case OP_CORE_TAIL:
            return;
        default:
            break;
        }
    }

    /* A label records one predecessor, or UINT32_MAX for multiple branches.
     * The scan below accounts for fallthrough separately. */
    for (uint32_t i = start; i < end; i++) {
        const Node *n = &g_cf.nodes[i];
        if (!(n->flags & FLAG_DEAD) && is_opt_branch(n->op)) {
            uint32_t *pred = &s_opt_lbl_uses[n->imm];
            *pred = *pred ? UINT32_MAX : i + 1;
        }
    }

    uint16_t known_slot = WIRE_NONE;
    uint32_t constants[2] = {UINT32_MAX, UINT32_MAX};
    bool fallthrough = true;
    for (uint32_t i = start; i < end; i++) {
        Node *n = &g_cf.nodes[i];
        if (n->flags & FLAG_DEAD) continue;
        if (n->op == OP_LABEL) {
            uint32_t pred = s_opt_lbl_uses[n->imm];
            if (!pred) continue;
            known_slot = WIRE_NONE;
            if (!fallthrough && pred <= i) {
                bool on_nonzero;
                uint16_t wire = null_test(&g_cf.nodes[pred - 1], &on_nonzero);
                if (wire != WIRE_NONE && on_nonzero)
                    known_slot = stable_pointer_param(wire, params);
            }
            fallthrough = true;
            continue;
        }
        if (!fallthrough) continue;
        if (n->op == OP_JMP || n->op == OP_RET) {
            fallthrough = false;
            continue;
        }
        switch (n->op) {
        case OP_LNOT: case OP_CMP: case OP_CMP_IMM:
        case OP_BRZ: case OP_BRNZ: case OP_BR_CMP: case OP_BR_CMP_IMM:
            break;
        default:
            continue;
        }

        bool on_nonzero;
        uint16_t wire = null_test(n, &on_nonzero);
        if (wire == WIRE_NONE) continue;
        uint16_t slot = stable_pointer_param(wire, params);
        bool nonnull = slot != WIRE_NONE &&
            (slot == known_slot ||
             (core->nullability.nonnull_params[slot / 64] & (UINT64_C(1) << (slot % 64))));
        bool branch = is_opt_branch(n->op);
        if (nonnull || (has_result_contracts && call_returns_nonnull(wire))) {
            n->in0 = n->in1 = n->in2 = WIRE_NONE;
            if (branch) {
                n->op = on_nonzero ? OP_JMP : OP_NOP;
                if (!on_nonzero) n->flags |= FLAG_DEAD;
                fallthrough = !on_nonzero;
            } else {
                if (constants[on_nonzero] == UINT32_MAX)
                    constants[on_nonzero] = cf_add_const(on_nonzero);
                n->op = OP_CONST;
                n->imm = (int32_t)constants[on_nonzero];
                n->flags = FLAG_PURE | FLAG_NONNEG | FLAG_BOOL;
            }
            g_cf.stat_const_fold++;
        } else if (branch && !on_nonzero && slot != WIRE_NONE) {
            known_slot = slot;
        }
    }
}

typedef struct {
    int64_t lo, hi;
} IntRange;

typedef struct {
    IntRange slots[MAX_LOCALS];
    uint64_t known[PNR_WORDS];
    uint32_t first_read;
} IntRangeState;

typedef struct {
    uint32_t branch;
    IntRangeState state;
} IntRangeEdge;

typedef struct {
    uint16_t left, right;
    int64_t immediate;
    uint8_t cc;
} IntTest;

static const IntRange full_range = {INT64_MIN, INT64_MAX};

static void set_slot_range(IntRangeState *state, uint16_t slot, IntRange range) {
    uint64_t bit = UINT64_C(1) << (slot % 64);
    state->slots[slot] = range;
    if (range.lo <= range.hi && (range.lo != INT64_MIN || range.hi != INT64_MAX))
        state->known[slot / 64] |= bit;
    else
        state->known[slot / 64] &= ~bit;
}

static uint16_t range_slot(const IntRangeState *state, const uint32_t *writes, uint16_t wire) {
    if (wire == WIRE_NONE || wire < state->first_read) return WIRE_NONE;
    const Node *n = &g_cf.nodes[wire];
    if (n->op != OP_FFLOP_RD || (uint32_t)n->imm >= MAX_LOCALS || writes[n->imm] > wire)
        return WIRE_NONE;
    return (uint16_t)n->imm;
}

static IntRange integer_range(const IntRangeState *state, const uint32_t *writes,
                              uint16_t wire, unsigned *budget) {
    wire = resolve_copy(wire);
    if (wire == WIRE_NONE || !*budget) return full_range;
    --*budget;
    const Node *n = &g_cf.nodes[wire];
    if (n->flags & FLAG_FLOAT) return full_range;
    uint16_t slot = range_slot(state, writes, wire);
    if (slot != WIRE_NONE && (state->known[slot / 64] & (UINT64_C(1) << (slot % 64))))
        return state->slots[slot];
    if (n->op == OP_CONST) {
        int64_t value = g_cf.consts[n->imm];
        return (IntRange){value, value};
    }

    IntRange limit;
    switch (n->op) {
    case OP_SXTB: limit = (IntRange){INT8_MIN, INT8_MAX}; break;
    case OP_UXTB: limit = (IntRange){0, UINT8_MAX}; break;
    case OP_SXTH: limit = (IntRange){INT16_MIN, INT16_MAX}; break;
    case OP_UXTH: limit = (IntRange){0, UINT16_MAX}; break;
    case OP_SXTW: limit = (IntRange){INT32_MIN, INT32_MAX}; break;
    case OP_UXTW: limit = (IntRange){0, UINT32_MAX}; break;
    case OP_ADD: case OP_ADD_IMM: case OP_SUB: case OP_SUB_IMM: case OP_SDIV:
        limit = full_range;
        break;
    default: return full_range;
    }
    IntRange left = integer_range(state, writes, n->in0, budget);
    if (n->op == OP_SDIV) {
        int64_t divisor;
        if (is_int_const(resolve_copy(n->in1), &divisor) && divisor > 0)
            return (IntRange){left.lo / divisor, left.hi / divisor};
    } else if (n->op == OP_ADD || n->op == OP_ADD_IMM || n->op == OP_SUB || n->op == OP_SUB_IMM) {
        IntRange right = n->in1 == WIRE_NONE ? (IntRange){n->imm, n->imm} :
            integer_range(state, writes, n->in1, budget);
        IntRange result;
        if (n->op == OP_ADD || n->op == OP_ADD_IMM) {
            if (!__builtin_add_overflow(left.lo, right.lo, &result.lo) &&
                !__builtin_add_overflow(left.hi, right.hi, &result.hi)) return result;
        } else if (!__builtin_sub_overflow(left.lo, right.hi, &result.lo) &&
                   !__builtin_sub_overflow(left.hi, right.lo, &result.hi)) return result;
    } else if (left.lo >= limit.lo && left.hi <= limit.hi) {
        return left;
    }
    return limit;
}

static IntTest integer_branch(const Node *n) {
    IntTest test = {.left = resolve_copy(n->in0), .right = WIRE_NONE};
    switch (n->op) {
    case OP_BR_CMP:
        test.cc = n->aux;
        test.right = resolve_copy(n->in1);
        break;
    case OP_BR_CMP_IMM:
        test.cc = n->aux;
        test.immediate = n->next;
        break;
    case OP_BRZ: case OP_BRNZ: {
        test.cc = n->op == OP_BRZ ? CC_EQ : CC_NE;
        if (test.left == WIRE_NONE) break;
        const Node *cmp = &g_cf.nodes[test.left];
        if (cmp->op == OP_CMP || cmp->op == OP_CMP_IMM) {
            test.cc = n->op == OP_BRZ ? invert_cc(cmp->aux) : cmp->aux;
            test.left = resolve_copy(cmp->in0);
            test.right = resolve_copy(cmp->in1);
            test.immediate = cmp->imm;
        }
        break;
    }
    default: test.left = WIRE_NONE; break;
    }
    return test;
}

static bool prove_integer_test(uint8_t cc, IntRange left, IntRange right, bool *taken) {
    if (cc == CC_EQ || cc == CC_NE) {
        if (left.lo == left.hi && right.lo == right.hi)
            *taken = eval_cmp(cc, left.lo, right.lo);
        else if (left.hi < right.lo || right.hi < left.lo)
            *taken = cc == CC_NE;
        else
            return false;
        return true;
    }
    if (cc >= CC_LO && ((left.lo < 0 && left.hi >= 0) || (right.lo < 0 && right.hi >= 0)))
        return false;
    bool a = eval_cmp(cc, left.lo, right.hi), b = eval_cmp(cc, left.hi, right.lo);
    if (a != b) return false;
    *taken = a;
    return true;
}

static void refine_integer_test(IntRangeState *state, uint16_t slot, uint8_t cc,
                                IntRange range, IntRange bound) {
    if (slot == WIRE_NONE || bound.lo != bound.hi) return;
    int64_t value = bound.lo;
    if (cc >= CC_LO) {
        /* Signed and unsigned ordering agree within either half of the domain. */
        if (value >= 0 ? range.lo < 0 : range.hi >= 0) return;
        cc -= CC_LO - CC_LT;
    }
    switch (cc) {
    case CC_EQ: range = bound; break;
    case CC_NE:
        if (range.lo == value && value < INT64_MAX) range.lo++;
        if (range.hi == value && value > INT64_MIN) range.hi--;
        break;
    case CC_LT: case CC_LE:
        if (cc == CC_LT && value > INT64_MIN) value--;
        if (value < range.hi) range.hi = value;
        break;
    case CC_GT: case CC_GE:
        if (cc == CC_GT && value < INT64_MAX) value++;
        if (value > range.lo) range.lo = value;
        break;
    default: return;
    }
    set_slot_range(state, slot, range);
}

/* Preserve the current path's slot ranges through branches with a single
 * forward predecessor. At joins and loop headers, start with unknown slots.
 * A read that predates a join or a write cannot use the slot's current range. */
static CF_NOINLINE void contract_ranges(const IPCore *core);

static void pass_contract_ranges(const IPCore *core) {
    if (!core->has_contract_checks || core->label_addresses || core->has_tail_call || cf_ptr_size() != 8) return;
    contract_ranges(core);
}

static CF_NOINLINE void contract_ranges(const IPCore *core) {
    uint32_t start = core->start_node, end = core->end_node;
    for (uint32_t i = start; i < end; i++) {
        const Node *n = &g_cf.nodes[i];
        if (n->flags & FLAG_DEAD) continue;
        if (n->op == OP_LABEL) {
            s_opt_lbl_uses[n->imm] = 0;
            s_opt_lbl_pos[n->imm] = i;
        }
        if (n->op == OP_SWITCH_TBL || n->op == OP_JMP_IND || n->op == OP_CORE_TAIL) return;
    }
    for (uint32_t i = start; i < end; i++) {
        const Node *n = &g_cf.nodes[i];
        if ((n->flags & FLAG_DEAD) || !is_opt_branch(n->op)) continue;
        uint32_t *pred = &s_opt_lbl_uses[n->imm];
        *pred = *pred ? UINT32_MAX : i + 1;
    }

    uint32_t writes[MAX_LOCALS] = {0};
    IntRangeState state = {.first_read = start};
    IntRangeEdge edges[DOM_SNAP_MAX] = {0};
    bool fallthrough = true;
    for (uint32_t i = start; i < end; i++) {
        Node *n = &g_cf.nodes[i];
        if (n->flags & FLAG_DEAD) continue;
        if (n->op == OP_LABEL) {
            uint32_t pred = s_opt_lbl_uses[n->imm];
            if (!pred) continue;
            memset(state.known, 0, sizeof(state.known));
            state.first_read = i + 1;
            for (size_t j = 0; j < DOM_SNAP_MAX; j++) {
                if (edges[j].branch != pred) continue;
                if (!fallthrough && pred <= i) state = edges[j].state;
                edges[j].branch = 0;
                break;
            }
            fallthrough = true;
        } else if (fallthrough && n->op == OP_FFLOP_WR && (uint32_t)n->imm < MAX_LOCALS) {
            unsigned budget = 32;
            IntRange range = integer_range(&state, writes, n->in0, &budget);
            set_slot_range(&state, (uint16_t)n->imm, range);
            writes[n->imm] = i;
        } else if (fallthrough && is_opt_branch(n->op)) {
            IntTest test = integer_branch(n);
            IntRange left = full_range, right = full_range;
            uint16_t slot = WIRE_NONE;
            if (test.left != WIRE_NONE && !(g_cf.nodes[test.left].flags & FLAG_FLOAT) &&
                (test.right == WIRE_NONE || !(g_cf.nodes[test.right].flags & FLAG_FLOAT))) {
                unsigned budget = 32;
                left = integer_range(&state, writes, test.left, &budget);
                right = test.right == WIRE_NONE ? (IntRange){test.immediate, test.immediate} :
                    integer_range(&state, writes, test.right, &budget);
                slot = range_slot(&state, writes, test.left);
                uint16_t other_slot = range_slot(&state, writes, test.right);
                if (slot == WIRE_NONE && other_slot != WIRE_NONE && left.lo == left.hi) {
                    static const uint8_t swapped[] = {CC_EQ, CC_NE, CC_GT, CC_GE, CC_LT, CC_LE,
                                                      CC_HI, CC_HS, CC_LO, CC_LS};
                    IntRange constant = left;
                    left = right;
                    right = constant;
                    slot = other_slot;
                    other_slot = WIRE_NONE;
                    test.cc = swapped[test.cc];
                }
                bool taken;
                bool same_value = test.left == test.right || (slot != WIRE_NONE && slot == other_slot);
                if (same_value || prove_integer_test(test.cc, left, right, &taken)) {
                    if (same_value) taken = eval_cmp(test.cc, 0, 0);
                    n->op = taken ? OP_JMP : OP_NOP;
                    n->in0 = n->in1 = n->in2 = WIRE_NONE;
                    n->aux = 0;
                    if (!taken) n->flags |= FLAG_DEAD;
                    g_cf.stat_const_fold++;
                    if (!taken) continue;
                }
            }
            if (s_opt_lbl_uses[n->imm] == i + 1 && s_opt_lbl_pos[n->imm] > i) {
                for (size_t j = 0; j < DOM_SNAP_MAX; j++) {
                    if (edges[j].branch) continue;
                    edges[j] = (IntRangeEdge){.branch = i + 1, .state = state};
                    refine_integer_test(&edges[j].state, slot, test.cc, left, right);
                    break;
                }
            }
            if (n->op == OP_JMP) fallthrough = false;
            else refine_integer_test(&state, slot, invert_cc(test.cc), left, right);
        } else if (n->op == OP_RET) {
            fallthrough = false;
        }
    }
}

