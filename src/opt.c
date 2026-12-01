/* ============================================================================
 * CFabric — 3-Pass FPGA Logic Synthesis Optimizer (Zero Malloc)
 * Passes per IP Core:
 *   1. Copy Bypass, Constant Prop, Strength Reduction, Immediate ALU,
 *      Fused Compare-Branch / Compare-MUX, Base+Offset Memory Folding
 *   2. Integer & Floating-Point DSP Slice Fusion (MADD, MSUB, ADD_SHL, FMADD, FMSUB)
 *   3. Backwards Liveness Dead-Wire Pruning (DCE)
 * ============================================================================ */
#include "cfabric_ir.h"

#include <string.h>

/* ============================================================================
 * Pass 0: Validate Outlined Parallel Regions (--parallel)
 *
 * A wrongly parallelized loop is a silent data race, so every `__cf_par_*`
 * core is proven safe before any optimization runs. Anything unproven aborts
 * compilation with a diagnostic: the user asked for parallelism, and a race is
 * never an acceptable answer.
 *   - no store may address global/string-pool memory (frame and captured
 *     pointer targets are fine),
 *   - no call to a core that is not pure,
 *   - no call to an extern outside the pure-math/libc whitelist,
 *   - no MMIO / port I/O.
 * ============================================================================ */
/* Spatial unroll duplicates a body into one FSM state. That is only sound when
 * every lane is independent and touches no shared resource: no memory port (one
 * address per cycle), no call (no second FSM wired in), no I/O. The frontend
 * filters on tokens; this is the netlist-level backstop (macros, pointers). */
static void cf_opt_validate_unrolled(void) {
    if (g_cf.par_threads <= 1) return;
    for (uint32_t c = 0; c < g_cf.core_count; c++) {
        IPCore *core = &g_cf.cores[c];
        if (!core->is_defined || core->par_unrolled < 2) continue;
        uint32_t lo = core->par_unroll_start > core->start_node
                        ? core->par_unroll_start : core->start_node;
        uint32_t hi = core->par_unroll_end > lo ? core->par_unroll_end : core->end_node;
        for (uint32_t i = lo; i < hi; i++) {
            const Node *n = &g_cf.nodes[i];
            if (n->flags & FLAG_DEAD) continue;
            uint8_t op = n->op;
            bool bad = (op == OP_MEM_LD || op == OP_MEM_ST || op == OP_VLOAD ||
                        op == OP_VSTORE || op == OP_CORE_CALL || op == OP_CORE_TAIL ||
                        op == OP_EXTERN_CALL || op == OP_CALL_IND || op == OP_ARG ||
                        op == OP_PEEK8 || op == OP_PEEK32 || op == OP_PEEK64 ||
                        op == OP_POKE8 || op == OP_POKE32 || op == OP_POKE64 ||
                        op == OP_INB || op == OP_OUTB || op == OP_OUTW);
            if (bad) {
                cf_die(0, "--parallel: cannot spatially unroll loop in '%s': the body "
                          "reaches memory, a call or I/O, which the RTL has only one "
                          "port for (remove --parallel or the unroll factor)",
                       core->name);
            }
        }
    }
}

static void cf_opt_validate_parallel(void) {
    if (g_cf.par_threads <= 0) return;

    bool any = false;
    for (uint32_t c = 0; c < g_cf.core_count; c++) {
        if (g_cf.cores[c].is_defined && strncmp(g_cf.cores[c].name, "__cf_par_", 9) == 0) {
            any = true;
            break;
        }
    }
    if (!any) return;

    /* Fixpoint: core purity = no shared store, pure externs, pure callees. */
    static bool pure[MAX_CORES];
    for (uint32_t c = 0; c < g_cf.core_count; c++) pure[c] = true;
    for (bool changed = true; changed; ) {
        changed = false;
        for (uint32_t c = 0; c < g_cf.core_count; c++) {
            if (!pure[c] || !g_cf.cores[c].is_defined) continue;
            IPCore *core = &g_cf.cores[c];
            for (uint32_t i = core->start_node; i < core->end_node; i++) {
                const Node *n = &g_cf.nodes[i];
                if (n->flags & FLAG_DEAD) continue;
                bool bad = false;
                if (cf_par_op_stores(n->op) && cf_par_addr_shared(n->in0, 0)) {
                    bad = true;
                } else if (n->op == OP_ARG && cf_par_addr_shared(n->in0, 0)) {
                    /* passing a global to a callee: it may write through it */
                    bad = true;
                } else if (n->op == OP_EXTERN_CALL) {
                    if (n->imm < 0 || (uint32_t)n->imm >= g_cf.extern_count ||
                        !cf_par_extern_pure(g_cf.externs[n->imm].name)) bad = true;
                } else if (n->op == OP_INB || n->op == OP_PEEK8 ||
                           n->op == OP_PEEK32 || n->op == OP_PEEK64) {
                    /* reads of device memory are not proven side-effect free */
                    continue;
                } else if ((n->op == OP_CORE_CALL || n->op == OP_CORE_TAIL) &&
                           n->imm >= 0 && (uint32_t)n->imm < g_cf.core_count &&
                           !pure[n->imm]) {
                    bad = true;
                }
                if (bad) { pure[c] = false; changed = true; break; }
            }
        }
    }

    for (uint32_t c = 0; c < g_cf.core_count; c++) {
        IPCore *core = &g_cf.cores[c];
        if (!core->is_defined || strncmp(core->name, "__cf_par_", 9) != 0) continue;
        for (uint32_t i = core->start_node; i < core->end_node; i++) {
            const Node *n = &g_cf.nodes[i];
            if (n->flags & FLAG_DEAD) continue;
            if (cf_par_op_stores(n->op) && cf_par_addr_shared(n->in0, 0)) {
                cf_die(0, "--parallel: loop '%s' stores to global memory; it cannot be "
                          "parallelized safely (use a per-iteration index into a buffer "
                          "or remove --parallel)", core->name);
            }
            if (n->op == OP_ARG && cf_par_addr_shared(n->in0, 0)) {
                cf_die(0, "--parallel: loop '%s' passes global memory to a function; "
                          "the callee may write through it, so the iterations are not "
                          "independent (remove --parallel)", core->name);
            }
            if (n->op == OP_EXTERN_CALL &&
                (n->imm < 0 || (uint32_t)n->imm >= g_cf.extern_count ||
                 !cf_par_extern_pure(g_cf.externs[n->imm].name))) {
                cf_die(0, "--parallel: loop '%s' calls impure extern '%s'; it cannot be "
                          "parallelized safely (remove --parallel)", core->name,
                       (n->imm >= 0 && (uint32_t)n->imm < g_cf.extern_count)
                           ? g_cf.externs[n->imm].name : "?");
            }
            if ((n->op == OP_CORE_CALL || n->op == OP_CORE_TAIL) &&
                n->imm >= 0 && (uint32_t)n->imm < g_cf.core_count && !pure[n->imm]) {
                cf_die(0, "--parallel: loop '%s' calls '%s', which writes shared state; "
                          "it cannot be parallelized safely (remove --parallel)",
                       core->name, g_cf.cores[n->imm].name);
            }
            if (n->op == OP_INB || n->op == OP_OUTB || n->op == OP_OUTW) {
                cf_die(0, "--parallel: loop '%s' performs port I/O; it cannot be "
                          "parallelized (remove --parallel)", core->name);
            }
        }
    }
}

static uint16_t resolve_copy(uint16_t w) {
    while (w != WIRE_NONE && g_cf.nodes[w].op == OP_COPY) {
        w = g_cf.nodes[w].in0;
    }
    return w;
}

static uint32_t opt_add_const(int64_t val) {
    if (g_cf.const_count >= MAX_CONSTS) {
        cf_die(0, "optimizer constant pool overflow");
    }
    uint32_t idx = g_cf.const_count++;
    g_cf.consts[idx] = val;
    return idx;
}

static int is_pow2(int64_t v) {
    if (v <= 0 || (v & (v - 1)) != 0) return -1;
    int k = 0;
    uint64_t u = (uint64_t)v;
    while ((u & 1u) == 0) { u >>= 1; k++; }
    return k;
}

static uint8_t invert_cc(uint8_t cc) {
    switch (cc) {
    case CC_EQ: return CC_NE;
    case CC_NE: return CC_EQ;
    case CC_LT: return CC_GE;
    case CC_GE: return CC_LT;
    case CC_LE: return CC_GT;
    case CC_GT: return CC_LE;
    case CC_LO: return CC_HS;
    case CC_HS: return CC_LO;
    case CC_LS: return CC_HI;
    case CC_HI: return CC_LS;
    default:    return CC_NE;
    }
}

static int eval_cmp(uint8_t cc, int64_t a, int64_t b) {
    switch (cc) {
    case CC_EQ: return a == b;
    case CC_NE: return a != b;
    case CC_LT: return a < b;
    case CC_LE: return a <= b;
    case CC_GT: return a > b;
    case CC_GE: return a >= b;
    case CC_LO: return (uint64_t)a < (uint64_t)b;
    case CC_LS: return (uint64_t)a <= (uint64_t)b;
    case CC_HI: return (uint64_t)a > (uint64_t)b;
    case CC_HS: return (uint64_t)a >= (uint64_t)b;
    default:    return 0;
    }
}

static bool is_int_const(uint16_t w, int64_t *out) {
    if (w == WIRE_NONE) return false;
    Node *n = &g_cf.nodes[w];
    if (n->op == OP_CONST && !(n->flags & FLAG_FLOAT)) {
        *out = g_cf.consts[n->imm];
        return true;
    }
    return false;
}

static bool is_fp_const_val(uint16_t w, double *out) {
    if (w == WIRE_NONE) return false;
    const Node *n = &g_cf.nodes[w];
    if (n->op == OP_CONST && (n->flags & FLAG_FLOAT)) {
        if (n->flags & FLAG_F32) {
            uint32_t bits = (uint32_t)g_cf.consts[n->imm];
            float f = 0.0f;
            memcpy(&f, &bits, 4);
            *out = (double)f;
        } else {
            double d = 0.0;
            memcpy(&d, &g_cf.consts[n->imm], 8);
            *out = d;
        }
        return true;
    }
    return false;
}

static bool same_fp_val(uint16_t u, uint16_t v, uint32_t bb_start) {
    if (u == v) return true;
    if (u == WIRE_NONE || v == WIRE_NONE) return false;
    const Node *nu = &g_cf.nodes[u], *nv = &g_cf.nodes[v];
    if (nu->op == OP_CONST && nv->op == OP_CONST &&
        (nu->flags & (FLAG_FLOAT | FLAG_F32)) == (nv->flags & (FLAG_FLOAT | FLAG_F32)) &&
        g_cf.consts[nu->imm] == g_cf.consts[nv->imm]) {
        return true;
    }
    if (nu->op == OP_FFLOP_RD && nv->op == OP_FFLOP_RD && nu->imm == nv->imm &&
        u >= bb_start && v >= bb_start) {
        uint32_t lo = u < v ? u : v, hi = u < v ? v : u;
        for (uint32_t k = lo + 1; k < hi; k++) {
            const Node *kn = &g_cf.nodes[k];
            if (!(kn->flags & FLAG_DEAD) && kn->op == OP_FFLOP_WR && kn->imm == nu->imm) return false;
        }
        return true;
    }
    return false;
}

static bool is_barrier_op(uint8_t op) {
    return op == OP_LABEL || op == OP_JMP || op == OP_BRZ || op == OP_BRNZ ||
           op == OP_BR_CMP || op == OP_BR_CMP_IMM || op == OP_BR_FCMP ||
           op == OP_CORE_CALL || op == OP_CORE_TAIL || op == OP_EXTERN_CALL ||
           op == OP_CALL_IND || op == OP_RET;
}

static bool is_vn_eligible(uint8_t op, uint8_t flags) {
    switch (op) {
    case OP_FFLOP_RD:
    case OP_GLOB_ADDR: case OP_STACK_ADDR: case OP_STR_ADDR: case OP_VA_BASE:
    case OP_ADD: case OP_SUB: case OP_MUL: case OP_AND: case OP_OR: case OP_XOR:
    case OP_SHL: case OP_ASR: case OP_LSR: case OP_NEG: case OP_BITNOT: case OP_LNOT: case OP_ABS:
    case OP_POPCNT: case OP_CTZ:
    case OP_ADD_IMM: case OP_SUB_IMM: case OP_SHL_IMM: case OP_ASR_IMM: case OP_LSR_IMM: case OP_AND_IMM:
    case OP_SXTB: case OP_SXTH: case OP_SXTW: case OP_UXTB: case OP_UXTH: case OP_UXTW:
    case OP_FADD: case OP_FSUB: case OP_FMUL: case OP_FDIV: case OP_FNEG: case OP_FABS:
    case OP_FSQRT: case OP_FFLOOR: case OP_FMIN: case OP_FMAX:
    case OP_ITOF: case OP_UTOF: case OP_FTOI: case OP_FTOU: case OP_F32_TO_F64: case OP_F64_TO_F32:
    case OP_DSP_ADD_SHL: case OP_DSP_ADD_ASR: case OP_DSP_MADD: case OP_DSP_MSUB:
    case OP_DSP_FMADD: case OP_DSP_FMSUB:
        return true;
    case OP_CONST:
        return (flags & FLAG_FLOAT) != 0; /* deduplicate FP literals in same BB */
    default:
        return false;
    }
}

static bool is_comm_op(uint8_t op) {
    return op == OP_ADD || op == OP_MUL || op == OP_AND || op == OP_OR || op == OP_XOR ||
           op == OP_FADD || op == OP_FMUL;
}

static uint32_t s_opt_lbl_pos[MAX_LABELS];
static uint32_t s_opt_lbl_uses[MAX_LABELS];

/* Exact non-aliasing check for two base wires (e.g. distinct STACK_ADDR offsets or STACK vs GLOB) */
static bool mem_bases_disjoint(uint16_t b1, int32_t off1, uint16_t b2, int32_t off2) {
    if (b1 == WIRE_NONE || b2 == WIRE_NONE) return false;
    const Node *n1 = &g_cf.nodes[b1], *n2 = &g_cf.nodes[b2];
    if (n1->op == OP_STACK_ADDR && n2->op == OP_GLOB_ADDR) return true;
    if (n1->op == OP_GLOB_ADDR  && n2->op == OP_STACK_ADDR) return true;
    if (n1->op == OP_VA_BASE && n2->op == OP_VA_BASE) return n1->imm == n2->imm;
    if (n1->op == OP_STACK_ADDR && n2->op == OP_STACK_ADDR) {
        int64_t a1 = (int64_t)n1->imm + (int64_t)off1;
        int64_t a2 = (int64_t)n2->imm + (int64_t)off2;
        if (a1 + 8 <= a2 || a2 + 8 <= a1) return true;
    }
    return false;
}

/* Single-predecessor forward-branch snapshot for Cross-BB Dominating Load-CSE */
#define DOM_SNAP_MAX 8
typedef struct {
    int32_t  lbl_id;
    uint32_t br_pos;
    int      lc_cnt;
    uint16_t lc_wire[16], lc_base[16], lc_idx[16];
    int32_t  lc_imm[16];
    uint8_t  lc_aux[16];
    int      vn_cnt;
    uint16_t vn_wire[48];
} DomSnap;

static void pass_const_and_sr(uint32_t start, uint32_t end) {
    uint32_t bb_start = start;

    /* Pre-count label uses & positions for Cross-BB Dominating Load-CSE */
    for (uint32_t i = start; i < end; i++) {
        const Node *n = &g_cf.nodes[i];
        if (!(n->flags & FLAG_DEAD) && n->op == OP_LABEL) {
            s_opt_lbl_uses[n->imm] = 0;
        }
    }
    for (uint32_t i = start; i < end; i++) {
        const Node *n = &g_cf.nodes[i];
        if (!(n->flags & FLAG_DEAD) &&
            (n->op == OP_JMP || n->op == OP_BRZ || n->op == OP_BRNZ ||
             n->op == OP_BR_CMP || n->op == OP_BR_CMP_IMM || n->op == OP_BR_FCMP)) {
            s_opt_lbl_uses[n->imm]++;
        }
    }

    /* Per-BB + Dominated-Fallthrough Local Value Numbering (Pure CSE) table */
    uint16_t vn_wire[48];
    int      vn_cnt = 0;

    /* Per-BB + Cross-BB Dominating Load-CSE & Store-to-Load Forwarding cache */
    uint16_t lc_wire[16];
    uint16_t lc_base[16], lc_idx[16];
    int32_t  lc_imm[16];
    uint8_t  lc_aux[16];
    int      lc_cnt = 0;

    DomSnap  snaps[DOM_SNAP_MAX];
    int      n_snaps = 0;
    bool     prev_uncond_term = false;
    uint32_t last_call_pos = 0;

    for (uint32_t i = start; i < end; i++) {
        Node *n = &g_cf.nodes[i];
        if (n->flags & FLAG_DEAD) continue;

        /* Bypass OP_COPY on all inputs */
        n->in0 = resolve_copy(n->in0);
        n->in1 = resolve_copy(n->in1);
        n->in2 = resolve_copy(n->in2);

        uint8_t op = n->op;

        if (op == OP_LABEL) {
            bb_start = i + 1;
            if (s_opt_lbl_uses[n->imm] == 0) {
                /* Unused label (e.g. dead continue): fallthrough domination preserved! */
                if (prev_uncond_term) { lc_cnt = 0; vn_cnt = 0; }
            } else if (prev_uncond_term && s_opt_lbl_uses[n->imm] == 1) {
                /* Single-predecessor forward label after RET/JMP: restore dominating snapshot if call-free! */
                lc_cnt = 0; vn_cnt = 0;
                for (int s = 0; s < n_snaps; s++) {
                    if (snaps[s].lbl_id == n->imm && last_call_pos < snaps[s].br_pos) {
                        lc_cnt = snaps[s].lc_cnt;
                        memcpy(lc_wire, snaps[s].lc_wire, sizeof(lc_wire));
                        memcpy(lc_base, snaps[s].lc_base, sizeof(lc_base));
                        memcpy(lc_idx,  snaps[s].lc_idx,  sizeof(lc_idx));
                        memcpy(lc_imm,  snaps[s].lc_imm,  sizeof(lc_imm));
                        memcpy(lc_aux,  snaps[s].lc_aux,  sizeof(lc_aux));
                        vn_cnt = snaps[s].vn_cnt;
                        memcpy(vn_wire, snaps[s].vn_wire, sizeof(vn_wire));
                        break;
                    }
                }
            } else {
                lc_cnt = 0;
                vn_cnt = 0;
            }
            prev_uncond_term = false;
            continue;
        }

        if (op == OP_CORE_CALL || op == OP_CORE_TAIL || op == OP_EXTERN_CALL || op == OP_CALL_IND) {
            last_call_pos = i;
            lc_cnt = 0;
            vn_cnt = 0;
            bb_start = i + 1;
            prev_uncond_term = (op == OP_CORE_TAIL);
            continue;
        }
        if (op == OP_JMP || op == OP_RET) {
            if (op == OP_JMP && s_opt_lbl_uses[n->imm] == 1 && (lc_cnt > 0 || vn_cnt > 0) && n_snaps < DOM_SNAP_MAX) {
                DomSnap *ds = &snaps[n_snaps++];
                ds->lbl_id = n->imm; ds->br_pos = i;
                ds->lc_cnt = lc_cnt;
                memcpy(ds->lc_wire, lc_wire, sizeof(lc_wire));
                memcpy(ds->lc_base, lc_base, sizeof(lc_base));
                memcpy(ds->lc_idx,  lc_idx,  sizeof(lc_idx));
                memcpy(ds->lc_imm,  lc_imm,  sizeof(lc_imm));
                memcpy(ds->lc_aux,  lc_aux,  sizeof(lc_aux));
                ds->vn_cnt = vn_cnt;
                memcpy(ds->vn_wire, vn_wire, sizeof(vn_wire));
            }
            lc_cnt = 0;
            vn_cnt = 0;
            bb_start = i + 1;
            prev_uncond_term = true;
            continue;
        }
        prev_uncond_term = false;

        if (op == OP_POKE8 || op == OP_POKE32 || op == OP_POKE64 || op == OP_VSTORE) {
            lc_cnt = 0;
        } else if (op == OP_MEM_ST) {
            /* Only evict load-cache entries that might alias this store! */
            int out_lc = 0;
            for (int c = 0; c < lc_cnt; c++) {
                if (n->in1 == WIRE_NONE && lc_idx[c] == WIRE_NONE &&
                    mem_bases_disjoint(n->in0, n->imm, lc_base[c], lc_imm[c])) {
                    if (out_lc != c) {
                        lc_wire[out_lc] = lc_wire[c]; lc_base[out_lc] = lc_base[c];
                        lc_idx[out_lc]  = lc_idx[c];  lc_imm[out_lc]  = lc_imm[c];
                        lc_aux[out_lc]  = lc_aux[c];
                    }
                    out_lc++;
                }
            }
            lc_cnt = out_lc;
            /* Store-to-Load Forwarding: record exact-width store value in load cache */
            uint16_t b_w = n->in0;
            uint16_t i_w = n->in1;
            uint16_t v_w = n->in2;
            uint8_t  mk  = MEM_AUX_KIND(n->aux);
            if (b_w != WIRE_NONE && v_w != WIRE_NONE && lc_cnt < 16 &&
                (mk == MEM_I64 || mk == MEM_F64 || mk == MEM_F32 ||
                 (mk == MEM_I32 && (g_cf.nodes[v_w].op == OP_SXTW ||
                                    (g_cf.nodes[v_w].op == OP_CONST && !(g_cf.nodes[v_w].flags & FLAG_FLOAT) &&
                                     g_cf.consts[g_cf.nodes[v_w].imm] >= -2147483648LL &&
                                     g_cf.consts[g_cf.nodes[v_w].imm] <= 2147483647LL))))) {
                lc_wire[lc_cnt] = v_w;
                lc_base[lc_cnt] = b_w;
                lc_idx[lc_cnt]  = i_w;
                lc_imm[lc_cnt]  = n->imm;
                lc_aux[lc_cnt]  = n->aux;
                lc_cnt++;
            }
        }
        if (op == OP_FFLOP_WR) {
            int32_t ws = n->imm;
            /* Evict cached FFLOP_RD(ws) from VN so subsequent reads get a fresh wire ID */
            for (int v = 0; v < vn_cnt; ) {
                const Node *vn = &g_cf.nodes[vn_wire[v]];
                if (vn->op == OP_FFLOP_RD && vn->imm == ws) {
                    vn_wire[v] = vn_wire[--vn_cnt];
                } else {
                    v++;
                }
            }
        }
        int64_t c0 = 0, c1 = 0;
        bool k0 = is_int_const(n->in0, &c0);
        bool k1 = is_int_const(n->in1, &c1);

        /* --- Constant Folding (Unary FP FNEG / FABS) --- */
        if ((op == OP_FNEG || op == OP_FABS) && n->in0 != WIRE_NONE &&
            g_cf.nodes[n->in0].op == OP_CONST && (g_cf.nodes[n->in0].flags & FLAG_FLOAT)) {
            uint64_t bits = (uint64_t)g_cf.consts[g_cf.nodes[n->in0].imm];
            uint64_t sbit = (n->flags & FLAG_F32) ? 0x80000000ULL : 0x8000000000000000ULL;
            bits = (op == OP_FNEG) ? (bits ^ sbit) : (bits & ~sbit);
            n->op  = OP_CONST;
            n->in0 = WIRE_NONE;
            n->imm = (int32_t)opt_add_const((int64_t)bits);
            g_cf.stat_const_fold++;
            /* fall through so FP literal enters VN */
            op = OP_CONST;
        }

        /* --- Constant Folding (Unary Int & Width Ext) --- */
        if (k0 && (op == OP_NEG || op == OP_BITNOT || op == OP_LNOT || op == OP_ABS ||
                   op == OP_SXTB || op == OP_SXTH || op == OP_SXTW ||
                   op == OP_UXTB || op == OP_UXTH || op == OP_UXTW)) {
            int64_t r = 0;
            switch (op) {
            case OP_NEG:    r = -c0; break;
            case OP_BITNOT: r = ~c0; break;
            case OP_LNOT:   r = (c0 == 0) ? 1 : 0; break;
            case OP_ABS:    r = (c0 < 0) ? -c0 : c0; break;
            case OP_SXTB:   r = (int64_t)(int8_t)c0; break;
            case OP_SXTH:   r = (int64_t)(int16_t)c0; break;
            case OP_SXTW:   r = (int64_t)(int32_t)c0; break;
            case OP_UXTB:   r = (int64_t)(uint8_t)c0; break;
            case OP_UXTH:   r = (int64_t)(uint16_t)c0; break;
            case OP_UXTW:   r = (int64_t)(uint32_t)c0; break;
            }
            n->op    = OP_CONST;
            n->flags = FLAG_PURE | (r >= 0 ? FLAG_NONNEG : 0);
            n->in0   = WIRE_NONE;
            n->imm   = (int32_t)opt_add_const(r);
            g_cf.stat_const_fold++;
            continue;
        }

        /* Redundant double extension: SXTW(SXTW(x)) -> COPY */
        if ((op == OP_SXTB || op == OP_SXTH || op == OP_SXTW ||
             op == OP_UXTB || op == OP_UXTH || op == OP_UXTW) &&
            n->in0 != WIRE_NONE && g_cf.nodes[n->in0].op == op) {
            n->op = OP_COPY;
            continue;
        }

        /* --- Constant Folding (Binary Int & CMP) --- */
        if (k0 && k1 && op >= OP_ADD && op <= OP_CMP && op != OP_NEG &&
            op != OP_BITNOT && op != OP_LNOT && op != OP_ABS) {
            int64_t r = 0;
            bool ok = true;
            switch (op) {
            case OP_ADD:  r = c0 + c1; break;
            case OP_SUB:  r = c0 - c1; break;
            case OP_MUL:  r = c0 * c1; break;
            case OP_SDIV: if (c1 == 0 || (c0 == INT64_MIN && c1 == -1)) ok = false; else r = c0 / c1; break;
            case OP_SMOD: if (c1 == 0 || (c0 == INT64_MIN && c1 == -1)) ok = false; else r = c0 % c1; break;
            case OP_UDIV: if (c1 == 0) ok = false; else r = (int64_t)((uint64_t)c0 / (uint64_t)c1); break;
            case OP_UMOD: if (c1 == 0) ok = false; else r = (int64_t)((uint64_t)c0 % (uint64_t)c1); break;
            case OP_AND:  r = c0 & c1; break;
            case OP_OR:   r = c0 | c1; break;
            case OP_XOR:  r = c0 ^ c1; break;
            case OP_SHL:  r = (int64_t)((uint64_t)c0 << (c1 & 63)); break;
            case OP_ASR:  r = c0 >> (c1 & 63); break;
            case OP_LSR:  r = (int64_t)((uint64_t)c0 >> (c1 & 63)); break;
            case OP_CMP:
                switch (n->aux) {
                case CC_EQ: r = (c0 == c1); break;
                case CC_NE: r = (c0 != c1); break;
                case CC_LT: r = (c0 <  c1); break;
                case CC_LE: r = (c0 <= c1); break;
                case CC_GT: r = (c0 >  c1); break;
                case CC_GE: r = (c0 >= c1); break;
                case CC_LO: r = ((uint64_t)c0 <  (uint64_t)c1); break;
                case CC_LS: r = ((uint64_t)c0 <= (uint64_t)c1); break;
                case CC_HI: r = ((uint64_t)c0 >  (uint64_t)c1); break;
                case CC_HS: r = ((uint64_t)c0 >= (uint64_t)c1); break;
                }
                break;
            default: ok = false; break;
            }
            if (ok) {
                n->op    = OP_CONST;
                n->flags = FLAG_PURE | (r >= 0 ? FLAG_NONNEG : 0);
                n->in0   = WIRE_NONE;
                n->in1   = WIRE_NONE;
                n->imm   = (int32_t)opt_add_const(r);
                g_cf.stat_const_fold++;
                continue;
            }
        }

        /* --- Algebraic Identities & Strength Reduction --- */
        if (op == OP_ADD) {
            if (k1 && c1 == 0) { n->op = OP_COPY; n->in1 = WIRE_NONE; continue; }
            if (k0 && c0 == 0) { n->op = OP_COPY; n->in0 = n->in1; n->in1 = WIRE_NONE; continue; }
            /* Canonicalize constant to right operand */
            if (k0 && !k1) { uint16_t t = n->in0; n->in0 = n->in1; n->in1 = t; c1 = c0; k1 = true; }
            if (k1 && c1 >= 0 && c1 <= 4095) {
                n->op  = OP_ADD_IMM;
                n->in1 = WIRE_NONE;
                n->imm = (int32_t)c1;
                goto vn_check;
            }
            if (k1 && c1 < 0 && -c1 <= 4095) {
                n->op  = OP_SUB_IMM;
                n->in1 = WIRE_NONE;
                n->imm = (int32_t)(-c1);
                goto vn_check;
            }
        } else if (op == OP_SUB) {
            if (k1 && c1 == 0) { n->op = OP_COPY; n->in1 = WIRE_NONE; continue; }
            if (k1 && c1 >= 0 && c1 <= 4095) {
                n->op  = OP_SUB_IMM;
                n->in1 = WIRE_NONE;
                n->imm = (int32_t)c1;
                goto vn_check;
            }
            if (k1 && c1 < 0 && -c1 <= 4095) {
                n->op  = OP_ADD_IMM;
                n->in1 = WIRE_NONE;
                n->imm = (int32_t)(-c1);
                goto vn_check;
            }
        } else if (op == OP_MUL) {
            if (k0 && !k1) { uint16_t t = n->in0; n->in0 = n->in1; n->in1 = t; c1 = c0; k1 = true; }
            if (k1) {
                if (c1 == 0) {
                    n->op = OP_CONST; n->in0 = n->in1 = WIRE_NONE;
                    n->imm = (int32_t)opt_add_const(0); n->flags = FLAG_PURE | FLAG_NONNEG;
                    g_cf.stat_const_fold++; continue;
                }
                if (c1 == 1) { n->op = OP_COPY; n->in1 = WIRE_NONE; continue; }
                int p2 = is_pow2(c1);
                if (p2 > 0) {
                    n->op = OP_SHL_IMM; n->aux = (uint8_t)p2; n->in1 = WIRE_NONE; goto vn_check;
                }
                /* Odd small multipliers *3, *5, *9 -> 1-cycle shifted-add / LEA! */
                if (c1 == 3 || c1 == 5 || c1 == 9) {
                    n->op  = OP_DSP_ADD_SHL;
                    n->in1 = n->in0;
                    n->aux = (c1 == 3) ? 1 : (c1 == 5 ? 2 : 3);
                    g_cf.stat_dsp_fusions++;
                    goto vn_check;
                }
            }
        } else if (op == OP_UDIV && k1) {
            if (c1 == 1) { n->op = OP_COPY; n->in1 = WIRE_NONE; continue; }
            int p2 = is_pow2(c1);
            if (p2 > 0) { n->op = OP_LSR_IMM; n->aux = (uint8_t)p2; n->in1 = WIRE_NONE; goto vn_check; }
        } else if (op == OP_UMOD && k1) {
            int p2 = is_pow2(c1);
            if (p2 >= 0) {
                n->op = OP_AND_IMM; n->in1 = WIRE_NONE;
                n->imm = (int32_t)opt_add_const(c1 - 1);
                n->flags |= FLAG_NONNEG;
                continue;
            }
        } else if (op == OP_SHL && k1) {
            if ((c1 & 63) == 0) { n->op = OP_COPY; n->in1 = WIRE_NONE; continue; }
            n->op = OP_SHL_IMM; n->aux = (uint8_t)(c1 & 63); n->in1 = WIRE_NONE; continue;
        } else if (op == OP_ASR && k1) {
            if ((c1 & 63) == 0) { n->op = OP_COPY; n->in1 = WIRE_NONE; continue; }
            n->op = OP_ASR_IMM; n->aux = (uint8_t)(c1 & 63); n->in1 = WIRE_NONE; continue;
        } else if (op == OP_LSR && k1) {
            if ((c1 & 63) == 0) { n->op = OP_COPY; n->in1 = WIRE_NONE; continue; }
            n->op = OP_LSR_IMM; n->aux = (uint8_t)(c1 & 63); n->in1 = WIRE_NONE; continue;
        } else if (op == OP_AND && k1 && is_pow2(c1 + 1) >= 1) {
            n->op = OP_AND_IMM; n->in1 = WIRE_NONE; n->imm = (int32_t)opt_add_const(c1);
            n->flags |= FLAG_NONNEG; continue;
        } else if (op == OP_CMP && k1 &&
                   (c1 >= 0 && (c1 <= 4095 || ((c1 & 4095) == 0 && c1 <= 61440)))) {
            n->op  = OP_CMP_IMM;
            n->in1 = WIRE_NONE;
            n->imm = (int32_t)c1;
            continue;
        }

        /* --- Constant Branch Folding & Immediate BR_CMP Strength Reduction --- */
        if ((op == OP_BRZ || op == OP_BRNZ) && k0) {
            bool taken = (op == OP_BRZ) ? (c0 == 0) : (c0 != 0);
            n->op  = taken ? OP_JMP : OP_NOP;
            n->in0 = WIRE_NONE;
            g_cf.stat_const_fold++;
            continue;
        }
        if (op == OP_BR_CMP && k0 && k1) {
            bool taken = eval_cmp(n->aux, c0, c1) != 0;
            n->op  = taken ? OP_JMP : OP_NOP;
            n->in0 = n->in1 = WIRE_NONE;
            g_cf.stat_const_fold++;
            continue;
        }
        if (op == OP_BR_CMP && k1 && c1 >= 0 && (c1 <= 4095 || ((c1 & 4095) == 0 && c1 <= 61440))) {
            n->op   = OP_BR_CMP_IMM;
            n->in1  = WIRE_NONE;
            n->next = (uint16_t)c1;
            continue;
        }
        if (op == OP_BR_CMP_IMM && k0) {
            bool taken = eval_cmp(n->aux, c0, (int64_t)(uint16_t)n->next) != 0;
            n->op  = taken ? OP_JMP : OP_NOP;
            n->in0 = WIRE_NONE;
            g_cf.stat_const_fold++;
            continue;
        }

        /* --- Fused Compare-and-Branch (BRZ / BRNZ of CMP / CMP_IMM / FCMP in same BB) --- */
        if ((op == OP_BRZ || op == OP_BRNZ) && n->in0 != WIRE_NONE && n->in0 >= bb_start) {
            Node *cn = &g_cf.nodes[n->in0];
            if (cn->op == OP_CMP) {
                n->op  = OP_BR_CMP;
                n->aux = (op == OP_BRZ) ? invert_cc(cn->aux) : cn->aux;
                n->in0 = cn->in0;
                n->in1 = cn->in1;
                op = n->op;
            } else if (cn->op == OP_CMP_IMM && cn->imm >= 0 && cn->imm <= 61440) {
                n->op   = OP_BR_CMP_IMM;
                n->aux  = (op == OP_BRZ) ? invert_cc(cn->aux) : cn->aux;
                n->in0  = cn->in0;
                n->in1  = WIRE_NONE;
                n->next = (uint16_t)cn->imm;
                op = n->op;
            } else if (cn->op == OP_FCMP) {
                n->op    = OP_BR_FCMP;
                n->aux   = (op == OP_BRZ) ? invert_cc(cn->aux) : cn->aux;
                n->flags = (cn->flags & FLAG_F32);
                n->in0   = cn->in0;
                n->in1   = cn->in1;
                op = n->op;
            }
        }
        /* Snapshot dominated (lc, vn) for single-pred forward targets & reset bb_start (fallthrough keeps lc/vn!) */
        if (op == OP_BRZ || op == OP_BRNZ || op == OP_BR_CMP || op == OP_BR_CMP_IMM || op == OP_BR_FCMP) {
            if (s_opt_lbl_uses[n->imm] == 1 && (lc_cnt > 0 || vn_cnt > 0) && n_snaps < DOM_SNAP_MAX) {
                DomSnap *ds = &snaps[n_snaps++];
                ds->lbl_id = n->imm; ds->br_pos = i;
                ds->lc_cnt = lc_cnt;
                memcpy(ds->lc_wire, lc_wire, sizeof(lc_wire));
                memcpy(ds->lc_base, lc_base, sizeof(lc_base));
                memcpy(ds->lc_idx,  lc_idx,  sizeof(lc_idx));
                memcpy(ds->lc_imm,  lc_imm,  sizeof(lc_imm));
                memcpy(ds->lc_aux,  lc_aux,  sizeof(lc_aux));
                ds->vn_cnt = vn_cnt;
                memcpy(ds->vn_wire, vn_wire, sizeof(vn_wire));
            }
            bb_start = i + 1;
            continue;
        }

        /* --- Fused Compare-MUX --- */
        if (op == OP_MUX && n->in2 != WIRE_NONE && n->in2 >= bb_start) {
            int64_t sc = 0;
            if (is_int_const(n->in2, &sc)) {
                n->op  = OP_COPY;
                n->in0 = (sc != 0) ? n->in0 : n->in1;
                n->in1 = n->in2 = WIRE_NONE;
                g_cf.stat_const_fold++;
                continue;
            }
            Node *cn = &g_cf.nodes[n->in2];
            if (cn->op == OP_FCMP && (n->flags & FLAG_FLOAT) &&
                !(g_cf.cli_flags & CLI_VERILOG)) {
                uint16_t a = cn->in0, b = cn->in1, t = n->in0, f = n->in1;
                uint8_t cc = cn->aux;
                if (cc == CC_LT || cc == CC_LE) {
                    if (same_fp_val(t, a, bb_start) && same_fp_val(f, b, bb_start)) {
                        n->op = OP_FMIN; n->in0 = a; n->in1 = b; n->in2 = WIRE_NONE;
                        g_cf.stat_const_fold++; continue;
                    }
                    if (same_fp_val(t, b, bb_start) && same_fp_val(f, a, bb_start)) {
                        n->op = OP_FMAX; n->in0 = b; n->in1 = a; n->in2 = WIRE_NONE;
                        g_cf.stat_const_fold++; continue;
                    }
                    /* Chained clamp: (v < lo) ? lo : fmin(hi, v) -> fmax(lo, fmin(hi, v)) when lo <= hi */
                    double lo = 0.0, hi = 0.0;
                    if (same_fp_val(t, b, bb_start) && f >= bb_start &&
                        g_cf.nodes[f].op == OP_FMIN && same_fp_val(g_cf.nodes[f].in1, a, bb_start) &&
                        is_fp_const_val(b, &lo) && is_fp_const_val(g_cf.nodes[f].in0, &hi) && lo <= hi) {
                        n->op = OP_FMAX; n->in0 = t; n->in1 = f; n->in2 = WIRE_NONE;
                        g_cf.stat_const_fold++; continue;
                    }
                } else if (cc == CC_GT || cc == CC_GE) {
                    if (same_fp_val(t, a, bb_start) && same_fp_val(f, b, bb_start)) {
                        n->op = OP_FMAX; n->in0 = a; n->in1 = b; n->in2 = WIRE_NONE;
                        g_cf.stat_const_fold++; continue;
                    }
                    if (same_fp_val(t, b, bb_start) && same_fp_val(f, a, bb_start)) {
                        n->op = OP_FMIN; n->in0 = b; n->in1 = a; n->in2 = WIRE_NONE;
                        g_cf.stat_const_fold++; continue;
                    }
                    double lo = 0.0, hi = 0.0;
                    if (same_fp_val(t, b, bb_start) && f >= bb_start &&
                        g_cf.nodes[f].op == OP_FMAX && same_fp_val(g_cf.nodes[f].in1, a, bb_start) &&
                        is_fp_const_val(b, &hi) && is_fp_const_val(g_cf.nodes[f].in0, &lo) && lo <= hi) {
                        n->op = OP_FMIN; n->in0 = t; n->in1 = f; n->in2 = WIRE_NONE;
                        g_cf.stat_const_fold++; continue;
                    }
                }
            }
            if (cn->op == OP_CMP_IMM && !(n->flags & FLAG_FLOAT) && cn->imm >= 0 && cn->imm <= 4095) {
                /* Special bit-0 test MUX fusion: ((x & 1) == 0) ? a : b  (or != 0) */
                if (cn->imm == 0 && (cn->aux == CC_EQ || cn->aux == CC_NE) &&
                    cn->in0 != WIRE_NONE && cn->in0 >= bb_start &&
                    g_cf.nodes[cn->in0].op == OP_AND_IMM &&
                    g_cf.consts[g_cf.nodes[cn->in0].imm] == 1) {
                    uint16_t even_w = (cn->aux == CC_EQ) ? n->in0 : n->in1;
                    uint16_t odd_w  = (cn->aux == CC_EQ) ? n->in1 : n->in0;
                    uint8_t  inc    = 0;
                    if (odd_w >= bb_start && g_cf.nodes[odd_w].op == OP_ADD_IMM &&
                        g_cf.nodes[odd_w].imm == 1) {
                        odd_w = g_cf.nodes[odd_w].in0;
                        inc   = 1; /* ARM64 csinc rd, even_w, odd_w, eq! */
                    }
                    n->op  = OP_MUX_TST1;
                    n->aux = inc;
                    n->in0 = even_w;
                    n->in1 = odd_w;
                    n->in2 = g_cf.nodes[cn->in0].in0;
                    continue;
                }
                n->op  = OP_MUX_CMP_IMM;
                n->aux = cn->aux;
                n->in2 = cn->in0;
                n->imm = cn->imm;
                continue;
            }
        }

        /* --- Constant Index & Base + Immediate Offset Folding on OP_MEM_LD / OP_MEM_ST --- */
        if ((op == OP_MEM_LD || op == OP_MEM_ST) && n->in1 != WIRE_NONE) {
            int64_t ic = 0;
            if (is_int_const(n->in1, &ic)) {
                int64_t total = (int64_t)n->imm + (ic << MEM_AUX_SCALE(n->aux));
                if (total >= 0 && total <= 4095) {
                    n->in1 = WIRE_NONE;
                    n->imm = (int32_t)total;
                    n->aux = MEM_AUX(MEM_AUX_KIND(n->aux), 0);
                    g_cf.stat_const_fold++;
                }
            }
        }
        if ((op == OP_MEM_LD || op == OP_MEM_ST) && n->in1 == WIRE_NONE &&
            n->in0 != WIRE_NONE && n->in0 >= bb_start) {
            Node *bn = &g_cf.nodes[n->in0];
            if (bn->op == OP_ADD_IMM && n->imm + bn->imm >= 0 && n->imm + bn->imm <= 4095) {
                n->in0 = bn->in0;
                n->imm += bn->imm;
            }
        }

        /* Same-BB Redundant Load Elimination (Load-CSE on folded & VN-canonicalized wires) */
        if (n->op == OP_MEM_LD && n->in0 != WIRE_NONE) {
            int hit = -1;
            for (int c = 0; c < lc_cnt; c++) {
                if (lc_base[c] == n->in0 && lc_idx[c] == n->in1 &&
                    lc_imm[c] == n->imm && lc_aux[c] == n->aux) {
                    hit = c; break;
                }
            }
            if (hit >= 0) {
                n->op  = OP_COPY;
                n->in0 = lc_wire[hit];
                n->in1 = WIRE_NONE;
                n->in2 = WIRE_NONE;
                g_cf.stat_const_fold++;
                continue;
            }
            if (lc_cnt < 16) {
                lc_wire[lc_cnt] = (uint16_t)i;
                lc_base[lc_cnt] = n->in0;
                lc_idx[lc_cnt]  = n->in1;
                lc_imm[lc_cnt]  = n->imm;
                lc_aux[lc_cnt]  = n->aux;
                lc_cnt++;
            }
            continue;
        }

    vn_check:
        /* --- Per-BB Local Value Numbering (Pure Expression CSE) --- */
        op = n->op;
        if (is_vn_eligible(op, n->flags)) {
            uint32_t max_dist = (op == OP_CONST || op == OP_GLOB_ADDR || op == OP_STACK_ADDR ||
                                 op == OP_VA_BASE) ? 18u : 36u;
            uint8_t fmask = n->flags & (FLAG_FLOAT | FLAG_F32);
            int hit = -1;
            for (int v = vn_cnt - 1; v >= 0; v--) {
                uint16_t ew = vn_wire[v];
                if (i - ew > max_dist) continue;
                const Node *en = &g_cf.nodes[ew];
                if (en->op != op || en->aux != n->aux ||
                    (en->flags & (FLAG_FLOAT | FLAG_F32)) != fmask) continue;
                if (op == OP_CONST) {
                    if (g_cf.consts[en->imm] == g_cf.consts[n->imm]) { hit = v; break; }
                    continue;
                }
                if (op == OP_AND_IMM) {
                    if (en->in0 == n->in0 && g_cf.consts[en->imm] == g_cf.consts[n->imm]) { hit = v; break; }
                    continue;
                }
                if (en->imm != n->imm || en->in2 != n->in2) continue;
                if ((en->in0 == n->in0 && en->in1 == n->in1) ||
                    (is_comm_op(op) && en->in0 == n->in1 && en->in1 == n->in0)) {
                    hit = v;
                    break;
                }
            }
            if (hit >= 0) {
                n->op  = OP_COPY;
                n->in0 = vn_wire[hit];
                n->in1 = WIRE_NONE;
                n->in2 = WIRE_NONE;
                g_cf.stat_const_fold++;
                continue;
            }
            if (vn_cnt < 48) {
                vn_wire[vn_cnt++] = (uint16_t)i;
            } else {
                memmove(vn_wire, vn_wire + 1, 47 * sizeof(uint16_t));
                vn_wire[47] = (uint16_t)i;
            }
        }
    }
}

static uint16_t s_dsp_uses[MAX_NODES];

static void pass_dsp_fusion(uint32_t start, uint32_t end) {
    for (uint32_t i = start; i < end; i++) s_dsp_uses[i] = 0;
    for (uint32_t i = start; i < end; i++) {
        const Node *n = &g_cf.nodes[i];
        if (n->flags & FLAG_DEAD) continue;
        if (n->in0 != WIRE_NONE && n->in0 >= start && n->in0 < end) s_dsp_uses[n->in0]++;
        if (n->in1 != WIRE_NONE && n->in1 >= start && n->in1 < end) s_dsp_uses[n->in1]++;
        if (n->in2 != WIRE_NONE && n->in2 >= start && n->in2 < end) s_dsp_uses[n->in2]++;
    }

    uint32_t bb_start = start;

    for (uint32_t i = start; i < end; i++) {
        Node *n = &g_cf.nodes[i];
        if (n->flags & FLAG_DEAD) continue;
        if (is_barrier_op(n->op)) { bb_start = i + 1; continue; }

        if (n->op == OP_ADD) {
            /* Algebraic reassociation (3-address ARM64): (a - b) + c -> (a + c) - b
             * (starts a + c as soon as a is ready, hiding b's latency; on 2-addr x86-64,
             * keeping OP_ADD last preserves 1-insn 3-address LEA into the destination reg!) */
            if (g_cf.target_arch == ARCH_ARM64 &&
                i >= bb_start + 2 && n->in0 == i - 2 && n->in1 == i - 1 &&
                g_cf.nodes[i - 2].op == OP_SUB && s_dsp_uses[i - 2] == 1 &&
                g_cf.nodes[i - 1].op == OP_FFLOP_RD && s_dsp_uses[i - 1] == 1 &&
                !(n->flags & FLAG_FLOAT)) {
                uint16_t a = g_cf.nodes[i - 2].in0;
                uint16_t b = g_cf.nodes[i - 2].in1;
                Node rd_c = g_cf.nodes[i - 1];
                g_cf.nodes[i - 2] = rd_c;
                g_cf.nodes[i - 1].op    = OP_ADD;
                g_cf.nodes[i - 1].flags = FLAG_PURE;
                g_cf.nodes[i - 1].in0   = a;
                g_cf.nodes[i - 1].in1   = (uint16_t)(i - 2);
                g_cf.nodes[i - 1].in2   = WIRE_NONE;
                g_cf.nodes[i - 1].imm   = 0;
                n->op  = OP_SUB;
                n->in0 = (uint16_t)(i - 1);
                n->in1 = b;
                continue;
            }
            /* MADD: a*b + c or c + a*b (only when MUL is single-use) */
            if (n->in0 >= bb_start && g_cf.nodes[n->in0].op == OP_MUL && s_dsp_uses[n->in0] == 1) {
                Node *m = &g_cf.nodes[n->in0];
                n->op  = OP_DSP_MADD;
                n->in2 = n->in1;
                n->in0 = m->in0;
                n->in1 = m->in1;
                g_cf.stat_dsp_fusions++;
                continue;
            }
            if (n->in1 >= bb_start && g_cf.nodes[n->in1].op == OP_MUL && s_dsp_uses[n->in1] == 1) {
                Node *m = &g_cf.nodes[n->in1];
                n->op  = OP_DSP_MADD;
                n->in2 = n->in0;
                n->in0 = m->in0;
                n->in1 = m->in1;
                g_cf.stat_dsp_fusions++;
                continue;
            }
            /* Shifted-ADD / LEA: a + (b << k) (only when SHL_IMM is single-use) */
            if (n->in1 >= bb_start && g_cf.nodes[n->in1].op == OP_SHL_IMM && s_dsp_uses[n->in1] == 1) {
                Node *s = &g_cf.nodes[n->in1];
                if (s->aux >= 1 && s->aux <= 3) {
                    n->op  = OP_DSP_ADD_SHL;
                    n->in1 = s->in0;
                    n->aux = s->aux;
                    g_cf.stat_dsp_fusions++;
                    continue;
                }
            }
            if (n->in0 >= bb_start && g_cf.nodes[n->in0].op == OP_SHL_IMM && s_dsp_uses[n->in0] == 1) {
                Node *s = &g_cf.nodes[n->in0];
                if (s->aux >= 1 && s->aux <= 3) {
                    n->op  = OP_DSP_ADD_SHL;
                    n->in0 = n->in1;
                    n->in1 = s->in0;
                    n->aux = s->aux;
                    g_cf.stat_dsp_fusions++;
                    continue;
                }
            }
            /* Shifted-ADD with arithmetic right shift: a + (b >>s k) -> 1-insn ARM64 ADD ..., ASR #k
             * ONLY when OP_ASR_IMM has single use (so DCE actually deletes the ASR instruction
             * instead of replacing a 1-cycle plain ADD with a 2-cycle shifted ADD)! */
            if (g_cf.target_arch == ARCH_ARM64) {
                if (n->in1 >= bb_start && g_cf.nodes[n->in1].op == OP_ASR_IMM && s_dsp_uses[n->in1] == 1) {
                    Node *s = &g_cf.nodes[n->in1];
                    n->op  = OP_DSP_ADD_ASR;
                    n->in1 = s->in0;
                    n->aux = s->aux;
                    g_cf.stat_dsp_fusions++;
                    continue;
                }
                if (n->in0 >= bb_start && g_cf.nodes[n->in0].op == OP_ASR_IMM && s_dsp_uses[n->in0] == 1) {
                    Node *s = &g_cf.nodes[n->in0];
                    n->op  = OP_DSP_ADD_ASR;
                    n->in0 = n->in1;
                    n->in1 = s->in0;
                    n->aux = s->aux;
                    g_cf.stat_dsp_fusions++;
                    continue;
                }
            }
        } else if (n->op == OP_SUB) {
            /* MSUB: c - a*b */
            if (n->in1 >= bb_start && g_cf.nodes[n->in1].op == OP_MUL && s_dsp_uses[n->in1] == 1) {
                Node *m = &g_cf.nodes[n->in1];
                n->op  = OP_DSP_MSUB;
                n->in2 = n->in0;
                n->in0 = m->in0;
                n->in1 = m->in1;
                g_cf.stat_dsp_fusions++;
                continue;
            }
        } else if (n->op == OP_FADD) {
            /* FMADD: a*b + c */
            if (n->in0 >= bb_start && g_cf.nodes[n->in0].op == OP_FMUL && s_dsp_uses[n->in0] == 1) {
                Node *m = &g_cf.nodes[n->in0];
                n->op  = OP_DSP_FMADD;
                n->in2 = n->in1;
                n->in0 = m->in0;
                n->in1 = m->in1;
                g_cf.stat_dsp_fusions++;
                continue;
            }
            if (n->in1 >= bb_start && g_cf.nodes[n->in1].op == OP_FMUL && s_dsp_uses[n->in1] == 1) {
                Node *m = &g_cf.nodes[n->in1];
                n->op  = OP_DSP_FMADD;
                n->in2 = n->in0;
                n->in0 = m->in0;
                n->in1 = m->in1;
                g_cf.stat_dsp_fusions++;
                continue;
            }
        } else if (n->op == OP_FSUB) {
            /* FMSUB: c - a*b */
            if (n->in1 >= bb_start && g_cf.nodes[n->in1].op == OP_FMUL && s_dsp_uses[n->in1] == 1) {
                Node *m = &g_cf.nodes[n->in1];
                n->op  = OP_DSP_FMSUB;
                n->in2 = n->in0;
                n->in0 = m->in0;
                n->in1 = m->in1;
                g_cf.stat_dsp_fusions++;
                continue;
            }
        }
    }
}

static bool is_side_effect_root(uint8_t op) {
    switch (op) {
    case OP_MEM_ST:
    case OP_VSTORE:
    case OP_LABEL:
    case OP_JMP:
    case OP_BRZ:
    case OP_BRNZ:
    case OP_BR_CMP:
    case OP_BR_CMP_IMM:
    case OP_BR_FCMP:
    case OP_ARG:
    case OP_CORE_CALL:
    case OP_CORE_TAIL:
    case OP_EXTERN_CALL:
    case OP_CALL_IND:
    case OP_RET:
    case OP_PEEK8: case OP_PEEK32: case OP_PEEK64:
    case OP_POKE8: case OP_POKE32: case OP_POKE64:
    case OP_INB:   case OP_OUTB:   case OP_OUTW:
    case OP_TIMER_TICKS: case OP_TIMER_FREQ:
    case OP_WFI: case OP_POWEROFF:
        return true;
    default:
        return false;
    }
}

static void pass_dce(uint32_t start, uint32_t end) {
    /* Exact fixed-point DCE including dead Flip-Flop store elimination:
     * OP_FFLOP_WR(slot) is only live if at least one live OP_FFLOP_RD(slot) exists! */
    uint8_t flop_live[MAX_LOCALS];
    memset(flop_live, 0, sizeof(flop_live));

    for (uint32_t i = start; i < end; i++) {
        g_cf.nodes[i].flags &= (uint8_t)~(FLAG_LIVE | FLAG_DEAD);
        if (is_side_effect_root(g_cf.nodes[i].op)) {
            g_cf.nodes[i].flags |= FLAG_LIVE;
        }
    }

    bool changed = true;
    while (changed) {
        changed = false;
        for (int64_t i = (int64_t)end - 1; i >= (int64_t)start; i--) {
            Node *n = &g_cf.nodes[i];
            if (!(n->flags & FLAG_LIVE)) continue;
            if (n->op == OP_FFLOP_RD && n->imm >= 0 && n->imm < MAX_LOCALS && !flop_live[n->imm]) {
                flop_live[n->imm] = 1;
                changed = true;
            }
            if (n->in0 != WIRE_NONE && !(g_cf.nodes[n->in0].flags & FLAG_LIVE)) {
                g_cf.nodes[n->in0].flags |= FLAG_LIVE;
                changed = true;
            }
            if (n->in1 != WIRE_NONE && !(g_cf.nodes[n->in1].flags & FLAG_LIVE)) {
                g_cf.nodes[n->in1].flags |= FLAG_LIVE;
                changed = true;
            }
            if (n->in2 != WIRE_NONE && !(g_cf.nodes[n->in2].flags & FLAG_LIVE)) {
                g_cf.nodes[n->in2].flags |= FLAG_LIVE;
                changed = true;
            }
        }
        for (uint32_t i = start; i < end; i++) {
            Node *n = &g_cf.nodes[i];
            if (n->op == OP_FFLOP_WR && !(n->flags & FLAG_LIVE) &&
                n->imm >= 0 && n->imm < MAX_LOCALS && flop_live[n->imm]) {
                n->flags |= FLAG_LIVE;
                changed = true;
            }
        }
    }

    for (uint32_t i = start; i < end; i++) {
        Node *n = &g_cf.nodes[i];
        if (!(n->flags & FLAG_LIVE)) {
            n->flags |= FLAG_DEAD;
            g_cf.stat_dead_pruned++;
        } else {
            g_cf.stat_nodes_live++;
        }
    }
}

/* ============================================================================
 * Small-Leaf IP Core Inlining (Netlist-to-Netlist Circuit Instantiation)
 * Inlines small pure-leaf functions (mandel_iter, clamp01, collatz_steps, ...)
 * directly into caller netlists so BOTH ARM64, x86-64, and Verilog benefit!
 * ============================================================================ */
#define INLINE_MAX_LEAF_NODES    160
#define INLINE_MAX_SINGLE_LEAF   260
#define INLINE_MAX_NONLEAF_NODES 48
#define INLINE_BUF_CAP           16384

static Node     s_inl_buf[INLINE_BUF_CAP];
static uint16_t s_caller_map[MAX_NODES];
static uint16_t s_cal_map[MAX_NODES];
static int32_t  s_lbl_remap[MAX_LABELS];

/* Call-site counts per core.  These used to be recomputed by scanning every
 * node of every core on each query, and core_is_inlinable() asks once per
 * OP_CORE_CALL in the caller -- so Round 2 was O(call-sites x whole-program)
 * and dominated compile time on multi-function translation units.  One pass
 * per rebuild, invalidated only when inlining actually rewrites the netlist,
 * which is exactly when the answer can change. */
static uint32_t s_callsite_cnt[MAX_CORES];
static bool     s_callsite_ready;

static void invalidate_callsite_counts(void) { s_callsite_ready = false; }

static void rebuild_callsite_counts(void) {
    memset(s_callsite_cnt, 0, sizeof(s_callsite_cnt));
    for (uint32_t c = 0; c < g_cf.core_count; c++) {
        const IPCore *cr = &g_cf.cores[c];
        if (!cr->is_defined) continue;
        for (uint32_t i = cr->start_node; i < cr->end_node; i++) {
            const Node *n = &g_cf.nodes[i];
            if (!(n->flags & FLAG_DEAD) &&
                (n->op == OP_CORE_CALL || n->op == OP_CORE_TAIL) &&
                (uint32_t)n->imm < MAX_CORES) {
                s_callsite_cnt[n->imm]++;
            }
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

static bool core_is_inlinable(uint32_t cid, uint32_t caller_id) {
    if (cid == caller_id) return false;
    const IPCore *cal = &g_cf.cores[cid];
    if (!cal->is_defined || cal->local_mem_bytes > 0 || cf_preemptible_function(cal)) return false;
    if (strcmp(cal->name, "__cf_init_globals") == 0 || strcmp(cal->name, "main") == 0) return false;
    uint32_t live = 0;
    bool has_call = false;
    for (uint32_t i = cal->start_node; i < cal->end_node; i++) {
        const Node *n = &g_cf.nodes[i];
        if (n->flags & FLAG_DEAD) continue;
        if (n->op == OP_STACK_ADDR || n->op == OP_VA_BASE || n->op == OP_CORE_TAIL) return false;
        if (n->op == OP_CORE_CALL) {
            if ((uint32_t)n->imm == cid || (uint32_t)n->imm == caller_id) return false;
            has_call = true;
        } else if (n->op == OP_EXTERN_CALL || n->op == OP_CALL_IND) {
            has_call = true;
        }
        live++;
    }
    if (live == 0) return false;
    /* Never inline multi-loop / nested-loop callees into a looping/calling caller (destroys regalloc!) */
    uint32_t cal_loops = count_core_loops(cal);
    if (cal_loops >= 2) return false;
    if (!has_call) {
        if (live <= INLINE_MAX_LEAF_NODES) return true;
        if (live <= INLINE_MAX_SINGLE_LEAF && count_core_callsites(cid) <= 3) return true;
        return false;
    }
    /* Small non-leaf helper (1-level non-recursive, loop-free, <= 4 call sites) */
    if ((g_cf.cli_flags & CLI_VERILOG) || cal_loops > 0) return false;
    return live <= INLINE_MAX_NONLEAF_NODES && count_core_callsites(cid) <= 4;
}

static bool inline_into_core(uint32_t caller_id) {
    IPCore *caller = &g_cf.cores[caller_id];
    uint32_t start = caller->start_node;
    uint32_t end   = caller->end_node;

    /* Quick scan: does caller have any inlinable OP_CORE_CALL? */
    bool any_cand = false;
    for (uint32_t i = start; i < end; i++) {
        const Node *n = &g_cf.nodes[i];
        if (!(n->flags & FLAG_DEAD) && n->op == OP_CORE_CALL &&
            core_is_inlinable((uint32_t)n->imm, caller_id)) {
            any_cand = true;
            break;
        }
    }
    if (!any_cand) return false;

    uint32_t out_cnt = 0;
    bool did_inline  = false;
    uint32_t pending_args[16];
    uint32_t n_pending = 0;

    for (uint32_t i = start; i < end; i++) {
        Node n = g_cf.nodes[i];
        if (n.flags & FLAG_DEAD) {
            s_caller_map[i] = WIRE_NONE;
            continue;
        }
        if (n.op == OP_ARG) {
            if (n_pending < 16) pending_args[n_pending++] = i;
            s_caller_map[i] = WIRE_NONE;
            continue;
        }

        if (n.op == OP_CORE_CALL && core_is_inlinable((uint32_t)n.imm, caller_id)) {
            IPCore *cal = &g_cf.cores[n.imm];
            bool has_ret = !(cal->ret_type.base == TY_VOID && cal->ret_type.ptr_depth == 0);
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
            int reuse_caller_slot[16];
            int reuse_const_node[16];
            uint32_t new_int_slots = 0, new_slots_total = 0;
            uint8_t pi = 0, pf = 0;
            for (uint8_t p = 0; p < cal->num_params; p++) {
                reuse_caller_slot[p] = -1;
                reuse_const_node[p]  = -1;
                bool pfp = (cal->flop_is_fp[p] != 0);
                uint8_t want_ridx = pfp ? pf++ : pi++;
                if (cal_used[p] && !cal_written[p]) {
                    for (uint32_t a = 0; a < n_pending; a++) {
                        const Node *an = &g_cf.nodes[pending_args[a]];
                        bool afp = (an->flags & FLAG_FLOAT) != 0;
                        if (afp == pfp && (an->aux & 0x0F) == want_ridx) {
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
                if (!cal->flop_is_fp[s]) new_int_slots++;
            }
            if (has_ret) new_slots_total++;

            /* Count caller live int flops accurately for ARM64 register budget */
            uint8_t caller_live_int[MAX_LOCALS];
            memset(caller_live_int, 0, sizeof(caller_live_int));
            uint32_t caller_int_cnt = 0;
            for (uint32_t ci = start; ci < end; ci++) {
                const Node *cn = &g_cf.nodes[ci];
                if (!(cn->flags & FLAG_DEAD) && (cn->op == OP_FFLOP_RD || cn->op == OP_FFLOP_WR) &&
                    !caller->flop_is_fp[cn->imm] && !caller_live_int[cn->imm]) {
                    caller_live_int[cn->imm] = 1;
                    caller_int_cnt++;
                }
            }
            /* Gate looping callees against register-pressure thrashing in already-saturated callers */
            uint32_t cal_loops = count_core_loops(cal);
            bool reg_ok = true;
            if (cal_loops > 0) {
                uint32_t limit = (g_cf.target_arch == ARCH_RV64) ? 11u :
                                 (g_cf.target_arch == ARCH_ARM64) ? 10u : 7u;
                if (caller_int_cnt + new_int_slots > limit) reg_ok = false;
            } else if ((g_cf.target_arch == ARCH_ARM64 || g_cf.target_arch == ARCH_RV64) &&
                       cal_span > 96 && new_int_slots > 4 &&
                       caller_int_cnt + new_int_slots > 12) {
                reg_ok = false;
            }

            if (reg_ok && caller->num_locals + new_slots_total <= MAX_LOCALS &&
                out_cnt + cal_span + 32 < INLINE_BUF_CAP &&
                g_cf.node_count + out_cnt + cal_span + 64 < MAX_NODES) {
                did_inline = true;
                /* The netlist is about to change, so cached call-site counts
                 * are no longer trustworthy; the next query rebuilds them. */
                invalidate_callsite_counts();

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
                    uint16_t ns = caller->num_locals++;
                    caller->flop_is_fp[ns]     = cal->flop_is_fp[s];
                    caller->flop_is_f32[ns]    = cal->flop_is_f32[s];
                    caller->flop_is_vec[ns]    = cal->flop_is_vec[s];
                    cf_flop_count(caller, cal->flop_is_fp[s]);
                    slot_map[s] = ns;
                }
                int ret_slot = -1;
                if (has_ret) {
                    uint16_t rs = caller->num_locals++;
                    bool rfp = ty_is_float(cal->ret_type);
                    caller->flop_is_fp[rs]     = rfp ? 1 : 0;
                    caller->flop_is_f32[rs]    = ty_is_f32(cal->ret_type) ? 1 : 0;
                    cf_flop_count(caller, rfp);
                    ret_slot = (int)rs;
                }

                /* 2. Bind non-reused arguments -> callee parameter Flip-Flops */
                uint8_t int_idx = 0, fp_idx = 0;
                for (uint8_t p = 0; p < cal->num_params; p++) {
                    bool pfp = (cal->flop_is_fp[p] != 0);
                    uint8_t want_ridx = pfp ? fp_idx++ : int_idx++;
                    if (!cal_used[p] || reuse_caller_slot[p] >= 0 || reuse_const_node[p] >= 0) continue;
                    uint16_t arg_wire = WIRE_NONE;
                    for (uint32_t a = 0; a < n_pending; a++) {
                        const Node *an = &g_cf.nodes[pending_args[a]];
                        bool afp = (an->flags & FLAG_FLOAT) != 0;
                        if (afp == pfp && (an->aux & 0x0F) == want_ridx) {
                            arg_wire = s_caller_map[an->in0];
                            break;
                        }
                    }
                    if (arg_wire != WIRE_NONE) {
                        Node wr;
                        memset(&wr, 0, sizeof(wr));
                        wr.op    = OP_FFLOP_WR;
                        wr.flags = pfp ? (FLAG_FLOAT | (cal->flop_is_f32[p] ? FLAG_F32 : 0)) : 0;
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
                uint32_t end_lbl = g_cf.label_count++;
                for (uint32_t j = cal->start_node; j < cal->end_node; j++) {
                    const Node *cn = &g_cf.nodes[j];
                    if (!(cn->flags & FLAG_DEAD) && cn->op == OP_LABEL) {
                        if (g_cf.label_count >= MAX_LABELS) cf_die(0, "label overflow during inlining");
                        s_lbl_remap[cn->imm] = (int32_t)(g_cf.label_count++);
                    }
                }

                /* 4. Clone callee nodes with remapped wires, slots, labels & OP_RET */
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
                    } else if (cn.op == OP_RET) {
                        if (ret_slot >= 0 && cn.in0 != WIRE_NONE) {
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

                /* 5. Emit end_lbl and read return value wire */
                Node el;
                memset(&el, 0, sizeof(el));
                el.op  = OP_LABEL;
                el.reg = REG_NONE;
                el.in0 = el.in1 = el.in2 = WIRE_NONE;
                el.imm = (int32_t)end_lbl;
                s_inl_buf[out_cnt++] = el;

                if (ret_slot >= 0) {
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
    return true;
}

static bool is_opt_branch(uint8_t op) {
    return op == OP_JMP || op == OP_BRZ || op == OP_BRNZ ||
           op == OP_BR_CMP || op == OP_BR_CMP_IMM || op == OP_BR_FCMP;
}

/* ============================================================================
 * Pass 4a: General Netlist Branchless If-Conversion (Diamond -> OP_MUX)
 * Converts short straight-line if/else diamonds (including symmetric conditional
 * array stores like `if (a[i] <= a[j]) tmp[k++] = a[i++]; else tmp[k++] = a[j++];`)
 * into branchless OP_MUX / conditional-increment instructions, eliminating
 * unpredictable branch mispredictions and redundant loads!
 * ============================================================================ */
static uint32_t s_opt_loop_end[MAX_NODES];
static uint8_t  s_opt_skip_node[MAX_NODES];
static uint16_t s_ifc_subst[MAX_NODES];
static uint16_t s_ifc_arm_map[MAX_NODES];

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
    /* RV64IMAFD has no csel: a branchless select costs 5 instructions
     * (mask build + xor/and/xor) and forces both arms to be evaluated, whereas
     * a real branch costs 2-3 and executes only one arm. GCC and Clang also
     * branch here on RISC-V, so keep control flow intact for that target. */
    if (g_cf.target_arch == ARCH_RV64) return false;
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

    for (uint32_t i = start; i < end; i++) {
        Node n = g_cf.nodes[i];
        if (n.flags & FLAG_DEAD) { s_caller_map[i] = WIRE_NONE; continue; }

        /* Try early-return or diamond if-conversion at conditional branch `i` */
        if ((n.op == OP_BR_CMP || n.op == OP_BR_CMP_IMM || n.op == OP_BR_FCMP ||
             n.op == OP_BRZ || n.op == OP_BRNZ) &&
            out_cnt + 96 < INLINE_BUF_CAP) {
            uint32_t else_lbl = (uint32_t)n.imm;
            uint32_t else_pos = s_opt_lbl_pos[else_lbl];
            if (else_pos > i + 1 && else_pos < end && s_opt_lbl_uses[else_lbl] == 1) {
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
                        if (++cnt0 > 12) { ok_ret = false; break; }
                        uint8_t kop = kn->op;
                        if (kop == OP_LABEL || is_opt_branch(kop) || kop == OP_FFLOP_WR ||
                            kop == OP_MEM_LD || kop == OP_MEM_ST || kop == OP_RET || kop == OP_ARG ||
                            kop == OP_CORE_CALL || kop == OP_CORE_TAIL || kop == OP_EXTERN_CALL || kop == OP_CALL_IND ||
                            kop == OP_SDIV || kop == OP_SMOD || kop == OP_UDIV || kop == OP_UMOD || kop == OP_FDIV ||
                            kop == OP_POKE8 || kop == OP_POKE32 || kop == OP_POKE64 ||
                            kop == OP_OUTB || kop == OP_OUTW || kop == OP_WFI || kop == OP_POWEROFF) {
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
                            kop == OP_OUTB || kop == OP_OUTW || kop == OP_WFI || kop == OP_POWEROFF) {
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
                /* Case B: Straight-line if/else diamond */
                if (jmp_pos > (int32_t)i && g_cf.nodes[jmp_pos].op == OP_JMP) {
                    uint32_t join_lbl = (uint32_t)g_cf.nodes[jmp_pos].imm;
                    uint32_t join_pos = s_opt_lbl_pos[join_lbl];
                    if (join_pos > else_pos && join_pos < end) {
                        /* Validate both arms: straight-line, pure + pre-loaded MEM_LD + matching MEM_ST */
                        bool ok = true;
                        uint32_t arm_s[2] = { i + 1, else_pos + 1 };
                        uint32_t arm_e[2] = { (uint32_t)jmp_pos, join_pos };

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
                                if (arm_cnt[a] > 24) { ok = false; break; }
                                uint8_t kop = kn->op;
                                if (kop == OP_LABEL || is_opt_branch(kop) ||
                                    kop == OP_CORE_CALL || kop == OP_CORE_TAIL ||
                                    kop == OP_EXTERN_CALL || kop == OP_CALL_IND || kop == OP_RET || kop == OP_ARG ||
                                    kop == OP_SDIV || kop == OP_SMOD || kop == OP_UDIV ||
                                    kop == OP_UMOD || kop == OP_FDIV ||
                                    kop == OP_POKE8 || kop == OP_POKE32 || kop == OP_POKE64 ||
                                    kop == OP_OUTB || kop == OP_OUTW || kop == OP_WFI || kop == OP_POWEROFF) {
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
                                    if (hit < 0) { ok = false; break; }
                                    s_ifc_subst[k] = pl_wire[hit];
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

                        if (ok && arm_nst[0] == arm_nst[1] && (arm_cnt[0] + arm_cnt[1]) <= 32) {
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
                        if (ok && n_wr_slots > 4 && arm_nst[0] == 0) ok = false;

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
                                if (core->flop_is_fp[sl]) {
                                    fl |= FLAG_FLOAT | (core->flop_is_f32[sl] ? FLAG_F32 : 0);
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
                                           arm_is_add[0][sl] && arm_add_c[0][sl] == 1 && !core->flop_is_fp[sl]) {
                                    uint16_t rd = inl_emit(&out_cnt, OP_FFLOP_RD, FLAG_PURE, 0,
                                                           WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)sl);
                                    res_w = inl_emit(&out_cnt, OP_ADD, FLAG_PURE, 0, rd, cond_w, WIRE_NONE, 0);
                                } else if (!arm_wr[0][sl] && arm_wr[1][sl] &&
                                           arm_is_add[1][sl] && arm_add_c[1][sl] == 1 && !core->flop_is_fp[sl]) {
                                    /* Symmetric ELSE increment: sl += (cond ^ 1) AFTER MEM_ST -> 0 spills! */
                                    uint16_t rd = inl_emit(&out_cnt, OP_FFLOP_RD, FLAG_PURE, 0,
                                                           WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)sl);
                                    uint16_t one = inl_emit(&out_cnt, OP_CONST, FLAG_PURE | FLAG_NONNEG, 0,
                                                            WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)opt_add_const(1));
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

                if (shape_ok && sm >= 0 && !core->flop_is_fp[sm]) {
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
                        if (is_opt_branch(kop) || kop == OP_MEM_LD || kop == OP_MEM_ST ||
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
                            } else if (kn->imm != sm && !saw_c_wr && !core->flop_is_fp[kn->imm]) {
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
                                               WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)opt_add_const(0));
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

static DivMagic64 compute_sdiv_magic64(int64_t d) {
    uint64_t ad  = (uint64_t)d;
    uint64_t t   = 0x8000000000000000ULL;
    uint64_t anc = t - 1ULL - (t % ad);
    int      p   = 63;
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
    res.M     = (int64_t)(q2 + 1ULL);
    res.shift = p - 64;
    res.add_n = (res.M < 0);
    return res;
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
        if ((n.op == OP_SDIV || n.op == OP_SMOD) &&
            is_int_const(n.in1, &d) && d >= 3 && is_pow2(d) < 0) {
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
                DivMagic64 mg = compute_sdiv_magic64(d);
                uint16_t w_m = inl_emit(&out_cnt, OP_CONST, FLAG_PURE, 0,
                                        WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)opt_add_const(mg.M));
                uint16_t w_q = inl_emit(&out_cnt, OP_SMULH, FLAG_PURE, 0,
                                        mx, w_m, WIRE_NONE, 0);
                if (mg.add_n) {
                    w_q = inl_emit(&out_cnt, OP_ADD, FLAG_PURE, 0, w_q, mx, WIRE_NONE, 0);
                }
                if (mg.shift > 0) {
                    w_q = inl_emit(&out_cnt, OP_ASR_IMM, FLAG_PURE, (uint8_t)mg.shift,
                                   w_q, WIRE_NONE, WIRE_NONE, 0);
                }
                uint16_t w_s = inl_emit(&out_cnt, OP_LSR_IMM, FLAG_PURE | FLAG_NONNEG, 63,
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
                                         WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)opt_add_const(d));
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
    uint8_t  kind;     /* 1 = BASE+INV<<sc, 2 = PURE EXPR, 3 = RO LOAD */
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
} LicmHoist;

static int8_t   s_licm_node_h[MAX_NODES];   /* hoist index for rewritten node, or -1 */
static uint16_t s_licm_var_idx[MAX_NODES];  /* variant index wire for kind==1 */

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
    if (n->op == OP_GLOB_ADDR || n->op == OP_STACK_ADDR || n->op == OP_VA_BASE || n->op == OP_CONST) {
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
    } else {
        if (is_fp) return (!lp->has_call && lp->live_fp < 7);
        return lp->live_int < (lp->has_call ? 4 : 6);
    }
}

static bool pass_licm(IPCore *core) {
    if (g_cf.cli_flags & CLI_VERILOG) return false;
    uint32_t start = core->start_node;
    uint32_t end   = core->end_node;
    if (end <= start) return false;

    for (uint32_t i = start; i < end; i++) {
        s_licm_node_h[i]  = -1;
        s_licm_var_idx[i] = WIRE_NONE;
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

    /* Compute per-slot first/last access & first write */
    uint32_t s_first[MAX_LOCALS], s_last[MAX_LOCALS], first_wr[MAX_LOCALS];
    uint8_t  s_seen[MAX_LOCALS];
    memset(s_seen, 0, sizeof(s_seen));
    for (uint16_t s = 0; s < core->num_locals; s++) first_wr[s] = UINT32_MAX;
    for (uint8_t p = 0; p < core->num_params; p++) {
        s_seen[p] = 1; s_first[p] = start; s_last[p] = start; first_wr[p] = start;
    }
    for (uint32_t i = start; i < end; i++) {
        const Node *n = &g_cf.nodes[i];
        if (n->flags & FLAG_DEAD) continue;
        if (n->op == OP_FFLOP_RD || n->op == OP_FFLOP_WR) {
            int s = n->imm;
            if (!s_seen[s]) { s_seen[s] = 1; s_first[s] = i; s_last[s] = i; }
            else { if (i < s_first[s]) s_first[s] = i; if (i > s_last[s]) s_last[s] = i; }
            if (n->op == OP_FFLOP_WR && i < first_wr[s]) first_wr[s] = i;
        }
    }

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

        /* Ensure no branch outside [t..i] jumps into [t..i] */
        bool single_entry = true;
        for (uint32_t b = start; b < end && single_entry; b++) {
            if (b >= t && b <= i) continue;
            const Node *bn = &g_cf.nodes[b];
            if ((bn->flags & FLAG_DEAD) || !is_opt_branch(bn->op)) continue;
            uint32_t bt = s_opt_lbl_pos[bn->imm];
            if (bt >= t && bt <= i) single_entry = false;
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
            if (kn->op == OP_CORE_CALL || kn->op == OP_EXTERN_CALL || kn->op == OP_CALL_IND) {
                lp->has_call = true;
                lp->has_mem_st = true;
            }
            if (kn->op == OP_MEM_ST || kn->op == OP_VSTORE || kn->op == OP_POKE8 || kn->op == OP_POKE32 || kn->op == OP_POKE64) {
                lp->has_mem_st = true;
            }
        }
        for (uint16_t s = 0; s < core->num_locals; s++) {
            if (!s_seen[s]) continue;
            if (s_first[s] <= i && s_last[s] >= t) {
                if (core->flop_is_fp[s]) lp->live_fp++;
                else                     lp->live_int++;
            }
        }
    }
    if (n_loops == 0) return false;

    /* Plan hoists */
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
                        /* Check if inv_sl is ONLY used in base+inv MEM_LD/ST inside target_L (0 net reg cost!)
                         *
                         * This is a triple nest over the loop body -- O(loop^3)
                         * when the slot is read often and each read feeds an ADD
                         * that many later nodes consume -- and it runs for every
                         * candidate hoist.  The budget bounds it: once spent we
                         * simply stop proving "zero register cost" and fall back
                         * to licm_budget_ok(), which is conservative.  Losing a
                         * possible hoist costs performance; running unbounded
                         * costs compile time on exactly the large loops that
                         * matter. */
                        bool zero_reg_cost = true;
                        uint32_t zrc_budget = 250000;
                        for (uint32_t u = loops[target_L].hdr; u <= loops[target_L].back && zero_reg_cost; u++) {
                            const Node *un = &g_cf.nodes[u];
                            if ((un->flags & FLAG_DEAD) || un->op != OP_FFLOP_RD || un->imm != iimm) continue;
                            /* Every user of this FFLOP_RD(inv_sl) must be an ADD feeding MEM_LD/ST(base, ADD) */
                            for (uint32_t v = u + 1; v <= loops[target_L].back && zero_reg_cost; v++) {
                                if (zrc_budget == 0) { zero_reg_cost = false; break; }
                                zrc_budget--;
                                const Node *vn = &g_cf.nodes[v];
                                if (vn->flags & FLAG_DEAD) continue;
                                if (vn->in0 == u || vn->in1 == u || vn->in2 == u) {
                                    if (vn->op != OP_ADD) { zero_reg_cost = false; break; }
                                    bool only_mem = false;
                                    for (uint32_t m = v + 1; m <= loops[target_L].back; m++) {
                                        if (zrc_budget == 0) { zero_reg_cost = false; break; }
                                        zrc_budget--;
                                        const Node *mn = &g_cf.nodes[m];
                                        if (mn->flags & FLAG_DEAD) continue;
                                        if (mn->in0 == v || mn->in2 == v) { zero_reg_cost = false; break; }
                                        if (mn->in1 == v) {
                                            if (mn->op == OP_MEM_LD || mn->op == OP_MEM_ST) only_mem = true;
                                            else { zero_reg_cost = false; break; }
                                        }
                                    }
                                    if (!only_mem) zero_reg_cost = false;
                                }
                            }
                        }
                        if (zrc_budget == 0) zero_reg_cost = false;
                        if (hit < 0 && n_hoists < 16 && core->num_locals < MAX_LOCALS &&
                            (zero_reg_cost || licm_budget_ok(&loops[target_L], false))) {
                            hit = n_hoists++;
                            LicmHoist *hs = &hoists[hit];
                            memset(hs, 0, sizeof(*hs));
                            hs->kind     = 1;
                            hs->aux      = sc;
                            hs->pre_hdr  = loops[target_L].hdr;
                            hs->loop_idx = target_L;
                            hs->l0_op    = bop; hs->l0_fl = bfl; hs->l0_imm = bimm;
                            hs->l1_op    = iop; hs->l1_fl = ifl; hs->l1_imm = iimm;
                            uint16_t sl  = core->num_locals++;
                            core->flop_is_fp[sl] = 0; core->flop_is_f32[sl] = 0;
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
                    uint16_t sl  = core->num_locals++;
                    core->flop_is_fp[sl]  = is_fp ? 1 : 0;
                    core->flop_is_f32[sl] = (n->flags & FLAG_F32) ? 1 : 0;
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
                    uint16_t sl  = core->num_locals++;
                    core->flop_is_fp[sl]  = is_fp ? 1 : 0;
                    core->flop_is_f32[sl] = (n->flags & FLAG_F32) ? 1 : 0;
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
    uint32_t est = (end - start) + (uint32_t)n_hoists * 6 + 32;
    if (est >= INLINE_BUF_CAP || g_cf.node_count + est >= MAX_NODES) return false;

    uint32_t out_cnt = 0;
    for (uint32_t i = start; i < end; i++) {
        /* Emit preheader computations right before L_hdr */
        for (int h = 0; h < n_hoists; h++) {
            if (hoists[h].pre_hdr == i) {
                const LicmHoist *hs = &hoists[h];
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
            if (hs->kind == 1) {
                uint16_t wptr = inl_emit(&out_cnt, OP_FFLOP_RD, FLAG_PURE, 0,
                                         WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)hs->h_slot);
                n.in0 = wptr;
                n.in1 = s_caller_map[s_licm_var_idx[i]];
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

/* ============================================================================
 * Pass 4c: Global Data-Arena Addressing & Loop-Invariant OP_GLOB_ADDR Hoisting
 *   - x86-64: Hoists ONE data_arena base register per core and folds every
 *             global array/scalar offset directly into `[base + idx*sc + disp32]`,
 *             eliminating ALL 10-byte `movabs` & register spills in global loops!
 *   - ARM64:  Hoists the hottest loop-invariant OP_GLOB_ADDR(off) bases into
 *             spare callee-saved Flip-Flop registers, eliminating repeated
 *             3-instruction `movz+movk+movk` materializations inside loops!
 * ============================================================================ */
static uint8_t  s_glob_elig[MAX_NODES];
static uint8_t  s_glob_ldepth[MAX_NODES];

static void pass_hoist_global_addrs(IPCore *core) {
    if (g_cf.cli_flags & CLI_VERILOG) return;
    uint32_t start = core->start_node;
    uint32_t end   = core->end_node;
    if (end <= start) return;

    /* Compute label positions & loop depth for each node */
    for (uint32_t i = start; i < end; i++) {
        s_glob_ldepth[i] = 0;
        const Node *n = &g_cf.nodes[i];
        if (!(n->flags & FLAG_DEAD) && n->op == OP_LABEL) {
            s_opt_lbl_pos[n->imm] = i;
        }
    }
    for (uint32_t i = start; i < end; i++) {
        const Node *n = &g_cf.nodes[i];
        if ((n->flags & FLAG_DEAD) || !is_opt_branch(n->op)) continue;
        uint32_t target = s_opt_lbl_pos[n->imm];
        if (target >= start && target < i) {
            for (uint32_t k = target; k <= i; k++) {
                if (s_glob_ldepth[k] < 6) s_glob_ldepth[k]++;
            }
        }
    }

    if (g_cf.target_arch == ARCH_X64) {
        /* x86-64: Check which OP_GLOB_ADDR nodes are used EXCLUSIVELY as in0 of MEM_LD/MEM_ST */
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

        uint16_t arena_slot = core->num_locals++;
        core->flop_is_fp[arena_slot]     = 0;
        core->flop_is_f32[arena_slot]    = 0;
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

    /* ARM64: Collect distinct loop-invariant OP_GLOB_ADDR(off) weighted by loop depth */
    int32_t  g_off[32];
    uint32_t g_wt[32];
    uint8_t  g_maxd[32];
    uint32_t g_first[32], g_last[32];
    int      n_globs = 0;
    for (uint32_t i = start; i < end; i++) {
        const Node *n = &g_cf.nodes[i];
        if ((n->flags & FLAG_DEAD) || n->op != OP_GLOB_ADDR || s_glob_ldepth[i] == 0) continue;
        int32_t off = n->imm;
        uint32_t d = s_glob_ldepth[i] > 5 ? 5 : s_glob_ldepth[i];
        uint32_t w = 1u << (d * 3);
        int found = -1;
        for (int g = 0; g < n_globs; g++) {
            if (g_off[g] == off) { found = g; break; }
        }
        if (found >= 0) {
            g_wt[found] += w;
            if (s_glob_ldepth[i] > g_maxd[found]) g_maxd[found] = s_glob_ldepth[i];
            if (i < g_first[found]) g_first[found] = i;
            if (i > g_last[found])  g_last[found]  = i;
        } else if (n_globs < 32) {
            g_off[n_globs]   = off;
            g_wt[n_globs]    = w;
            g_maxd[n_globs]  = s_glob_ldepth[i];
            g_first[n_globs] = i;
            g_last[n_globs]  = i;
            n_globs++;
        }
    }
    if (n_globs == 0) return;

    /* Also extend [g_first, g_last] to cover any non-loop uses of the same offset */
    for (uint32_t i = start; i < end; i++) {
        const Node *n = &g_cf.nodes[i];
        if ((n->flags & FLAG_DEAD) || n->op != OP_GLOB_ADDR) continue;
        for (int g = 0; g < n_globs; g++) {
            if (g_off[g] == n->imm) {
                if (i < g_first[g]) g_first[g] = i;
                if (i > g_last[g])  g_last[g]  = i;
                break;
            }
        }
    }

    /* Estimate peak simultaneous int Flip-Flops in any loop to avoid evicting hot loop locals */
    uint32_t s_first[MAX_LOCALS], s_last[MAX_LOCALS];
    uint8_t  s_seen[MAX_LOCALS];
    memset(s_seen, 0, sizeof(s_seen));
    for (uint8_t p = 0; p < core->num_params; p++) {
        if (!core->flop_is_fp[p]) { s_seen[p] = 1; s_first[p] = start; s_last[p] = start; }
    }
    for (uint32_t i = start; i < end; i++) {
        const Node *n = &g_cf.nodes[i];
        if ((n->flags & FLAG_DEAD) || (n->op != OP_FFLOP_RD && n->op != OP_FFLOP_WR)) continue;
        int s = n->imm;
        if (core->flop_is_fp[s]) continue;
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

    int budget = (peak < 10) ? (10 - peak) : 0;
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
        uint16_t sl = core->num_locals++;
        core->flop_is_fp[sl]     = 0;
        core->flop_is_f32[sl]    = 0;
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
    for (uint32_t i = start; i < end; i++) {
        s_opt_loop_end[i]  = 0;
        s_opt_skip_node[i] = 0;
    }
    for (uint32_t i = start; i < end; i++) {
        const Node *n = &g_cf.nodes[i];
        if (n->flags & FLAG_DEAD) continue;
        if (is_opt_branch(n->op)) {
            s_opt_lbl_uses[n->imm]++;
            uint32_t target = s_opt_lbl_pos[n->imm];
            if (target >= start && target < i) {
                for (uint32_t k = target; k <= i; k++) {
                    if (s_opt_loop_end[k] == 0 || i < s_opt_loop_end[k]) {
                        s_opt_loop_end[k] = i;
                    }
                }
            }
        }
    }

    /* Identify self-contained short exit blocks guarded by a conditional branch inside a loop */
    uint32_t c_br[32], c_bstart[32], c_bend[32], c_lbl[32];
    int n_cands = 0;
    uint32_t total_cold_nodes = 0;

    for (uint32_t i = start; i < end && n_cands < 32; i++) {
        if (s_opt_loop_end[i] == 0) continue;
        const Node *n = &g_cf.nodes[i];
        if (n->flags & FLAG_DEAD) continue;
        if (n->op != OP_BRZ && n->op != OP_BRNZ &&
            n->op != OP_BR_CMP && n->op != OP_BR_CMP_IMM) continue;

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
        if (!ok || live_cnt == 0 || live_cnt > 8 || blk_last < 0) continue;

        const Node *ln = &g_cf.nodes[blk_last];
        bool exits_loop = (ln->op == OP_RET) ||
                          (ln->op == OP_JMP && s_opt_lbl_pos[ln->imm] > s_opt_loop_end[i]);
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
        if (g_cf.label_count >= MAX_LABELS) break;

        uint32_t cold_lbl = g_cf.label_count++;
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

    if (n_sites == 0 || n_base == 0 || g_cf.label_count + 1 >= MAX_LABELS) return false;
    if (g_cf.node_count + (end - start) + 32 >= MAX_NODES) return false;

    uint16_t acc_slot = core->num_locals++;
    core->flop_is_fp[acc_slot]     = 0;
    core->flop_is_f32[acc_slot]    = 0;
    cf_flop_count(core, 0);
    uint32_t loop_lbl = g_cf.label_count++;

    uint32_t out_cnt = 0;
    uint16_t w_id = inl_emit(&out_cnt, OP_CONST, FLAG_PURE | FLAG_NONNEG, 0,
                             WIRE_NONE, WIRE_NONE, WIRE_NONE,
                             (int32_t)opt_add_const(acc_op == OP_MUL ? 1 : 0));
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
                    uint8_t ridx = an->aux & 0x0F;
                    /* Find param slot corresponding to integer/fp ridx */
                    uint8_t pi = 0, pf = 0;
                    bool afp = (an->flags & FLAG_FLOAT) != 0;
                    for (uint8_t p = 0; p < core->num_params; p++) {
                        bool pfp = (core->flop_is_fp[p] != 0);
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
                    uint8_t fl = core->flop_is_fp[p]
                                 ? (FLAG_FLOAT | (core->flop_is_f32[p] ? FLAG_F32 : 0)) : 0;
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
    g_cf.stat_tail_calls++;
    return true;
}

void cf_opt_netlist(void) {
    g_cf.stat_const_fold  = 0;
    g_cf.stat_dsp_fusions = 0;
    g_cf.stat_dead_pruned = 0;
    g_cf.stat_nodes_live  = 0;

    cf_opt_validate_parallel();
    cf_opt_validate_unrolled();

    /* Round 1: Optimize every core so leaf sizes & dead writes are accurate before inlining */
    for (uint32_t c = 0; c < g_cf.core_count; c++) {
        IPCore *core = &g_cf.cores[c];
        if (!core->is_defined) continue;
        pass_const_and_sr(core->start_node, core->end_node);
        if (pass_tail_accum_loop(c)) {
            pass_const_and_sr(core->start_node, core->end_node);
        }
        for (int it = 0; it < 4 && pass_if_convert(core); it++) {
            pass_const_and_sr(core->start_node, core->end_node);
        }
        if (pass_recognize_bit_idioms(core)) {
            pass_const_and_sr(core->start_node, core->end_node);
        }
        if (pass_expand_const_div(core)) {
            pass_const_and_sr(core->start_node, core->end_node);
        }
        pass_dsp_fusion(core->start_node, core->end_node);
        pass_dce(core->start_node, core->end_node);
    }

    /* Round 2: Inline small pure-leaf IP Cores & re-optimize expanded callers */
    invalidate_callsite_counts();   /* Round 1's DCE removed call sites */
    for (uint32_t c = 0; c < g_cf.core_count; c++) {
        IPCore *core = &g_cf.cores[c];
        if (!core->is_defined) continue;
        if (inline_into_core(c)) {
            pass_const_and_sr(core->start_node, core->end_node);
            for (int it = 0; it < 4 && pass_if_convert(core); it++) {
                pass_const_and_sr(core->start_node, core->end_node);
            }
            if (pass_recognize_bit_idioms(core)) {
                pass_const_and_sr(core->start_node, core->end_node);
            }
            if (pass_expand_const_div(core)) {
                pass_const_and_sr(core->start_node, core->end_node);
            }
            pass_dsp_fusion(core->start_node, core->end_node);
            pass_dce(core->start_node, core->end_node);
        }
    }

    /* Round 3: General LICM, global base hoisting & cold loop-exit outlining */
    for (uint32_t c = 0; c < g_cf.core_count; c++) {
        IPCore *core = &g_cf.cores[c];
        if (!core->is_defined) continue;
        if (pass_licm(core)) {
            pass_const_and_sr(core->start_node, core->end_node);
            pass_dsp_fusion(core->start_node, core->end_node);
            pass_dce(core->start_node, core->end_node);
        }
        pass_hoist_global_addrs(core);
        pass_outline_cold_exits(core);
    }
}
